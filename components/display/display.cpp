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
#include <math.h>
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
static const uint16_t MARGIN = 20;                  // left/right edge to text
// All text uses FONT_TEXT, capitals at the ADA minimum of 5/8 in (see
// tools/gen_busfont.py), so 5 rows fit. The spacing below is sized around it.
static const uint16_t CAP = FONT_TEXT_CAP;          // capital height, px (66)
static const uint16_t BAR_PAD = 24;                 // space above and below the text in a bar
static const uint16_t BAR_H = CAP + 2 * BAR_PAD;    // top and bottom black bars (114)
static const uint16_t MORE_STRIP_H = 20;            // strip below the rows for the closing lines
static const uint16_t ROW_H = (H - 2 * BAR_H - MORE_STRIP_H) / DISPLAY_ROWS;   // 104
static const uint16_t DASH_W = CAP * 12 / 5;        // placeholder dash (158)
static const uint16_t DASH_H = CAP / 6;             // (11)
static const uint16_t MSG_W = W - 2 * MARGIN;       // message line width
static const uint16_t MSG_LINE_H = CAP * 7 / 5;     // message line spacing, baseline to baseline (92)
static const uint8_t  MSG_MAX_LINES = (H - 2 * BAR_H - CAP) / MSG_LINE_H + 1;   // lines that fit (6)
static const uint16_t PILL_VPAD = 12;               // route pill: space above and below the route text
static const uint16_t PILL_H = CAP + 2 * PILL_VPAD; // (90); the ends are half circles of this diameter
static const uint16_t PILL_HPAD = PILL_H * 3 / 8;   // space left and right of the route text, so it sits
                                                    // in the straight part, clear of the curved ends (44)
static const uint16_t PILL_STROKE = 6;              // route pill outline thickness
static const uint16_t ICON_GAP = 8;                 // space between the pill and the GPS-lost icon
static const uint16_t ETA_SPACE = CAP / 5;          // width of a space inside an ETA, if one ever has one (13)
static_assert(PILL_H < ROW_H, "route pill must fit in a row");
static_assert(ICON_GPS_LOST_H <= PILL_H, "GPS-lost icon must be no taller than the route pill");
static const size_t   MSG_MAX = 96;                 // longest message text accepted

// Refresh
static const uint8_t  CLOSING_LINES = 3;            // closing lines below the rows: the first full width
static const uint16_t CLOSING_STEP = 60;            // like the dividers, each next one this much shorter
static const uint16_t MORE_LINE_H = 3;              // in total (half at each end); as thick as the
static const uint16_t MORE_GAP = 4;                 // dividers, this far apart
static_assert(CLOSING_LINES * MORE_LINE_H + (CLOSING_LINES - 1) * MORE_GAP <= MORE_STRIP_H,
              "closing lines must fit in their strip");
static const uint32_t FLASH_HOLD_MS = 500;          // minute-change flash: the inverted bottom bar stays up this long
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
    return findGlyph(FONT_TEXT, c) != nullptr;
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

// Long dash placeholder, vertically centred on the capitals
static void drawDash(int32_t x, int32_t baseline, uint16_t colour)
{
    int32_t y = baseline - FONT_TEXT.cap / 2 - cfg::DASH_H / 2;
    fillRect(x, y, cfg::DASH_W, cfg::DASH_H, colour);
}

// Filled "pill": straight top and bottom, half-circle ends (diameter = h).
// Drawn one pixel row at a time; w is at least h.
static void fillPill(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t colour)
{
    float r = h / 2.0f;
    for (int32_t i = 0; i < h; i++)
    {
        float dy = (i + 0.5f) - r;
        int32_t inset = (int32_t)lroundf(r - sqrtf(r * r - dy * dy));
        if (w - 2 * inset > 0)
        {
            fillRect(x + inset, y + i, w - 2 * inset, 1, colour);
        }
    }
}

