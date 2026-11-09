// display.cpp - bus arrival board for the 12" Pervasive e-paper screen
// Ported from the Arduino sketch's busdisplay.h. See display.h for usage.
//
// Only the display task touches the screen and the bus tracking state.
// Public functions put a request in the "inbox" (protected by a mutex)
// and the task picks it up on its next tick.

#include "display.h"
#include "busEntry.h"

#include <Arduino.h>
#include <time.h>
#include <SPI.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "Pervasive_Wide_Large.h"
#include "PDLS_Basic.h"
#include "busfont.h"

// ---------- Screen setup (Walter + PCB pinout, "WalterLink") ----------

// SPI pins on the PCB. The library can't take these in pins_t,
// so the display task sets them by hand.
static const uint8_t PIN_EPD_SCK    = 12;
static const uint8_t PIN_EPD_MOSI   = 13;
static const uint8_t PIN_PCB_ENABLE = 10;   // turns on the PCB

static const pins_t WalterLink =
{
    .scope = BOARD_EXT3,
    .panelBusy = 38,
    .panelDC = 39,
    .panelReset = 40,
    .flashCS = NOT_CONNECTED,    // no flash on the PCB
    .panelCS = 41,               // ECSM
    .panelCSS = 11,              // ECSS (second half of the 12")
    .flashCSS = NOT_CONNECTED,
    .touchInt = NOT_CONNECTED,
    .touchReset = NOT_CONNECTED,
    .panelPower = NOT_CONNECTED,
    .cardCS = NOT_CONNECTED,
    .cardDetect = NOT_CONNECTED,
    .button = NOT_CONNECTED,
    .ledData = NOT_CONNECTED,
    .nfcFD = NOT_CONNECTED,
    .imuInt1 = NOT_CONNECTED,
    .imuInt2 = NOT_CONNECTED,
    .weatherInt = NOT_CONNECTED
};

static Pervasive_Wide_Large epdDriver(eScreen_EPD_1198_KS_06, WalterLink);
static Screen_EPD epd(&epdDriver);

// ---------- Settings you can change ----------

static const uint8_t  SCREEN_ORIENTATION = 2;
static const bool     FLIP_180           = false;
static const uint8_t  ROWS_SHOWN         = 4;
static const uint32_t NOW_HOLD_MS        = 40000UL;    // keep "NOW" 40 s after the bus leaves the data (30-60 s)
static const uint8_t  FLASH_COUNT        = 3;          // flashes when an ETA changes
static const uint32_t REGENERATE_MS      = 3600000UL;  // full clean refresh once an hour (removes ghosting)
static const uint8_t  EMPTY_FETCHES_OK   = 3;          // ignore up to 2 empty fetches in a row (network hiccups)
static const char *   TIMEZONE           = "CST6CDT";  // for the clock and date in the bottom bar

// Layout (960 x 768 pixels, about 103 pixels per inch)
static const uint16_t SCREEN_W   = 960;
static const uint16_t SCREEN_H   = 768;
static const uint16_t MARGIN     = 40;
static const uint16_t BAR_H      = 112;                // top and bottom black bars
static const uint16_t ROW_TOP    = BAR_H;
static const uint16_t ROW_H      = (SCREEN_H - 2 * BAR_H) / 4;   // 136

// Display task
static const uint32_t TASK_STACK    = 16384;
static const UBaseType_t TASK_PRIO  = 5;

// ---------- Text drawing ----------

// All drawing goes through here so the whole picture can be turned 180 degrees
static void fillRect(uint16_t x, uint16_t y, uint16_t dx, uint16_t dy, uint16_t colour)
{
    if (FLIP_180)
    {
        x = SCREEN_W - x - dx;
        y = SCREEN_H - y - dy;
    }
    epd.dRectangle(x, y, dx, dy, colour);
}

static const BusGlyph * findGlyph(const BusFont & font, char c)
{
    c = toupper(c);
    for (uint8_t i = 0; i < font.count; i++)
    {
        if (font.glyphs[i].c == c)
        {
            return &font.glyphs[i];
        }
    }
    return nullptr;
}

static uint16_t textWidth(const BusFont & font, const String & text)
{
    uint16_t w = 0;
    for (size_t k = 0; k < text.length(); k++)
    {
        const BusGlyph * g = findGlyph(font, text[k]);
        if (g != nullptr)
        {
            w += g->advance;
        }
    }
    return w;
}

