// display.cpp - bus arrival board on the 11.98" Pervasive e-paper panel
// See display.h for the interface and README.md for the full contract.
//
// Structure:
//   1. Settings
//   2. Panel wrapper (adds a Slow update the library doesn't expose)
//   3. Text and shape drawing into the frame buffer
//   4. Screen layouts (board, message, blank)
//   5. Shared state, requests and validation (called from any task)
//   6. The display task: hardware init, update sequences, expiry, health
//   7. Public functions

#include "display.h"

#include <string.h>
#include <ctype.h>
#include <Arduino.h>
#include <SPI.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "Pervasive_Wide_Large.h"
#include "PDLS_Basic.h"
#include "busfont.h"

static const char* TAG = "display";

// ===========================================================================
// 1. Settings
// ===========================================================================

namespace cfg
{
// Pins (Walter + display PCB, "WalterLink")
static const uint8_t PIN_3V3_ENABLE = 0;    // Walter 3V3 output: LOW = on. Reserved for the display.
static const uint8_t PIN_PCB_ENABLE = 10;   // display PCB: HIGH = on
static const uint8_t PIN_SCK        = 12;
static const uint8_t PIN_MOSI       = 13;
static const pins_t  PANEL_PINS =
{
    .scope = BOARD_EXT3,
    .panelBusy = 38,
    .panelDC = 39,
    .panelReset = 40,
    .flashCS = NOT_CONNECTED,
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
static const uint8_t ORIENTATION = 2;

// Layout (960 x 768)
static const uint16_t W = 960;
static const uint16_t H = 768;
static const uint16_t MARGIN = 40;
static const uint16_t BAR_H = 112;                  // top and bottom black bars
static const uint16_t ROW_H = (H - 2 * BAR_H) / DISPLAY_ROWS;   // 136
static const uint16_t DASH_W = 240;                 // placeholder dash
static const uint16_t DASH_H = 16;
static const uint16_t MSG_W = W - 2 * MARGIN;       // message line width
static const uint16_t MSG_LINE_H_BIG = 130;
static const uint16_t MSG_LINE_H_SMALL = 95;
static const uint8_t  MSG_MAX_LINES_BIG = 4;
static const uint8_t  MSG_MAX_LINES_SMALL = 5;
static const size_t   MSG_MAX = 96;                 // longest message text accepted

// Refresh
static const uint8_t  FLASH_COUNT = 2;              // provisional; see README
static const uint32_t CLEAN_EVERY_N_FAST = 60;      // TODO: tune after measuring ghosting
static const uint32_t DEFAULT_VALID_MS = 10UL * 60UL * 1000UL;   // TODO: placeholder expiry

// Temperature (panel spec for the 11.98" KS film)
static const int FAST_MIN = 0,  FAST_MAX = 50;
static const int PANEL_MIN = -15, PANEL_MAX = 60;
static const int HYSTERESIS = 2;
static const int SANE_MIN = -40, SANE_MAX = 85;     // outside = sensor error

// Health limits (TODO: set from measured update times; see README)
static const uint32_t INIT_LIMIT_MS = 30000;
static const uint32_t UPDATE_LIMIT_MS = 60000;
static const uint32_t POWER_OFF_WAIT_MS = 60000;

// Task
static const uint32_t   TASK_STACK = 12288;
static const UBaseType_t TASK_PRIO = 1;             // below the modem library's tasks (2-4)
static const BaseType_t TASK_CORE = 1;
static const uint32_t   TICK_MS = 1000;             // expiry check interval
}

// ===========================================================================
// 2. Panel wrapper
// ===========================================================================

// The Basic edition's flush() always uses the panel's fast update. The driver
// also has a normal (slow, full) update; this exposes it. Frame buffer and
// driver are protected members, so no library change is needed.
class Panel : public Screen_EPD
{
  public:
    using Screen_EPD::Screen_EPD;