// A 1-bit bitmap in the glyph format (rows padded to whole bytes, MSB first).
static void drawBitmap(const uint8_t* bits, uint16_t w, uint16_t h, int32_t x, int32_t y, uint16_t colour)
{
    uint8_t bytesPerRow = (w + 7) / 8;
    for (uint16_t row = 0; row < h; row++)
    {
        const uint8_t* line = bits + row * bytesPerRow;
        int32_t runStart = -1;
        for (uint16_t col = 0; col <= w; col++)
        {
            bool on = (col < w) && (line[col / 8] & (0x80 >> (col % 8)));
            if (on && runStart < 0)
            {
                runStart = col;
            }
            else if (!on && runStart >= 0)
            {
                fillRect(x + runStart, y + row, col - runStart, 1, colour);
                runStart = -1;
            }
        }
    }
}

// Route in black inside a pill outline that fits the text (a circle at the
// least), centred in the row. gpsLost adds the GPS-lost icon at the pill's right.
static void drawRoute(int32_t x, int32_t rowTop, const char* route, bool gpsLost, uint16_t ink, uint16_t paper)
{
    int32_t textW = textWidth(FONT_TEXT, route);
    int32_t w = textW + 2 * cfg::PILL_HPAD;
    if (w < cfg::PILL_H)
    {
        w = cfg::PILL_H;
    }
    int32_t top = rowTop + (cfg::ROW_H - cfg::PILL_H) / 2;
    // Outline: a black pill with a white pill inside it, PILL_STROKE smaller all round.
    fillPill(x, top, w, cfg::PILL_H, ink);
    fillPill(x + cfg::PILL_STROKE, top + cfg::PILL_STROKE, w - 2 * cfg::PILL_STROKE,
             cfg::PILL_H - 2 * cfg::PILL_STROKE, paper);
    drawText(FONT_TEXT, x + (w - textW) / 2, top + (cfg::PILL_H + FONT_TEXT.cap) / 2, route, ink);
    if (gpsLost)
    {
        drawBitmap(ICON_GPS_LOST_bits, ICON_GPS_LOST_W, ICON_GPS_LOST_H, x + w + cfg::ICON_GAP, top, ink);
    }
}

// ETA: all FONT_TEXT, numbers and "NOW" alike, on the route's baseline.
static bool hasDigit(const char* text)
{
    for (; *text != '\0'; text++)
    {
        if (isdigit((unsigned char)*text))
        {
            return true;
        }
    }
    return false;
}

static const BusFont& etaFont(bool numeric, char c)
{
    (void)numeric;
    (void)c;
    return FONT_TEXT;
}

// A space in an ETA is narrower than a normal word space.
static uint16_t etaCharWidth(bool numeric, const char* p)
{
    return (*p == ' ') ? cfg::ETA_SPACE : textWidth(etaFont(numeric, *p), p, 1);
}

static uint16_t etaWidth(const char* eta)
{
    bool numeric = hasDigit(eta);
    uint32_t w = 0;
    for (const char* p = eta; *p != '\0'; p++)
    {
        w += etaCharWidth(numeric, p);
    }
    return (w > 0xffff) ? 0xffff : (uint16_t)w;
}

static void drawEtaRight(int32_t right, int32_t baseline, const char* eta, uint16_t colour)
{
    bool numeric = hasDigit(eta);
    int32_t x = right - etaWidth(eta);
    for (const char* p = eta; *p != '\0'; p++)
    {
        drawText(etaFont(numeric, *p), x, baseline, p, 1, colour);
        x += etaCharWidth(numeric, p);
    }
}

// ===========================================================================
// 4. Screen layouts (display task only)
// ===========================================================================

enum class Kind : uint8_t { None = 0, Board, Message, Blank };

// Everything visible on a screen, normalised (validated, uppercased).
// Zero-filled so screens can be compared with memcmp.
// Empty route/eta = draw a dash. Empty date/time = leave blank.
struct Screen
{
    Kind kind;
    char route[DISPLAY_ROWS][5];
    char eta[DISPLAY_ROWS][7];
    bool gpsLost[DISPLAY_ROWS];
    char date[7];
    char time[9];
    char text[cfg::MSG_MAX + 1];
};

static bool sameScreen(const Screen& a, const Screen& b)
{
    return memcmp(&a, &b, sizeof(Screen)) == 0;
}