// x = left edge, baseline = y of the bottom of capital letters
static void drawText(const BusFont & font, int16_t x, int16_t baseline, const String & text, uint16_t colour)
{
    for (size_t k = 0; k < text.length(); k++)
    {
        const BusGlyph * g = findGlyph(font, text[k]);
        if (g == nullptr)
        {
            continue;
        }
        uint8_t bytesPerRow = (g->w + 7) / 8;
        const uint8_t * bits = font.bits + g->offset;

        for (uint8_t row = 0; row < g->h; row++)
        {
            int16_t y = baseline - g->yoff + row;
            const uint8_t * line = bits + row * bytesPerRow;
            int16_t runStart = -1;

            for (uint8_t col = 0; col <= g->w; col++)
            {
                bool on = (col < g->w) && (line[col / 8] & (0x80 >> (col % 8)));
                if (on && (runStart < 0))
                {
                    runStart = col;
                }
                else if (!on && (runStart >= 0))
                {
                    fillRect(x + g->xoff + runStart, y, col - runStart, 1, colour);
                    runStart = -1;
                }
            }
        }
        x += g->advance;
    }
}

static void drawTextRight(const BusFont & font, int16_t right, int16_t baseline, const String & text, uint16_t colour)
{
    drawText(font, right - textWidth(font, text), baseline, text, colour);
}

static void drawTextCentre(const BusFont & font, int16_t baseline, const String & text, uint16_t colour)
{
    drawText(font, (SCREEN_W - textWidth(font, text)) / 2, baseline, text, colour);
}

// ---------- Time helpers ----------

static bool clockValid()
{
    time_t now = time(nullptr);
    return now > 1700000000;   // after Nov 2023 = clock has been set
}

