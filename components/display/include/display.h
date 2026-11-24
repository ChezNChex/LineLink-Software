// display.h - bus arrival board on the 11.98" Pervasive e-paper panel
//
// The display is a renderer, not a decision-maker: main decides what to show
// and when, the display only draws it. See README.md in this folder for the
// full contract (checklist for main, data rules, refresh and safety behaviour).
//
// All functions are safe to call from any task. Draw calls return immediately;
// drawing happens in the display's own task. Only the newest request is drawn.

#pragma once

#include <stdint.h>

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

constexpr int DISPLAY_ROWS = 4;
constexpr int DISPLAY_TEXT_LINES = 6;      // lines on the bench text screen

// Fast  = normal refresh (0..50 C).
// Slow  = full refresh, up to ~30 s when cold (-15..60 C).
// Blocked = temperature outside the panel's range, or not known: draw requests are refused.
enum class DisplayMode : uint8_t { Fast, Slow, Blocked };

struct DisplayRow {
    char route[5];   // 1-4 chars, A-Z 0-9           e.g. "2022", "202A"
    char eta[7];     // 1-6 chars, A-Z 0-9 space +   e.g. "7 MIN", "12 MIN", "NOW"
    bool flash;      // true only when this bus's ETA changed since the last board
};

struct DisplayBoard {
    DisplayRow rows[DISPLAY_ROWS];
    uint8_t    rowCount;       // 0-4; rows not sent are drawn as long dashes
    char       date[7];        // 1-6 chars, A-Z 0-9 space      e.g. "NOV 9", "NOV 10"
    char       time[9];        // 1-8 chars, 0-9 : space A M P  e.g. "2:10 PM"
    uint32_t   validForSec;    // board expires after this; 0 = display default
};

// Field rules: an invalid field (empty, too long, or with other characters) is
// never trimmed or altered. Invalid route/eta are drawn as a long dash, invalid
// date/time are left blank, and an error is logged (tag "display").

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

// Starts the display task and powers up the panel. Draws nothing.
// Call once, after initArduino(). Returns false if the task could not start.
bool displayInit();

// Cuts panel power. The image stays on the e-paper.
// Waits up to 60 s for any drawing to finish first (call displayWaitIdle()
// yourself to control the timeout). A later draw call powers the panel back up.
void displayPowerOff();

// false = the panel is stuck (an update or the init has run far too long).
// The display cannot recover from this by itself: reboot with esp_restart().
// Count such reboots and stop after a few in a row (see README).
bool displayIsHealthy();

// Waits until nothing is being drawn and nothing is waiting to be drawn.
// Returns false on timeout. Always call before cutting power or deep sleep.
bool displayWaitIdle(uint32_t timeoutMs);

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

// Call whenever the temperature sensor is read, and before the first draw:
// nothing is drawn until a temperature has been set, because without one it
// could be too cold for the panel.
// The display picks Fast/Slow from it and forwards it to the panel.
// Readings outside -40..85 C are ignored as sensor errors.
void displaySetTemperature(int celsius);

// Call when there is no temperature reading any more. Drawing is blocked until
// displaySetTemperature() is called again.
void displayClearTemperature();

// Current refresh mode. Blocked means draw requests are being refused.
DisplayMode displayGetMode();

// ---------------------------------------------------------------------------
// Screens (asynchronous; return false if refused: not initialised, or Blocked)
// ---------------------------------------------------------------------------

// The bus board. Resending an identical board is cheap: it is not redrawn,
// but it does reset the board's expiry.
bool displayBoard(const DisplayBoard& board);

// One block of centred text between plain black bars, e.g. "CONNECTING".
// Uppercased and word-wrapped automatically. Drawn with a clean refresh.
bool displayMessage(const char* text);

// White screen.
bool displayBlank();

// Low battery screen: a nearly empty battery symbol over "LOW BATTERY".
// Drawn with a clean refresh, like a message.
bool displayLowBattery();

// ---------------------------------------------------------------------------
// Bench patterns (drawn with a clean refresh, like a message)
// ---------------------------------------------------------------------------

// All black. (displayBlank() is all white.)
bool displayBlack();

// Checkerboard of 96-pixel squares across both halves of the panel.
bool displayChecker();

// Up to DISPLAY_TEXT_LINES lines of text, left-aligned, about 16 characters
// each (A-Z 0-9 space + - . / :). All lines together: 96 characters at most.
bool displayLines(const char* const lines[], int count);

// ---------------------------------------------------------------------------
// Testing only
// ---------------------------------------------------------------------------

// Forces Slow mode regardless of temperature (the real temperature is still
// forwarded to the panel). For testing Slow mode in warm conditions.
void displayTestForceSlow(bool on);