    void flushSlow()
    {
        resume();
        uint32_t half = u_pageColourSize >> 1;              // two half-screens
        uint8_t* next = s_newImage;
        uint8_t* previous = s_newImage + u_pageColourSize;
        s_driver->updateNormal(next, next + half, half);    // master half, slave half
        memcpy(previous, next, u_pageColourSize);           // keep "previous" in step for later fast updates
        if (u_suspendMode == POWER_MODE_AUTO)
        {
            suspend(u_suspendScope);
        }
    }
};

static Pervasive_Wide_Large s_epdDriver(eScreen_EPD_1198_KS_06, cfg::PANEL_PINS);
static Panel s_panel(&s_epdDriver);

// ===========================================================================
// 3. Drawing primitives (display task only)
// ===========================================================================

// Every pixel goes through here. Clips to the screen so text that is too
// wide can never wrap around or corrupt the buffer.
static void fillRect(int32_t x, int32_t y, int32_t dx, int32_t dy, uint16_t colour)
{
    if (x < 0) { dx += x; x = 0; }
    if (y < 0) { dy += y; y = 0; }
    if (x + dx > cfg::W) { dx = cfg::W - x; }
    if (y + dy > cfg::H) { dy = cfg::H - y; }
    if (dx <= 0 || dy <= 0)
    {
        return;
    }
    s_panel.dRectangle((uint16_t)x, (uint16_t)y, (uint16_t)dx, (uint16_t)dy, colour);
}

static const BusGlyph* findGlyph(const BusFont& font, char c)
{
    c = toupper((unsigned char)c);
    for (uint8_t i = 0; i < font.count; i++)
    {
        if (font.glyphs[i].c == c)
        {
            return &font.glyphs[i];
        }
    }
    return nullptr;
}

static bool fontHas(char c)
{
    return findGlyph(FONT_ROW, c) != nullptr;
}

static uint16_t textWidth(const BusFont& font, const char* text, size_t len)
{
    uint32_t w = 0;
    for (size_t k = 0; k < len; k++)
    {
        const BusGlyph* g = findGlyph(font, text[k]);
        if (g != nullptr)
        {
            w += g->advance;
        }
    }
    return (w > 0xffff) ? 0xffff : (uint16_t)w;
}

static uint16_t textWidth(const BusFont& font, const char* text)
{
    return textWidth(font, text, strlen(text));
}

// x = left edge, baseline = bottom of capital letters
static void drawText(const BusFont& font, int32_t x, int32_t baseline, const char* text, size_t len, uint16_t colour)
{
    for (size_t k = 0; k < len; k++)
    {
        const BusGlyph* g = findGlyph(font, text[k]);
        if (g == nullptr)
        {
            continue;
        }
        uint8_t bytesPerRow = (g->w + 7) / 8;
        const uint8_t* bits = font.bits + g->offset;

        for (uint8_t row = 0; row < g->h; row++)
        {
            int32_t y = baseline - g->yoff + row;
            const uint8_t* line = bits + row * bytesPerRow;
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

static void drawText(const BusFont& font, int32_t x, int32_t baseline, const char* text, uint16_t colour)
{
    drawText(font, x, baseline, text, strlen(text), colour);
}

static void drawTextRight(const BusFont& font, int32_t right, int32_t baseline, const char* text, uint16_t colour)
{
    drawText(font, right - textWidth(font, text), baseline, text, colour);
}

static void drawTextCentre(const BusFont& font, int32_t baseline, const char* text, size_t len, uint16_t colour)
{
    drawText(font, (cfg::W - textWidth(font, text, len)) / 2, baseline, text, len, colour);
}

// Long dash placeholder, vertically centred on the capitals of the row font
static void drawDash(int32_t x, int32_t baseline, uint16_t colour)
{
    int32_t y = baseline - FONT_ROW.cap / 2 - cfg::DASH_H / 2;
    fillRect(x, y, cfg::DASH_W, cfg::DASH_H, colour);
}

// ===========================================================================
// 4. Screen layouts (display task only)
// ===========================================================================

enum class Kind : uint8_t { None = 0, Board, Message, Blank, LowBattery, Black, Checker, Lines };

// Everything visible on a screen, normalised (validated, uppercased).
// Zero-filled so screens can be compared with memcmp.
// Empty route/eta = draw a dash. Empty date/time = leave blank.
struct Screen
{
    Kind kind;
    char route[DISPLAY_ROWS][5];
    char eta[DISPLAY_ROWS][7];
    char date[7];
    char time[9];
    char text[cfg::MSG_MAX + 1];
};

static bool sameScreen(const Screen& a, const Screen& b)
{
    return memcmp(&a, &b, sizeof(Screen)) == 0;
}

// inverted[r] = draw that row's ETA white on black (flash effect)
static void renderBoard(const Screen& s, const bool inverted[DISPLAY_ROWS])
{
    s_panel.clear();

    // Bars
    uint16_t barBase = (cfg::BAR_H + FONT_BAR.cap) / 2;
    fillRect(0, 0, cfg::W, cfg::BAR_H, myColours.black);
    drawText(FONT_BAR, cfg::MARGIN, barBase, "ROUTE", myColours.white);
    drawTextRight(FONT_BAR, cfg::W - cfg::MARGIN, barBase, "ETA", myColours.white);

    uint16_t bottomTop = cfg::H - cfg::BAR_H;
    fillRect(0, bottomTop, cfg::W, cfg::BAR_H, myColours.black);
    if (s.date[0] != '\0')
    {
        drawText(FONT_BAR, cfg::MARGIN, bottomTop + barBase, s.date, myColours.white);
    }
    if (s.time[0] != '\0')
    {
        drawTextRight(FONT_BAR, cfg::W - cfg::MARGIN, bottomTop + barBase, s.time, myColours.white);
    }

    // Rows
    for (uint8_t r = 0; r < DISPLAY_ROWS; r++)
    {
        int32_t rowTop = cfg::BAR_H + r * cfg::ROW_H;
        int32_t base = rowTop + (cfg::ROW_H + FONT_ROW.cap) / 2;

        if (r > 0)
        {
            fillRect(cfg::MARGIN, rowTop - 1, cfg::W - 2 * cfg::MARGIN, 3, myColours.black);
        }

        const char* route = s.route[r];
        const char* eta = s.eta[r];

        if (route[0] != '\0')
        {
            drawText(FONT_ROW, cfg::MARGIN, base, route, myColours.black);
        }
        else
        {
            drawDash(cfg::MARGIN, base, myColours.black);
        }

        if (eta[0] == '\0')
        {
            drawDash(cfg::W - cfg::MARGIN - cfg::DASH_W, base, myColours.black);
            continue;
        }

        // If route and ETA would overlap, use the smaller font for the ETA
        uint16_t routeW = (route[0] != '\0') ? textWidth(FONT_ROW, route) : cfg::DASH_W;
        bool overlap = routeW + textWidth(FONT_ROW, eta) + 30 > cfg::W - 2 * cfg::MARGIN;
        const BusFont& etaFont = overlap ? FONT_BAR : FONT_ROW;

        if (inverted != nullptr && inverted[r])
        {
            uint16_t w = textWidth(etaFont, eta);
            uint16_t pad = 12;
            fillRect(cfg::W - cfg::MARGIN - w - pad, rowTop + 10, w + 2 * pad, cfg::ROW_H - 20, myColours.black);
            drawTextRight(etaFont, cfg::W - cfg::MARGIN, base, eta, myColours.white);
        }
        else
        {
            drawTextRight(etaFont, cfg::W - cfg::MARGIN, base, eta, myColours.black);
        }
    }
}

// Word-wraps `text` into lines for `font`. Returns false if a word is wider
// than the line or there are too many lines (caller then tries the small font
// with breakLongWords = true, which never fails).
struct Lines
{
    uint16_t start[cfg::MSG_MAX_LINES_SMALL];
    uint16_t len[cfg::MSG_MAX_LINES_SMALL];
    uint8_t  count;
};

static bool wrapText(const BusFont& font, const char* text, uint8_t maxLines, bool breakLongWords, Lines& out)
{
    out.count = 0;
    size_t n = strlen(text);
    size_t pos = 0;

    while (pos < n)
    {
        while (pos < n && text[pos] == ' ')
        {
            pos++;
        }
        if (pos >= n)
        {
            break;
        }
        if (out.count >= maxLines)
        {
            return false;   // text left over
        }

        // Fill one line with whole words
        size_t lineStart = pos;
        size_t lineEnd = pos;
        while (pos < n)
        {
            size_t wordEnd = pos;
            while (wordEnd < n && text[wordEnd] != ' ')
            {
                wordEnd++;
            }
            if (textWidth(font, text + lineStart, wordEnd - lineStart) <= cfg::MSG_W)
            {
                lineEnd = wordEnd;
                pos = wordEnd;
                while (pos < n && text[pos] == ' ')
                {
                    pos++;
                }
                continue;
            }
            // Word doesn't fit on this line
            if (lineEnd > lineStart)
            {
                pos = lineEnd;   // wrap before it
                break;
            }
            // Word alone is too wide for a line
            if (!breakLongWords)
            {
                return false;
            }
            size_t cut = lineStart + 1;
            while (cut < wordEnd && textWidth(font, text + lineStart, cut + 1 - lineStart) <= cfg::MSG_W)
            {
                cut++;
            }
            lineEnd = cut;
            pos = cut;
            break;
        }

        out.start[out.count] = (uint16_t)lineStart;
        out.len[out.count] = (uint16_t)(lineEnd - lineStart);
        out.count++;
    }
    return true;
}

static void renderMessage(const Screen& s)
{
    s_panel.clear();
    fillRect(0, 0, cfg::W, cfg::BAR_H, myColours.black);
    fillRect(0, cfg::H - cfg::BAR_H, cfg::W, cfg::BAR_H, myColours.black);

    const BusFont* font = &FONT_ROW;
    uint16_t lineH = cfg::MSG_LINE_H_BIG;
    Lines lines;
    bool truncated = false;

    if (!wrapText(FONT_ROW, s.text, cfg::MSG_MAX_LINES_BIG, false, lines))
    {
        font = &FONT_BAR;
        lineH = cfg::MSG_LINE_H_SMALL;
        if (!wrapText(FONT_BAR, s.text, cfg::MSG_MAX_LINES_SMALL, true, lines))
        {
            truncated = true;   // keeps the first MSG_MAX_LINES_SMALL lines
        }
    }

    // Centre the block vertically between the bars
    int32_t areaTop = cfg::BAR_H;
    int32_t areaH = cfg::H - 2 * cfg::BAR_H;
    int32_t blockH = font->cap + (lines.count > 0 ? (lines.count - 1) * lineH : 0);
    int32_t baseline = areaTop + (areaH - blockH) / 2 + font->cap;

    for (uint8_t i = 0; i < lines.count; i++)
    {
        const char* line = s.text + lines.start[i];
        size_t len = lines.len[i];
        bool last = (i == lines.count - 1);
        if (last && truncated)
        {
            // Make room for "..." on the last line
            char buf[cfg::MSG_MAX + 4];
            while (len > 0)
            {
                memcpy(buf, line, len);
                memcpy(buf + len, "...", 4);
                if (textWidth(*font, buf) <= cfg::MSG_W)
                {
                    break;
                }
                len--;
            }
            drawTextCentre(*font, baseline, buf, len + 3, myColours.black);
        }
        else
        {
            drawTextCentre(*font, baseline, line, len, myColours.black);
        }
        baseline += lineH;
    }

    if (truncated)
    {
        ESP_LOGW(TAG, "message too long to fit, truncated: \"%s\"", s.text);
    }
}

// Low battery: an almost empty battery symbol with "LOW BATTERY" under it.
static void renderLowBattery()
{
    s_panel.clear();
    fillRect(0, 0, cfg::W, cfg::BAR_H, myColours.black);
    fillRect(0, cfg::H - cfg::BAR_H, cfg::W, cfg::BAR_H, myColours.black);

    const char* text = "LOW BATTERY";
    const BusFont& font = (textWidth(FONT_ROW, text) <= cfg::MSG_W) ? FONT_ROW : FONT_BAR;

    // Battery body with a terminal on the right; one thin bar of charge left
    const int32_t bodyW = 380, bodyH = 180, wall = 16, tipW = 28, tipH = 76, gap = 14, chargeW = 44;
    const int32_t space = 56;                                  // between the symbol and the text
    const int32_t areaTop = cfg::BAR_H;
    const int32_t areaH = cfg::H - 2 * cfg::BAR_H;
    const int32_t blockH = bodyH + space + font.cap;
    const int32_t top = areaTop + (areaH - blockH) / 2;
    const int32_t left = (cfg::W - bodyW - tipW) / 2;

    fillRect(left, top, bodyW, bodyH, myColours.black);
    fillRect(left + wall, top + wall, bodyW - 2 * wall, bodyH - 2 * wall, myColours.white);
    fillRect(left + bodyW, top + (bodyH - tipH) / 2, tipW, tipH, myColours.black);
    fillRect(left + wall + gap, top + wall + gap, chargeW, bodyH - 2 * (wall + gap), myColours.black);

    drawTextCentre(font, top + bodyH + space + font.cap, text, strlen(text), myColours.black);
}

// Bench pattern: squares that cross the middle of the panel both ways, so a
// dead or swapped half shows at a glance.
static void renderChecker()
{
    s_panel.clear();
    const int32_t square = 96;      // 10 x 8 squares on 960 x 768
    for (int32_t row = 0; row * square < cfg::H; row++)
    {
        for (int32_t col = 0; col * square < cfg::W; col++)
        {
            if ((row + col) % 2 == 0)
            {
                fillRect(col * square, row * square, square, square, myColours.black);
            }
        }
    }
}

// Bench text screen: s.text holds up to DISPLAY_TEXT_LINES lines separated by
// '\n', drawn left-aligned in the bar font. A line that is too wide is clipped.
static void renderLines(const Screen& s)
{
    s_panel.clear();
    const int32_t pitch = 116;
    int count = 1;
    for (const char* p = s.text; *p != '\0'; p++)
    {
        if (*p == '\n')
        {
            count++;
        }
    }
    int32_t baseline = (cfg::H - ((count - 1) * pitch + FONT_BAR.cap)) / 2 + FONT_BAR.cap;
    const char* line = s.text;
    while (true)
    {
        const char* end = strchr(line, '\n');
        size_t len = (end != nullptr) ? (size_t)(end - line) : strlen(line);
        drawText(FONT_BAR, cfg::MARGIN, baseline, line, len, myColours.black);
        baseline += pitch;
        if (end == nullptr)
        {
            break;
        }
        line = end + 1;
    }
}

// ===========================================================================
// 5. Shared state, requests, validation
// ===========================================================================

struct Request
{
    Screen screen;
    bool flash[DISPLAY_ROWS];
};

static SemaphoreHandle_t s_lock = nullptr;   // guards S
static SemaphoreHandle_t s_wake = nullptr;   // wakes the display task

static struct
{
    bool     inited;          // displayInit() done
    bool     hwReady;         // panel powered and initialised
    bool     busy;            // task is initialising or drawing
    bool     pending;         // a request is waiting
    Request  pendingReq;
    bool     screenKnown;     // onScreen is what the panel shows (a complete, normal frame)
    Screen   onScreen;
    // Board expiry
    bool     boardActive;     // a board is (or should be) on screen
    bool     expiredShown;    // the placeholder board has replaced it
    uint32_t boardAtMs;
    uint32_t validMs;
    // Temperature and mode
    bool     tempKnown;
    int      tempC;
    DisplayMode mode;         // from temperature + hysteresis (Blocked until known)
    bool     forceSlow;       // test hook
    uint32_t fastCount;       // fast updates since the last clean refresh
} S;

// Health: a panel update or the init in progress. 0 = none. Read without the lock.
static volatile uint32_t s_opStartMs = 0;
static volatile uint32_t s_opLimitMs = 0;

struct Lock
{
    Lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_lock); }
};

static DisplayMode modeFor(int t, DisplayMode previous)
{
    if (t < cfg::PANEL_MIN || t > cfg::PANEL_MAX)
    {
        return DisplayMode::Blocked;
    }
    if (previous == DisplayMode::Fast)
    {
        return (t >= cfg::FAST_MIN && t <= cfg::FAST_MAX) ? DisplayMode::Fast : DisplayMode::Slow;
    }
    // Coming from Slow/Blocked: need to be clearly inside the fast range
    return (t >= cfg::FAST_MIN + cfg::HYSTERESIS && t <= cfg::FAST_MAX - cfg::HYSTERESIS)
           ? DisplayMode::Fast : DisplayMode::Slow;
}

// Mode used for drawing (lock held)
static DisplayMode effectiveMode()
{
    if (S.mode == DisplayMode::Blocked)
    {
        return DisplayMode::Blocked;
    }
    return S.forceSlow ? DisplayMode::Slow : S.mode;
}

static const char* modeName(DisplayMode m)
{
    switch (m)
    {
        case DisplayMode::Fast: return "FAST";
        case DisplayMode::Slow: return "SLOW";
        default: return "BLOCKED";
    }
}

// Copies a data field, uppercased, if it is valid: 1..(dstSize-1) chars, all
// in `allowed`. Otherwise logs an error and leaves dst empty. Never trims.
static bool copyField(char* dst, size_t dstSize, const char* src, size_t srcSize,
                      const char* allowed, const char* what)
{
    size_t len = strnlen(src, srcSize);
    if (len == 0 || len >= dstSize || len >= srcSize)
    {
        ESP_LOGE(TAG, "invalid %s: %s", what, (len == 0) ? "empty" : "too long");
        dst[0] = '\0';
        return false;
    }
    for (size_t i = 0; i < len; i++)
    {
        char c = toupper((unsigned char)src[i]);
        if (strchr(allowed, c) == nullptr || c == '\0')
        {
            ESP_LOGE(TAG, "invalid %s: unsupported character 0x%02x in \"%.*s\"", what,
                     (unsigned char)src[i], (int)len, src);
            dst[0] = '\0';
            return false;
        }
        dst[i] = c;
    }
    dst[len] = '\0';
    return true;
}

static const char* ALLOWED_ROUTE = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
static const char* ALLOWED_ETA   = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 +";
static const char* ALLOWED_DATE  = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ";
static const char* ALLOWED_TIME  = "0123456789: AMP";

// Hands a request to the display task. Returns false if refused.
// `resetsExpiry` = the request is a board.
static bool submit(const Request& req)
{
    Lock l;
    if (S.mode == DisplayMode::Blocked)
    {
        if (S.tempKnown)
        {
            ESP_LOGW(TAG, "request refused: temperature %d C is outside the panel's range", S.tempC);
        }
        else
        {
            ESP_LOGW(TAG, "request refused: no temperature reading, so it may be too cold to draw");
        }
        return false;
    }

    if (req.screen.kind == Kind::Board)
    {
        S.boardActive = true;
        S.expiredShown = false;
        S.boardAtMs = millis();
    }
    else
    {
        S.boardActive = false;
    }

    // Identical to what is on the panel, and nothing newer waiting: nothing to do
    if (!S.pending && S.screenKnown && sameScreen(req.screen, S.onScreen))
    {
        return true;
    }

    S.pendingReq = req;
    S.pending = true;
    xSemaphoreGive(s_wake);
    return true;
}

// ===========================================================================
// 6. Display task
// ===========================================================================

// Powers up and initialises the panel. Blocks forever inside the library if
// the panel does not answer; the health check reports that.
static void hwInit()
{
    s_opLimitMs = cfg::INIT_LIMIT_MS;
    s_opStartMs = millis();

    pinMode(cfg::PIN_3V3_ENABLE, OUTPUT);
    digitalWrite(cfg::PIN_3V3_ENABLE, LOW);     // Walter 3V3 output on
    delay(100);
    pinMode(cfg::PIN_PCB_ENABLE, OUTPUT);
    digitalWrite(cfg::PIN_PCB_ENABLE, HIGH);    // display PCB on
    delay(10);                                  // let its supply settle

    static bool libraryStarted = false;

    // The panel's ID is read by bit-banging the SPI pins before the SPI driver
    // owns them; ESP-IDF logs a GPIO "conflict" warning per bit. Silence those.
    esp_log_level_set("gpio", ESP_LOG_ERROR);

    if (!libraryStarted)
    {
        hV_HAL_begin();
    }
    hV_HAL_SPI3_define(cfg::PIN_SCK, cfg::PIN_MOSI);   // ID read uses the PCB pins
    s_panel.begin();                                   // reads the panel ID, allocates the frame buffer (once)
    if (!libraryStarted)
    {
        // Must come after begin() and before the first update. Arduino's default
        // MOSI is GPIO 11 (the panel's second chip select); if the library's own
        // SPI.begin ran first it would take the wrong pins.
        SPI.begin(cfg::PIN_SCK, -1, cfg::PIN_MOSI, -1);
        libraryStarted = true;
    }
    esp_log_level_set("gpio", ESP_LOG_INFO);

    s_panel.setOrientation(cfg::ORIENTATION);
    s_panel.setPenSolid(true);

    s_opStartMs = 0;
    ESP_LOGI(TAG, "panel ready; free internal %u, free PSRAM %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void hwPowerOff()
{
    // Control lines low, then cut power (per the driver's power-off note)
    const uint8_t lines[] = { cfg::PANEL_PINS.panelDC, cfg::PANEL_PINS.panelReset,
                              cfg::PANEL_PINS.panelCS, cfg::PANEL_PINS.panelCSS };
    for (uint8_t pin : lines)
    {
        pinMode(pin, OUTPUT);
        digitalWrite(pin, LOW);
    }
    digitalWrite(cfg::PIN_PCB_ENABLE, LOW);
    digitalWrite(cfg::PIN_3V3_ENABLE, HIGH);
    ESP_LOGI(TAG, "panel powered off");
}

static bool newerRequestWaiting()
{
    Lock l;
    return S.pending;
}

// One panel update of whatever is in the frame buffer, timed for the health check.
static void panelUpdate(bool slow, const char* what)
{
    uint32_t t0 = millis();
    s_opLimitMs = cfg::UPDATE_LIMIT_MS;
    s_opStartMs = t0;
    if (slow)
    {
        s_panel.flushSlow();
    }
    else
    {
        s_panel.flush();
    }
    s_opStartMs = 0;
    ESP_LOGI(TAG, "%s update (%s): %u ms", slow ? "SLOW" : "FAST", what, (unsigned)(millis() - t0));
}

// FAST only: black, then white, to clear ghosting. Returns false if interrupted.
static bool cleanRefresh()
{
    s_panel.clear(myColours.black);
    panelUpdate(false, "clean black");
    if (newerRequestWaiting())
    {
        return false;
    }
    delay(100);
    s_panel.clear(myColours.white);
    panelUpdate(false, "clean white");
    {
        Lock l;
        S.fastCount = 0;
    }
    return !newerRequestWaiting();
}

static bool drawBoardSequence(const Request& req, DisplayMode mode)
{
    if (mode == DisplayMode::Slow)
    {
        renderBoard(req.screen, nullptr);
        panelUpdate(true, "board");
        Lock l;
        S.fastCount = 0;
        return true;
    }

    bool cleanDue;
    {
        Lock l;
        cleanDue = S.fastCount >= cfg::CLEAN_EVERY_N_FAST;
    }
    if (cleanDue && !cleanRefresh())
    {
        return false;
    }

    bool anyFlash = false;
    for (uint8_t r = 0; r < DISPLAY_ROWS; r++)
    {
        anyFlash = anyFlash || req.flash[r];
    }

    // Flash: inverted / normal, FLASH_COUNT times. The last normal frame is the final board.
    if (anyFlash)
    {
        for (uint8_t k = 0; k < cfg::FLASH_COUNT; k++)
        {
            renderBoard(req.screen, req.flash);
            panelUpdate(false, "flash on");
            if (newerRequestWaiting())
            {
                return false;
            }
            renderBoard(req.screen, nullptr);
            panelUpdate(false, "flash off");
            if (newerRequestWaiting())
            {
                return false;
            }
        }
    }
    else
    {
        renderBoard(req.screen, nullptr);
        panelUpdate(false, "board");
    }
    Lock l;
    S.fastCount++;
    return true;
}

static bool drawMessageSequence(const Request& req, DisplayMode mode)
{
    if (mode == DisplayMode::Fast && !cleanRefresh())
    {
        return false;
    }
    const char* what = "message";
    switch (req.screen.kind)
    {
        case Kind::LowBattery: renderLowBattery(); what = "low battery"; break;
        case Kind::Black:      s_panel.clear(myColours.black); what = "black"; break;
        case Kind::Checker:    renderChecker(); what = "checkerboard"; break;
        case Kind::Lines:      renderLines(req.screen); what = "text"; break;
        default:               renderMessage(req.screen); break;
    }
    panelUpdate(mode == DisplayMode::Slow, what);
    Lock l;
    S.fastCount = 0;
    return true;
}

static bool drawBlankSequence(DisplayMode mode)
{
    if (mode == DisplayMode::Fast)
    {
        return cleanRefresh();   // ends white
    }
    s_panel.clear(myColours.white);
    panelUpdate(true, "blank");
    Lock l;
    S.fastCount = 0;
    return true;
}

static void process(const Request& req)
{
    DisplayMode mode;
    bool powered;
    bool tempKnown;
    int tempC;
    {
        Lock l;
        if (S.screenKnown && sameScreen(req.screen, S.onScreen))
        {
            return;   // already showing this
        }
        mode = effectiveMode();
        powered = S.hwReady;
        tempKnown = S.tempKnown;
        tempC = S.tempC;
        if (mode != DisplayMode::Blocked)
        {
            S.screenKnown = false;   // the panel is about to change
        }
    }

    if (mode == DisplayMode::Blocked)
    {
        if (tempKnown)
        {
            ESP_LOGW(TAG, "request dropped: temperature %d C is outside the panel's range", tempC);
        }
        else
        {
            ESP_LOGW(TAG, "request dropped: no temperature reading");
        }
        return;
    }

    if (!powered)
    {
        hwInit();
        Lock l;
        S.hwReady = true;
    }

    if (tempKnown)
    {
        int t = tempC < -128 ? -128 : (tempC > 127 ? 127 : tempC);
        s_panel.setTemperatureC((int8_t)t);
    }

    bool complete = false;
    switch (req.screen.kind)
    {
        case Kind::Board:   complete = drawBoardSequence(req, mode); break;
        case Kind::Message:
        case Kind::LowBattery:
        case Kind::Black:
        case Kind::Checker:
        case Kind::Lines:   complete = drawMessageSequence(req, mode); break;
        case Kind::Blank:   complete = drawBlankSequence(mode); break;
        default: break;
    }

    if (complete)
    {
        Lock l;
        S.onScreen = req.screen;
        S.screenKnown = true;
    }
    else
    {
        ESP_LOGI(TAG, "sequence interrupted by a newer request");
    }
}

static void displayTask(void*)
{
    hwInit();
    {
        Lock l;
        S.hwReady = true;
        S.busy = false;
    }

    while (true)
    {
        xSemaphoreTake(s_wake, pdMS_TO_TICKS(cfg::TICK_MS));

        Request req;
        bool have = false;
        {
            Lock l;
            if (S.pending)
            {
                req = S.pendingReq;
                S.pending = false;
                have = true;
            }
            else if (S.boardActive && !S.expiredShown && S.hwReady &&
                     (uint32_t)(millis() - S.boardAtMs) >= S.validMs)
            {
                // No board for too long: replace it with placeholders so stale
                // times are never shown as current.
                ESP_LOGW(TAG, "board expired after %u s without an update; showing placeholders",
                         (unsigned)(S.validMs / 1000));
                memset(&req, 0, sizeof(req));
                req.screen.kind = Kind::Board;
                S.expiredShown = true;
                have = true;
            }
            if (have)
            {
                S.busy = true;
            }
        }

        if (!have)
        {
            continue;
        }

        process(req);

        Lock l;
        S.busy = false;
    }
}

// ===========================================================================
// 7. Public functions
// ===========================================================================

bool displayInit()
{
    if (S.inited)
    {
        return true;
    }
    memset(&S, 0, sizeof(S));
    S.mode = DisplayMode::Blocked;   // nothing is drawn until a temperature has been set
    S.validMs = cfg::DEFAULT_VALID_MS;

    s_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    if (s_lock == nullptr || s_wake == nullptr)
    {
        ESP_LOGE(TAG, "could not create semaphores");
        return false;
    }

    S.busy = true;   // until the task has initialised the panel
    BaseType_t ok = xTaskCreatePinnedToCore(displayTask, "display", cfg::TASK_STACK, nullptr,
                                            cfg::TASK_PRIO, nullptr, cfg::TASK_CORE);
    if (ok != pdPASS)
    {
        ESP_LOGE(TAG, "could not create the display task");
        S.busy = false;
        return false;
    }
    S.inited = true;
    return true;
}

void displayPowerOff()
{
    if (!S.inited)
    {
        return;
    }
    if (!displayWaitIdle(cfg::POWER_OFF_WAIT_MS))
    {
        ESP_LOGE(TAG, "powering off while the panel is still busy; the screen may be left half-drawn");
    }
    {
        Lock l;
        S.hwReady = false;
        S.screenKnown = false;
    }
    hwPowerOff();
}

bool displayIsHealthy()
{
    if (!S.inited)
    {
        return true;
    }
    uint32_t start = s_opStartMs;
    if (start != 0 && (uint32_t)(millis() - start) > s_opLimitMs)
    {
        return false;
    }
    return true;
}

bool displayWaitIdle(uint32_t timeoutMs)
{
    if (!S.inited)
    {
        return true;
    }
    uint32_t t0 = millis();
    while (true)
    {
        {
            Lock l;
            if (!S.pending && !S.busy)
            {
                return true;
            }
        }
        if ((uint32_t)(millis() - t0) >= timeoutMs)
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void displaySetTemperature(int celsius)
{
    if (celsius < cfg::SANE_MIN || celsius > cfg::SANE_MAX)
    {
        ESP_LOGW(TAG, "temperature %d C ignored (sensor error?)", celsius);
        return;
    }
    if (!S.inited)
    {
        return;
    }
    Lock l;
    DisplayMode before = S.mode;
    S.tempKnown = true;
    S.tempC = celsius;
    S.mode = modeFor(celsius, S.mode);
    if (S.mode != before)
    {
        ESP_LOGI(TAG, "refresh mode %s -> %s at %d C", modeName(before), modeName(S.mode), celsius);
    }
}

void displayClearTemperature()
{
    if (!S.inited)
    {
        return;
    }
    Lock l;
    if (S.tempKnown || S.mode != DisplayMode::Blocked)
    {
        ESP_LOGW(TAG, "no temperature reading: drawing is blocked until there is one");
    }
    S.tempKnown = false;
    S.mode = DisplayMode::Blocked;
}

DisplayMode displayGetMode()
{
    if (!S.inited)
    {
        return DisplayMode::Blocked;
    }
    Lock l;
    return effectiveMode();
}

bool displayBoard(const DisplayBoard& board)
{
    if (!S.inited)
    {
        ESP_LOGE(TAG, "displayBoard() before displayInit()");
        return false;
    }

    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::Board;

    uint8_t rows = (board.rowCount > DISPLAY_ROWS) ? DISPLAY_ROWS : board.rowCount;
    if (board.rowCount > DISPLAY_ROWS)
    {
        ESP_LOGW(TAG, "rowCount %u capped at %d", board.rowCount, DISPLAY_ROWS);
    }
    for (uint8_t r = 0; r < rows; r++)
    {
        copyField(req.screen.route[r], sizeof(req.screen.route[r]), board.rows[r].route,
                  sizeof(board.rows[r].route), ALLOWED_ROUTE, "route");
        bool etaOk = copyField(req.screen.eta[r], sizeof(req.screen.eta[r]), board.rows[r].eta,
                               sizeof(board.rows[r].eta), ALLOWED_ETA, "eta");
        req.flash[r] = board.rows[r].flash && etaOk;
    }
    copyField(req.screen.date, sizeof(req.screen.date), board.date, sizeof(board.date), ALLOWED_DATE, "date");
    copyField(req.screen.time, sizeof(req.screen.time), board.time, sizeof(board.time), ALLOWED_TIME, "time");

    {
        Lock l;
        S.validMs = (board.validForSec != 0) ? board.validForSec * 1000UL : cfg::DEFAULT_VALID_MS;
    }
    return submit(req);
}

bool displayMessage(const char* text)
{
    if (!S.inited)
    {
        ESP_LOGE(TAG, "displayMessage() before displayInit()");
        return false;
    }
    if (text == nullptr)
    {
        text = "";
    }

    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::Message;

    size_t len = strlen(text);
    if (len > cfg::MSG_MAX)
    {
        ESP_LOGW(TAG, "message longer than %u characters, cut off", (unsigned)cfg::MSG_MAX);
        len = cfg::MSG_MAX;
    }
    for (size_t i = 0; i < len; i++)
    {
        char c = toupper((unsigned char)text[i]);
        req.screen.text[i] = fontHas(c) ? c : ' ';   // characters the font lacks become spaces
    }
    req.screen.text[len] = '\0';

    return submit(req);
}

bool displayBlank()
{
    if (!S.inited)
    {
        ESP_LOGE(TAG, "displayBlank() before displayInit()");
        return false;
    }
    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::Blank;
    return submit(req);
}

bool displayBlack()
{
    if (!S.inited)
    {
        return false;
    }
    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::Black;
    return submit(req);
}

bool displayChecker()
{
    if (!S.inited)
    {
        return false;
    }
    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::Checker;
    return submit(req);
}

bool displayLines(const char* const lines[], int count)
{
    if (!S.inited || lines == nullptr)
    {
        return false;
    }
    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::Lines;

    if (count > DISPLAY_TEXT_LINES)
    {
        count = DISPLAY_TEXT_LINES;
    }
    size_t used = 0;
    for (int i = 0; i < count; i++)
    {
        const char* text = (lines[i] != nullptr) ? lines[i] : "";
        if (i > 0 && used < cfg::MSG_MAX)
        {
            req.screen.text[used++] = '\n';
        }
        for (size_t k = 0; text[k] != '\0' && used < cfg::MSG_MAX; k++)
        {
            char c = toupper((unsigned char)text[k]);
            req.screen.text[used++] = fontHas(c) ? c : ' ';   // characters the font lacks become spaces
        }
    }
    req.screen.text[used] = '\0';
    return submit(req);
}

bool displayLowBattery()
{
    if (!S.inited)
    {
        ESP_LOGE(TAG, "displayLowBattery() before displayInit()");
        return false;
    }
    Request req;
    memset(&req, 0, sizeof(req));
    req.screen.kind = Kind::LowBattery;
    return submit(req);
}

void displayTestForceSlow(bool on)
{
    if (!S.inited)
    {
        return;
    }
    Lock l;
    if (S.forceSlow == on)
    {
        return;   // called every minute: only log a change
    }
    S.forceSlow = on;
    ESP_LOGW(TAG, "TEST: force slow mode %s", on ? "ON" : "OFF");
}