static const char * MONTHS[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                 "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };

static String dateText(time_t now)
{
    struct tm t;
    localtime_r(&now, &t);
    return String(MONTHS[t.tm_mon]) + " " + String(t.tm_mday);
}

static String clockText(time_t now)
{
    struct tm t;
    localtime_r(&now, &t);
    int h = t.tm_hour % 12;
    if (h == 0)
    {
        h = 12;
    }
    char buf[12];
    snprintf(buf, sizeof(buf), "%d:%02d %s", h, t.tm_min, (t.tm_hour < 12) ? "AM" : "PM");
    return String(buf);
}

// ---------- Bus tracking (display task only) ----------

struct TrackedBus
{
    String route;
    time_t eta;          // epoch seconds
    bool gone;           // no longer in the data, holding "NOW"
    uint32_t goneAtMs;
    bool flash;          // ETA changed, flash before showing the new value
    String shownLabel;   // what is on screen now, e.g. "9 MIN"
    bool used;
};

static const uint8_t MAX_TRACKED = 16;
static TrackedBus tracked[MAX_TRACKED];
static uint8_t emptyStreak = 0;

static String etaLabel(const TrackedBus & b, time_t now)
{
    if (b.gone)
    {
        return "NOW";
    }
    time_t nowMinute = now - (now % 60);   // whole minutes, so labels change with the clock
    long mins = (long)(b.eta - nowMinute) / 60;
    if (mins <= 0)
    {
        return "NOW";
    }
    return String(mins) + " MIN";
}

// The next few buses, soonest first. Returns how many.
static uint8_t sortedBuses(uint8_t order[], uint8_t maxCount)
{
    uint8_t all[MAX_TRACKED];
    uint8_t n = 0;
    for (uint8_t i = 0; i < MAX_TRACKED; i++)
    {
        if (!tracked[i].used)
        {
            continue;
        }
        uint8_t j = n;
        while ((j > 0) && (tracked[all[j - 1]].eta > tracked[i].eta))
        {
            all[j] = all[j - 1];
            j--;
        }
        all[j] = i;
        n++;
    }
    if (n > maxCount)
    {
        n = maxCount;
    }
    for (uint8_t r = 0; r < n; r++)
    {
        order[r] = all[r];
    }
    return n;
}

// ---------- Drawing (display task only) ----------

static void drawBars(time_t now)
{
    // Top bar
    fillRect(0, 0, SCREEN_W, BAR_H, myColours.black);
    uint16_t barBase = (BAR_H + FONT_BAR.cap) / 2;
    drawText(FONT_BAR, MARGIN, barBase, "ROUTE", myColours.white);
    drawTextRight(FONT_BAR, SCREEN_W - MARGIN, barBase, "ETA", myColours.white);

    // Bottom bar
    uint16_t bottomTop = SCREEN_H - BAR_H;
    fillRect(0, bottomTop, SCREEN_W, BAR_H, myColours.black);
    drawText(FONT_BAR, MARGIN, bottomTop + barBase, dateText(now), myColours.white);
    drawTextRight(FONT_BAR, SCREEN_W - MARGIN, bottomTop + barBase, clockText(now), myColours.white);
}

// labels[r] = text for the ETA column; inverted[r] = draw it white on black
static void drawBoard(time_t now, const uint8_t order[], uint8_t count, const String labels[], const bool inverted[])
{
    epd.clear();
    drawBars(now);

    if (count == 0)
    {
        drawTextCentre(FONT_ROW, ROW_TOP + ROW_H + (ROW_H + FONT_ROW.cap) / 2, "NO BUSES", myColours.black);
    }

    for (uint8_t r = 0; r < count; r++)
    {
        uint16_t rowTop = ROW_TOP + r * ROW_H;
        uint16_t base = rowTop + (ROW_H + FONT_ROW.cap) / 2;

        if (r > 0)
        {
            fillRect(MARGIN, rowTop - 1, SCREEN_W - 2 * MARGIN, 3, myColours.black);
        }

        const String & route = tracked[order[r]].route;
        drawText(FONT_ROW, MARGIN, base, route, myColours.black);

        // Very long waits (100+ MIN) next to a 4-character route: use the smaller font so they don't overlap
        const BusFont & etaFont = (textWidth(FONT_ROW, route) + textWidth(FONT_ROW, labels[r]) + 30 > SCREEN_W - 2 * MARGIN) ? FONT_BAR : FONT_ROW;

        if (inverted[r])
        {
            uint16_t w = textWidth(etaFont, labels[r]);
            uint16_t pad = 12;
            fillRect(SCREEN_W - MARGIN - w - pad, rowTop + 10, w + 2 * pad, ROW_H - 20, myColours.black);
            drawTextRight(etaFont, SCREEN_W - MARGIN, base, labels[r], myColours.white);
        }
        else
        {
            drawTextRight(etaFont, SCREEN_W - MARGIN, base, labels[r], myColours.black);
        }
    }

    epd.flush();
}

static void drawMessage(const String & message)
{
    epd.clear();
    drawTextCentre(FONT_ROW, (SCREEN_H + FONT_ROW.cap) / 2, message, myColours.black);
    epd.flush();
}

static void drawBlank()
{
    epd.clear();
    epd.flush();
}

// ---------- Board updates (display task only) ----------

static String lastSignature = "";
static uint32_t lastRegenerate = 0;

// Redraws the board when something on it needs to change. Called once a second.
static void boardTick()
{
    if (!clockValid())
    {
        return;   // still showing "LOADING"
    }
    time_t now = time(nullptr);

    // Drop buses that finished holding "NOW", or are stuck 15 min in the past
    for (uint8_t i = 0; i < MAX_TRACKED; i++)
    {
        if (!tracked[i].used)
        {
            continue;
        }
        if (tracked[i].gone && (millis() - tracked[i].goneAtMs >= NOW_HOLD_MS))
        {
            tracked[i].used = false;
        }
        else if (!tracked[i].gone && (now - tracked[i].eta > 15L * 60))
        {
            tracked[i].used = false;
        }
    }

    uint8_t order[ROWS_SHOWN];
    uint8_t count = sortedBuses(order, ROWS_SHOWN);

    String labels[ROWS_SHOWN];
    bool anyFlash = false;
    String signature = dateText(now) + clockText(now) + "#";
    for (uint8_t r = 0; r < count; r++)
    {
        TrackedBus & b = tracked[order[r]];
        labels[r] = etaLabel(b, now);
        if (b.flash && (b.shownLabel.length() > 0) && !(b.shownLabel == labels[r]))
        {
            anyFlash = true;
        }
        signature += b.route + "|" + labels[r] + ";";
    }

    bool dueRegenerate = (millis() - lastRegenerate) > REGENERATE_MS;
    if (!dueRegenerate && (signature == lastSignature))
    {
        return;
    }

    if (dueRegenerate)
    {
        epd.regenerate();
        lastRegenerate = millis();
    }

    // Flash changed ETAs: old value inverted, then normal, FLASH_COUNT times
    if (anyFlash)
    {
        String oldLabels[ROWS_SHOWN];
        bool inverted[ROWS_SHOWN];
        bool normal[ROWS_SHOWN] = { false };
        for (uint8_t r = 0; r < count; r++)
        {
            TrackedBus & b = tracked[order[r]];
            bool flashes = b.flash && (b.shownLabel.length() > 0) && !(b.shownLabel == labels[r]);
            oldLabels[r] = flashes ? b.shownLabel : labels[r];
            inverted[r] = flashes;
        }
        for (uint8_t f = 0; f < FLASH_COUNT; f++)
        {
            drawBoard(now, order, count, oldLabels, inverted);
            drawBoard(now, order, count, oldLabels, normal);
        }
    }

    // Final board with the new values
    bool none[ROWS_SHOWN] = { false };
    drawBoard(now, order, count, labels, none);

    for (uint8_t r = 0; r < count; r++)
    {
        tracked[order[r]].shownLabel = labels[r];
        tracked[order[r]].flash = false;
    }
    for (uint8_t i = 0; i < MAX_TRACKED; i++)
    {
        tracked[i].flash = false;   // hidden rows don't flash later
    }
    lastSignature = signature;
}

// Merges one fetch into the tracked buses.
// minsAway[i] = minutes from `fetchedAt` (as computed by parseData()).
static void mergeFetch(const String routes[], const int minsAway[], uint8_t count, time_t fetchedAt)
{
    // Read the fetch, skipping empty and duplicate entries.
    // Minutes are whole minutes from the start of the fetch minute.
    time_t fetchMinute = fetchedAt - (fetchedAt % 60);
    String newRoute[MAX_TRACKED];
    time_t newEta[MAX_TRACKED];
    uint8_t n = 0;
    for (uint8_t i = 0; (i < count) && (n < MAX_TRACKED); i++)
    {
        String route = routes[i];
        route.trim();
        if ((route.length() == 0) || (minsAway[i] < 0))
        {
            continue;
        }
        time_t eta = fetchMinute + (time_t)minsAway[i] * 60;
        bool duplicate = false;
        for (uint8_t d = 0; d < n; d++)
        {
            if ((newRoute[d] == route) && (newEta[d] == eta))
            {
                duplicate = true;
            }
        }
        if (!duplicate)
        {
            newRoute[n] = route;
            newEta[n] = eta;
            n++;
        }
    }

    // An empty fetch is often a network hiccup: keep the old board for a bit
    if (n == 0)
    {
        emptyStreak++;
        if (emptyStreak < EMPTY_FETCHES_OK)
        {
            return;
        }
    }
    else
    {
        emptyStreak = 0;
    }

    // Match each new entry to the same bus from before (same route, closest ETA within 20 min)
    bool matched[MAX_TRACKED] = { false };
    for (uint8_t k = 0; k < n; k++)
    {
        int best = -1;
        long bestDiff = 20L * 60 + 1;
        for (uint8_t i = 0; i < MAX_TRACKED; i++)
        {
            if (!tracked[i].used || matched[i] || !(tracked[i].route == newRoute[k]))
            {
                continue;
            }
            long diff = labs((long)(tracked[i].eta - newEta[k]));
            if (diff < bestDiff)
            {
                bestDiff = diff;
                best = i;
            }
        }

        if (best >= 0)
        {
            TrackedBus & b = tracked[best];
            if (b.eta != newEta[k])
            {
                b.flash = true;   // prediction changed
            }
            b.eta = newEta[k];
            b.gone = false;
            matched[best] = true;
        }
        else
        {
            for (uint8_t i = 0; i < MAX_TRACKED; i++)
            {
                if (!tracked[i].used)
                {
                    tracked[i].used = true;
                    tracked[i].route = newRoute[k];
                    tracked[i].eta = newEta[k];
                    tracked[i].gone = false;
                    tracked[i].flash = false;
                    tracked[i].shownLabel = "";
                    matched[i] = true;
                    break;
                }
            }
        }
    }

    // Buses no longer in the data: hold "NOW" if arriving, otherwise drop
    time_t now = time(nullptr);
    for (uint8_t i = 0; i < MAX_TRACKED; i++)
    {
        if (!tracked[i].used || matched[i] || tracked[i].gone)
        {
            continue;
        }
        if (tracked[i].eta - now <= 120)   // was arriving (2 min or less)
        {
            tracked[i].gone = true;
            tracked[i].goneAtMs = millis();
        }
        else
        {
            tracked[i].used = false;
        }
    }
}

// ---------- Requests from other tasks ----------

enum class Mode : uint8_t { Board, Message, Sleep };

struct Inbox
{
    bool     hasRequest = false;
    Mode     mode = Mode::Board;
    // Mode::Board
    String   routes[MAX_TRACKED];
    int      minsAway[MAX_TRACKED];
    uint8_t  count = 0;
    time_t   fetchedAt = 0;
    // Mode::Message
    String   message;
};

static SemaphoreHandle_t inboxLock = nullptr;
static Inbox inbox;

// The display task. Owns the screen and all tracking state.
static void displayTask(void *)
{
    // Power up the panel and the PCB
    pinMode(0, OUTPUT);
    digitalWrite(0, LOW);   // turn on Walter's 3V3 output
    delay(100);

    pinMode(PIN_PCB_ENABLE, OUTPUT);
    digitalWrite(PIN_PCB_ENABLE, HIGH);   // turn on the PCB
    delay(10);                            // let its supply settle

    hV_HAL_begin();
    hV_HAL_SPI3_define(PIN_EPD_SCK, PIN_EPD_MOSI);   // OTP read uses the PCB pins
    epd.begin();
    SPI.begin(PIN_EPD_SCK, -1, PIN_EPD_MOSI);        // must be after epd.begin(), before the first update
    epd.setOrientation(SCREEN_ORIENTATION);
    epd.setPenSolid(true);

    epd.regenerate();
    lastRegenerate = millis();
    drawMessage("LOADING");

    Mode mode = Mode::Message;   // "LOADING" until the first request
    Inbox request;

    while (true)
    {
        // Pick up the latest request, if any
        bool got = false;
        xSemaphoreTake(inboxLock, portMAX_DELAY);
        if (inbox.hasRequest)
        {
            request = inbox;
            inbox.hasRequest = false;
            got = true;
        }
        xSemaphoreGive(inboxLock);

        if (got)
        {
            switch (request.mode)
            {
                case Mode::Board:
                    if (mode != Mode::Board)
                    {
                        lastSignature = "";   // screen shows something else: force a redraw
                    }
                    mergeFetch(request.routes, request.minsAway, request.count, request.fetchedAt);
                    break;

                case Mode::Message:
                    drawMessage(request.message);
                    lastSignature = "";
                    break;

                case Mode::Sleep:
                    drawBlank();
                    lastSignature = "";
                    break;
            }
            mode = request.mode;
        }

        if (mode == Mode::Board)
        {
            boardTick();
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ---------- Public functions ----------

void displayBegin()
{
    if (inboxLock != nullptr)
    {
        return;   // already started
    }

    // The board shows local time; set it here so it is right even before the first fetch
    setenv("TZ", TIMEZONE, 1);
    tzset();

    inboxLock = xSemaphoreCreateMutex();
    xTaskCreate(displayTask, "display", TASK_STACK, nullptr, TASK_PRIO, nullptr);
}

void displayBuses(busArray& buses)
{
    if (inboxLock == nullptr)
    {
        return;   // displayBegin() not called
    }
    time_t now = time(nullptr);

    xSemaphoreTake(inboxLock, portMAX_DELAY);
    inbox.mode = Mode::Board;
    inbox.count = 0;
    for (int i = 0; (i < buses.size()) && (inbox.count < MAX_TRACKED); i++)
    {
        inbox.routes[inbox.count] = buses.getRoute(i).c_str();
        inbox.minsAway[inbox.count] = buses.getETA(i);
        inbox.count++;
    }
    inbox.fetchedAt = now;
    inbox.hasRequest = true;
    xSemaphoreGive(inboxLock);
}

void displayMessage(const char* message)
{
    if (inboxLock == nullptr)
    {
        return;
    }
    xSemaphoreTake(inboxLock, portMAX_DELAY);
    inbox.mode = Mode::Message;
    inbox.message = message;
    inbox.hasRequest = true;
    xSemaphoreGive(inboxLock);
}

void displaySleep()
{
    if (inboxLock == nullptr)
    {
        return;
    }
    xSemaphoreTake(inboxLock, portMAX_DELAY);
    inbox.mode = Mode::Sleep;
    inbox.hasRequest = true;
    xSemaphoreGive(inboxLock);
}