// flashBar = draw the bottom bar inverted (white, with black date and time):
// the minute-change flash. Everything else is drawn the same.
static void renderBoard(const Screen& s, bool flashBar)
{
    const uint16_t ink = myColours.black;
    const uint16_t paper = myColours.white;
    s_panel.clear();

    // Bars
    uint16_t barBase = (cfg::BAR_H + FONT_TEXT.cap) / 2;
    fillRect(0, 0, cfg::W, cfg::BAR_H, myColours.black);
    drawText(FONT_TEXT, cfg::MARGIN, barBase, "ROUTE", myColours.white);
    drawTextRight(FONT_TEXT, cfg::W - cfg::MARGIN, barBase, "ETA (MIN)", myColours.white);

    uint16_t bottomTop = cfg::H - cfg::BAR_H;
    const uint16_t barColour = flashBar ? myColours.white : myColours.black;
    const uint16_t barText = flashBar ? myColours.black : myColours.white;
    fillRect(0, bottomTop, cfg::W, cfg::BAR_H, barColour);
    if (s.date[0] != '\0')
    {
        drawText(FONT_TEXT, cfg::MARGIN, bottomTop + barBase, s.date, barText);
    }
    if (s.time[0] != '\0')
    {
        drawTextRight(FONT_TEXT, cfg::W - cfg::MARGIN, bottomTop + barBase, s.time, barText);
    }

    // Rows
    for (uint8_t r = 0; r < DISPLAY_ROWS; r++)
    {
        int32_t rowTop = cfg::BAR_H + r * cfg::ROW_H;
        int32_t base = rowTop + (cfg::ROW_H + FONT_TEXT.cap) / 2;

        if (r > 0)
        {
            fillRect(cfg::MARGIN, rowTop - 1, cfg::W - 2 * cfg::MARGIN, 3, ink);
        }

        const char* route = s.route[r];
        const char* eta = s.eta[r];

        if (route[0] != '\0')
        {
            drawRoute(cfg::MARGIN, rowTop, route, s.gpsLost[r], ink, paper);
        }
        else
        {
            drawDash(cfg::MARGIN, base, ink);
        }

        if (eta[0] == '\0')
        {
            drawDash(cfg::W - cfg::MARGIN - cfg::DASH_W, base, ink);
            continue;
        }

        // A 4-character route and a 6-character ETA fit side by side with room to spare.
        drawEtaRight(cfg::W - cfg::MARGIN, base, eta, ink);
    }

    // Closing lines in the strip below the rows: the first full width like the
    // dividers, each next one CLOSING_STEP shorter, centred.
    {
        int32_t stripTop = cfg::BAR_H + DISPLAY_ROWS * cfg::ROW_H;
        int32_t height = cfg::CLOSING_LINES * cfg::MORE_LINE_H + (cfg::CLOSING_LINES - 1) * cfg::MORE_GAP;
        int32_t y = stripTop + (cfg::MORE_STRIP_H - height) / 2;
        int32_t full = cfg::W - 2 * cfg::MARGIN;
        for (uint8_t i = 0; i < cfg::CLOSING_LINES; i++)
        {
            int32_t w = full - i * cfg::CLOSING_STEP;
            fillRect(cfg::MARGIN + (full - w) / 2, y, w, cfg::MORE_LINE_H, ink);
            y += cfg::MORE_LINE_H + cfg::MORE_GAP;
        }
    }
}

// Word-wraps `text` into lines for `font`. Returns false if a word is wider
// than the line (and breakLongWords is false) or there are too many lines.
struct Lines
{
    uint16_t start[cfg::MSG_MAX_LINES];
    uint16_t len[cfg::MSG_MAX_LINES];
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

    const BusFont* font = &FONT_TEXT;
    const uint16_t lineH = cfg::MSG_LINE_H;
    Lines lines;
    // Whole words first; only break a word if it is wider than a line.
    bool truncated = false;
    if (!wrapText(FONT_TEXT, s.text, cfg::MSG_MAX_LINES, false, lines) &&
        !wrapText(FONT_TEXT, s.text, cfg::MSG_MAX_LINES, true, lines))
    {
        truncated = true;   // keeps the first MSG_MAX_LINES lines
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

// ===========================================================================
// 5. Shared state, requests, validation
// ===========================================================================

struct Request
{
    Screen screen;
    bool flash;               // minute-change flash (bottom bar inverted) before the board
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
    DisplayMode mode;         // from temperature + hysteresis (Fast until known)
    bool     forceSlow;       // test hook
    uint32_t fastCount;       // fast updates since the last clean refresh
    bool     fullRefreshDue;  // first draw after start-up: use one Slow (full) refresh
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
        ESP_LOGW(TAG, "request refused: temperature %d C is outside the panel's range", S.tempC);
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

// A waiting request that would draw something different from `current`. An
// identical one (e.g. the same board sent again after a fetch) doesn't need to
// cut the update flash short: it is skipped once this one completes.
static bool differentRequestWaiting(const Screen& current)
{
    Lock l;
    return S.pending && !sameScreen(S.pendingReq.screen, current);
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
        renderBoard(req.screen, false);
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

    const bool flash = req.flash;

    // Minute-change flash: the new board with the bottom bar inverted, held for
    // FLASH_HOLD_MS, then the normal board. Fast mode only.
    if (flash)
    {
        renderBoard(req.screen, true);
        panelUpdate(false, "flash on");
        if (differentRequestWaiting(req.screen))
        {
            return false;
        }
        delay(cfg::FLASH_HOLD_MS);
        if (differentRequestWaiting(req.screen))
        {
            return false;
        }
        renderBoard(req.screen, false);
        panelUpdate(false, "flash off");
    }
    else
    {
        renderBoard(req.screen, false);
        panelUpdate(false, "board");
    }
    Lock l;
    S.fastCount += flash ? 2 : 1;   // ghosting builds up per panel update
    return true;
}

static bool drawMessageSequence(const Request& req, DisplayMode mode)
{
    if (mode == DisplayMode::Fast && !cleanRefresh())
    {
        return false;
    }
    renderMessage(req.screen);
    panelUpdate(mode == DisplayMode::Slow, "message");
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
        if (mode == DisplayMode::Fast && S.fullRefreshDue)
        {
            mode = DisplayMode::Slow;   // the start-up full refresh (ghosting clean-up)
        }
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
        ESP_LOGW(TAG, "request dropped: temperature %d C is outside the panel's range", tempC);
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
        case Kind::Message: complete = drawMessageSequence(req, mode); break;
        case Kind::Blank:   complete = drawBlankSequence(mode); break;
        default: break;
    }

    if (complete)
    {
        Lock l;
        S.onScreen = req.screen;
        S.screenKnown = true;
        if (mode == DisplayMode::Slow)
        {
            S.fullRefreshDue = false;
        }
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
    S.mode = DisplayMode::Fast;
    S.validMs = cfg::DEFAULT_VALID_MS;
    // The panel keeps its image through a reboot, but the driver assumes it is
    // white. A fast update only redraws pixels that differ from that, so old
    // content would stay on screen. Make the first fast board start with a
    // clean refresh (messages always do one).
    S.fastCount = cfg::CLEAN_EVERY_N_FAST;
    // Daily ghosting clean-up: the first draw after start-up is a Slow (full)
    // refresh, which clears all ghosting. main reboots every night (3:00 AM).
    S.fullRefreshDue = true;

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

DisplayMode displayGetMode()
{
    if (!S.inited)
    {
        return DisplayMode::Fast;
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
        copyField(req.screen.eta[r], sizeof(req.screen.eta[r]), board.rows[r].eta,
                  sizeof(board.rows[r].eta), ALLOWED_ETA, "eta");
        req.screen.gpsLost[r] = board.rows[r].gpsLost;
    }
    copyField(req.screen.date, sizeof(req.screen.date), board.date, sizeof(board.date), ALLOWED_DATE, "date");
    copyField(req.screen.time, sizeof(req.screen.time), board.time, sizeof(board.time), ALLOWED_TIME, "time");
    req.flash = board.flash;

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

void displayTestForceSlow(bool on)
{
    if (!S.inited)
    {
        return;
    }
    Lock l;
    S.forceSlow = on;
    ESP_LOGW(TAG, "TEST: force slow mode %s", on ? "ON" : "OFF");
}
