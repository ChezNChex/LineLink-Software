# Display component

Draws the bus arrival board and status messages on the 11.98" Pervasive
e-paper panel (960 × 768).

> **Status: implemented, first hardware test passed (2026-11-10).** All
> screens, the flash, placeholders, invalid-field handling, identical-skip and
> warm SLOW mode ran on the panel via the demo mode. Cold SLOW mode is still
> untested. Open decisions are marked **TODO**. The previous version is tagged
> `display-prototype`.

## Contents

- [Principle](#principle)
- [Using the display from main](#using-the-display-from-main) ← start here
- [Interface](#interface)
- [Data you pass in](#data-you-pass-in)
- [Screens](#screens)
- [Refresh behaviour](#refresh-behaviour)
- [Safety behaviour](#safety-behaviour)
- [Memory and build settings](#memory-and-build-settings)
- [Transition helper (testing only)](#transition-helper-testing-only)
- [Demo mode (testing only)](#demo-mode-testing-only)
- [Hardware](#hardware)
- [Known risks and TODOs](#known-risks-and-todos)

## Principle

**The display is a renderer, not a decision-maker.** Main decides *what* to
show and *when*. The display only knows *how* to draw it.

| Display side | Main side |
|---|---|
| Panel power, drawing, fonts, layout | When to fetch, sleep, wake, shut down |
| Fitting text to the screen | All text content ("7 MIN", "2:10 PM", "NOV 10") |
| Choosing FAST/SLOW refresh from the temperature | Reading the temperature sensor |
| Periodic anti-ghosting clean refresh | Sorting buses, choosing which to show |
| Flash effect when told to | Deciding which rows changed (sets `flash`) |
| Safety net if updates stop arriving | Shutting down early (cold, heat, low battery) |
| Reporting its own health | Rebooting when the display reports a hang |

The display never decides what information to show. Its only timers are
safety nets.

## Using the display from main

Checklist for main (the colleague's code):

1. **Calls are asynchronous.** Every draw call returns immediately. The display
   draws in its own task. A refresh takes a few seconds normally and **up to
   ~30 s when cold**. If several requests arrive while it is busy, only the
   newest is drawn.
2. **Startup order.** Call `initArduino()`, then `displayInit()`, then
   `displayMessage("CONNECTING")` **before** `modemSetup()`. Modem setup can
   take minutes. Showing a message first replaces any stale or half-drawn
   image left from before the reboot.
3. **Temperature.** Call `displaySetTemperature()` whenever the sensor is read.
   If the sensor can be read at boot, do it **before the first draw**; until a
   reading arrives the display assumes FAST refresh, which is out of spec when
   cold.
4. **After each fetch,** call `displayBoard()` with fully formatted text (see
   [Data you pass in](#data-you-pass-in)), and set `validForSec` (see
   [Safety behaviour](#safety-behaviour)). Resending an unchanged board is
   fine: it isn't redrawn, but it does keep the board from expiring.
5. **Flashing.** Set `flash = true` on a row **only when that bus's ETA
   changed** since the last board. Main tracks which bus is which; the display
   just obeys. Rows shift up when a bus leaves, so the display cannot work
   this out itself.
6. **Health check.** Call `displayIsHealthy()` every loop. If it returns
   `false`, the panel is stuck (see [Safety behaviour](#safety-behaviour)) and
   the display cannot recover by itself. Reboot with `esp_restart()`.
   **Count these reboots** in RTC memory (survives reboot) and after a few in
   a row stop rebooting: a dead panel would otherwise cause a reboot loop with
   the modem re-registering every minute or two.
7. **Main's own watchdog.** The display's safety nets cover the *screen* if
   main hangs, but nothing reboots the *device*. The ESP task watchdog
   currently only watches idle tasks (5 s). Subscribe main's loop to it with a
   timeout longer than its longest blocking step. Do **not** subscribe the
   display task (a SLOW refresh blocks it for ~30 s).
8. **Shutting down** (overnight, cold, heat, low battery):
   ```cpp
   displayMessage("TOO COLD");     // or whatever applies
   displayWaitIdle(60000);         // wait for the refresh to finish
   displayPowerOff();
   // ...then sleep / power down
   ```
   Never cut power or deep-sleep without `displayWaitIdle()` first. An
   interrupted refresh leaves a half-drawn screen.
   In deep sleep, hold the display's power pins (GPIO 0 and 10) with
   `gpio_hold_en()`, or they may float and re-power the panel while asleep.
9. **Shut down early.** The panel cannot update below −15 °C or above +60 °C,
   and a cold refresh takes up to 30 s. Shut down with margin, e.g. at
   **−12 °C** and **+57 °C**. Do the same for low battery, leaving enough
   charge for the final refresh. Outside the panel's range the display
   **refuses** to draw (see [Refresh behaviour](#refresh-behaviour)).
10. **Invalid text is not drawn.** A route or ETA that breaks the rules is
    drawn as a long dash and an error is logged. Check the log while
    developing.
11. **Logging.** The display logs through `ESP_LOG` with the tag `display`
    (invalid fields, refused updates, temperature warnings, update timings).
    Any log sink main sets up (serial, SD card) captures it automatically.
12. **Walter's 3V3 output (GPIO 0) is reserved for the display.** The display
    switches it on and off. Don't power anything else from it.

## Interface

Planned `display.h`. All functions are safe to call from any task.

```cpp
enum class DisplayMode { Fast, Slow, Blocked };   // Blocked = temperature out of panel spec

// Lifecycle
bool displayInit();                       // powers up panel; draws nothing
void displayPowerOff();                   // cut panel power; image stays on screen
bool displayIsHealthy();                  // false = panel stuck, main should reboot
bool displayWaitIdle(uint32_t timeoutMs); // true when nothing drawing or waiting

// Input
void displaySetTemperature(int celsius);
DisplayMode displayGetMode();

// Screens (asynchronous; return false if rejected, e.g. before displayInit)
bool displayBoard(const DisplayBoard& board);
bool displayMessage(const char* text);
bool displayBlank();                      // white screen

// Testing only
void displayTestForceSlow(bool on);       // force Slow mode; real temperature still forwarded
```

Rules:
- Calls before `displayInit()` are rejected and logged.
- A draw call after `displayPowerOff()` powers the panel up again
  automatically.
- "Idle" means nothing is being drawn **and** nothing is waiting to be drawn.
- The display task runs at a **lower priority than the modem library's
  tasks**. Rendering is CPU-heavy and must never starve UART handling.

## Data you pass in

```cpp
struct DisplayRow {
    char route[5];       // "2022", "202A"
    char eta[7];         // "7 MIN", "12 MIN", "NOW"
    bool flash;          // ETA changed since the last board
};

struct DisplayBoard {
    DisplayRow rows[4];
    uint8_t    rowCount;      // 0-4; missing rows are drawn as placeholders
    char       date[7];       // "NOV 9", "NOV 10"
    char       time[9];       // "2:10 PM", "12:10 PM"
    uint32_t   validForSec;   // 0 = display default; see Safety behaviour
};
```

| Field | Format | Max | Allowed characters |
|---|---|---|---|
| `route` | 1-4 characters | 4 | A-Z, 0-9 |
| `eta` | `NOW`, `7 MIN`, `99 MIN` (HR format **TODO**) | 6 | A-Z, 0-9, space, `+` |
| `date` | 3-letter month, space, day without leading zero | 6 | A-Z, 0-9, space |
| `time` | `h:mm AM` / `h:mm PM`, hour without leading zero | 8 | 0-9, `:`, space, A, M, P |

- Lowercase letters are accepted and drawn as uppercase.
- **Data fields are never trimmed or altered.** A field that is too long or has
  other characters is invalid. Invalid route or ETA fields are drawn as a long
  dash, and invalid date or time fields are left blank. Either way an error is
  logged. (Trimming `202AB` to `202A` would show a different, real route.)
- `rowCount` above 4 is treated as 4.
- Text is copied when you call; nothing points back to your memory afterwards.
- `flash` and `validForSec` do not count as visible content (see
  [Skip identical](#skip-identical)).

**ETA hours: TODO.** Probably up to `99 MIN`, then something like `1+ HR`.
Not decided yet. The allowed characters already include `+`.

## Screens

### Board

```
┌────────────────────────────────────────┐
│ ROUTE                              ETA │  black bar, white text (fixed)
├────────────────────────────────────────┤
│ 2022                             4 MIN │
├────────────────────────────────────────┤
│ 17                                 NOW │  4 rows, separator lines
├────────────────────────────────────────┤
│ 202A                            23 MIN │
├────────────────────────────────────────┤
│ ━━━━                              ━━━━ │  placeholder: row not sent
├────────────────────────────────────────┤
│ NOV 10                         2:10 PM │  black bar: date left, time right
└────────────────────────────────────────┘
```

- Rows are always 4. Rows main didn't send show **long dashes** in both
  columns (a drawn bar, not a font character). `rowCount = 0` gives four
  dashed rows.
- Route is left-aligned, ETA right-aligned.

### Message

```
┌────────────────────────────────────────┐
│                                        │  black bar, no text
│                                        │
│              CONNECTION                │  no separator lines
│               LOST ERROR               │  centred both ways
│                   53                   │
│                                        │
│                                        │  black bar, no text
└────────────────────────────────────────┘
```

- Free text, e.g. `"connection lost error 53"`. Uppercased and wrapped at
  spaces.
- Wrapping: whole words, up to 6 lines (about 16 characters per line). A word
  wider than a line is broken; text that still doesn't fit ends with `...`.
- In FAST mode a message is drawn with a **clean refresh**, so status screens
  never show ghosting. In SLOW mode a single SLOW update is already a full
  refresh, so nothing extra is done (a clean refresh would take ~90 s).
- Characters the font lacks become spaces. Messages never carry bus data, so
  this is safe.
- There are no built-in status codes. Main passes the text, e.g.
  `"CONNECTING"`, `"DISCONNECTED"`.

### Blank

Plain white screen.

### Fonts

Inter Display Bold bitmaps in `busfont.h`, tabular digits. Characters keep
the font's own spacing, widened only where needed so every pair of letters
and digits is at least 10 % of the capital height apart (ADA 703.5). Two sizes:
- `FONT_TEXT`: capitals at the ADA minimum of 5/8 in (66 px, from a panel
  measurement of 65 px = 1.58 cm). Bar labels, date, time, the ETA unit words
  ("MIN", "HR") and messages.
- `FONT_BIG`: 90 px (about 7/8 in). The route (white on a black pill) and
  the ETA number; an ETA with no digits ("NOW") is all large. Characters: `A-Z 0-9 space : - + . /`.
`busfont.h` is generated by `tools/gen_busfont.py` (it prints the ADA stroke,
width and spacing checks); change the size or characters there.

## Refresh behaviour

### FAST, SLOW and Blocked

The panel (11.98" "KS" film) has two update types:

| Type | Use | Panel spec |
|---|---|---|
| FAST | Normal operation. Short, little flashing. Ghosting builds up slowly. | 0 °C to +50 °C |
| SLOW (normal update) | Cold or hot. Full refresh with flashing. Up to ~30 s when cold. | −15 °C to +60 °C |
| none | Panel must not be updated. | below −15 °C, above +60 °C |

The display chooses automatically from `displaySetTemperature()`:
- **FAST** while 0 °C to +50 °C. **SLOW** outside that range.
- **Hysteresis:** after switching to SLOW, it returns to FAST only once the
  temperature is about 2 °C inside the FAST range, so it doesn't flip back and
  forth near the limits.
- **Blocked:** below −15 °C or above +60 °C the display **refuses to update**,
  following the manufacturer's policy (the library's own
  `checkTemperatureMode()` returns "no update" there). Requests are logged
  and dropped, `displayGetMode()` returns `Blocked`, and the screen keeps its
  last image. Main's early shutdown (checklist item 9) is the real
  protection; this is the backstop.
- **Before any temperature is given:** FAST. Out of spec when cold; the
  expected effect is a faded or ghosted image (unverified). Reading the
  sensor before the first draw avoids the question.
- The temperature is also passed to the panel itself, which uses it to adjust
  its drive timing in both modes. That's why it matters even in warm weather.

### Clean refresh (anti-ghosting)

- Automatic. Main never needs to request it.
- In FAST mode, a clean refresh (black → white → image) runs every **N** FAST
  updates (**TODO:** pick N, roughly hourly at one update per minute).
- Every message in FAST mode is drawn with a clean refresh.
- SLOW updates are already full refreshes, so they reset the count and never
  add a clean refresh.

### Flash

When a row has `flash = true`: that row's new ETA is drawn inverted (white on
black), then normal, **2 times**, then the final board.
- **Not done in SLOW mode** (too slow); the final board is drawn directly.
- Interrupted if a newer request arrives (see
  [Safety behaviour](#safety-behaviour)).
- **Provisional:** the effect lives in one small function and may be reworked.

### Skip identical

- If a request would show exactly what is already on screen, nothing is
  redrawn. Main can safely resend the same board every minute.
- "Visible content" means the screen type and all visible text. The `flash`
  and `validForSec` fields don't count, so resending the same text with
  `flash` set does **not** flash again.
- A skipped board still counts as received: it resets the expiry timer.
- The comparison is against the **last complete, normal frame** on the panel.
  While the screen shows anything else (a flash frame, the black/white frames
  of a clean refresh, an interrupted update, or nothing known after init or a
  failure), the screen counts as unknown and the next request is always drawn.

## Safety behaviour

E-paper keeps its last image with no power. If updates stop for any reason, old
bus times stay up looking current. These rules exist so the screen never shows
misleading information.

1. **Board expiry.** Each board carries `validForSec`. If no board arrives in
   that time (drawn or skipped), and no message or blank has replaced it, the
   display redraws the board as **four dashed rows with a blank footer**: no
   routes, no times, no stale clock. This catches main hanging, the fetch loop
   stalling or the modem freezing.
   - `validForSec = 0` means the display default (**TODO:** placeholder
     10 min).
   - **TODO:** the real value will depend on main's dynamic fetch timing (how
     far away the next bus is).
   - If a newer board is already waiting when expiry fires, the board wins.
   - Messages and blank screens don't expire.
   - The dashed fallback may be revisited (a message would tell riders why).
2. **Panel hang detection.** The Pervasive library waits **forever** if the
   panel stops responding (no timeout in `hV_HAL_GPIO_waitFor`), and freezes
   **forever** if the panel isn't detected at startup (`hV_HAL_exit`). The
   display can't recover from inside. It times **each individual panel
   update** and the init; if one exceeds its limit, `displayIsHealthy()`
   returns `false` and main reboots, which retries the panel from scratch.
   Limits: **60 s per update, 30 s for init.** Measured on 2026-11-10: FAST
   update 1.78 s, SLOW update 4.5 s at room temperature, init 0.2 s. The
   60 s limit leaves room for a cold SLOW update (expected up to ~30 s;
   **TODO:** measure in the cold and adjust). Timing single updates rather
   than whole requests keeps the limit independent of how many updates a
   flash or clean refresh needs.
3. **Never end on a flash frame.** If a newer request arrives during a flash
   or clean refresh, the sequence stops and the newer request is drawn. The
   last frame is always a complete, normal image of the newest request.
4. **Skip identical compares against the screen, not the request.** See
   [Skip identical](#skip-identical): an update that failed or was interrupted
   is retried, never skipped.
5. **Invalid data is never drawn as data.** Bad route or ETA fields become
   long dashes and are logged (see [Data you pass in](#data-you-pass-in)).
6. **Bad temperature readings are ignored.** Values below −40 °C or above
   +85 °C (common sensor failure values: −127 °C, 85 °C) are treated as
   unknown. The display keeps the last good value and logs a warning.
7. **Out-of-spec temperatures block updates** rather than driving the panel
   outside its rating (see [Refresh behaviour](#refresh-behaviour)).
8. **The footer clock is a staleness hint.** It shows the time of the last
   refresh. If updates stop, the clock visibly stops too, and the expiry
   fallback blanks it entirely.

## Memory and build settings

- The library keeps **two full frame buffers: 2 × 92,160 = 184 KB**. It
  allocates them with `new`, which on ESP-IDF **aborts** (crashes) if memory
  runs out rather than returning an error.
- The ESP32-S3 on the Walter has **2 MB embedded PSRAM** (confirmed from the
  chip's eFuses and at boot: "Found 2MB PSRAM device"). `sdkconfig` now
  **enables PSRAM** (`CONFIG_SPIRAM`, quad, 80 MHz) with
  `CONFIG_SPIRAM_USE_MALLOC`, so any allocation over 16 KB goes to PSRAM
  automatically, with a fallback to internal RAM if PSRAM were ever missing.
  The frame buffers land there without any library change (the library's own
  `BOARD_HAS_PSRAM` path was not used: it crashes if PSRAM is absent).
  - This is a build-wide setting that affects the whole project, not just
    the display. Agreed with both developers.
- **Measured (2026-11-10):** internal RAM free before `displayInit()` 278 KB,
  after 265 KB (the task stack). PSRAM free drops by 186 KB (the buffers).
- The demo mode logs free internal heap and free PSRAM before and after
  `displayInit()`.
- **Library patch:** `components/PDLS_Basic/src/Screen_EPD.h` has the `final`
  keyword removed from `class Screen_EPD` (one word, commented in place) so
  `display.cpp` can derive a class that exposes the slow update. Re-apply if
  the library is updated.

## Transition helper (testing only)

```cpp
bool boardFromBuses(busArray& buses, DisplayBoard& out);   // false if clock not set
```

Builds a board from the current `busArray` for testing, until main does its
own formatting. It lives in its own file and can be deleted later. It is the
only part of the display component that depends on the `data` component.
- Takes the first 4 buses, formats ETAs as `NOW` / `N MIN`, and fills in the
  date and time.
- **Refuses** (returns `false`) if the system clock isn't set yet, instead of
  producing 1970 dates and wrong ETAs.
- Has no memory between calls, so it never sets `flash`. Flashing is tested
  with the demo mode.
- Hour format: follows the ETA hours **TODO**.

## Demo mode (testing only)

Temporary code in `main.cpp`. On boot it shows:
1. a short message,
2. a long message (to check wrapping),
3. a board with fewer than 4 rows (to check placeholders),
4. a board with `NOW`,
5. a flash,
6. a board in **forced SLOW mode** (a test-only switch, with the *real*
   temperature still passed to the panel: faking a cold temperature would
   also give the panel wrong drive timing and make SLOW look broken when it
   isn't).

It then continues into the normal fetch loop using the transition helper. It
logs how long each update takes and the free heap/PSRAM.

**Before merging `display-support` into `main`,** remove the demo/test code
from `main.cpp` (the commits marked `TEST:`), so it doesn't land in main's code.

## Hardware

| Signal | GPIO | Notes |
|---|---|---|
| Walter 3V3 output enable | 0 | Driven LOW to turn on. **Reserved for the display.** |
| PCB enable | 10 | Driven HIGH to turn on |
| SPI SCK | 12 | |
| SPI MOSI | 13 | |
| Panel CS (master half) | 41 | ECSM |
| Panel CS (slave half) | 11 | ECSS |
| Busy | 38 | |
| DC | 39 | |
| Reset | 40 | |

Panel: `eScreen_EPD_1198_KS_06`, orientation 2.
Libraries: `PDLS_Common`, `PDLS_Basic`, `Pervasive_Wide_Large` (vendored in
`components/`).

**SD card (planned later): TODO pins.** If it shares the display's SPI lines
(GPIO 12/13), the bus needs a shared lock, because the display reconfigures
the bus speed on every update and holds it for seconds. On its own pins there
is no interaction.

## Known risks and TODOs

**Risks**
- **SLOW mode is tested warm only.** The library always uses FAST for this
  panel. SLOW calls the driver's normal update directly through a small
  subclass of `Screen_EPD` (see the library patch under
  [Memory and build settings](#memory-and-build-settings)). It worked at room
  temperature (4.5 s). Cold behaviour and timing are still unmeasured.
- **Measured refresh timings (2026-11-10, room temperature):** FAST 1.78 s,
  SLOW 4.5 s. So a message costs ~5.4 s (clean refresh + draw), a flash cycle
  ~7.2 s, a plain board 1.8 s.
- **"FAST before the first temperature" is unverified** as harmless. Reading
  the sensor before the first draw sidesteps it.

**TODOs and open decisions**
- Board expiry time (`validForSec`), tied to main's dynamic fetch timing;
  placeholder default 10 min.
- Expiry fallback: dashed board for now; maybe a message later.
- ETA hour format (e.g. `1+ HR` after `99 MIN`).
- Clean refresh interval N.
- Health time limit in the cold (60 s now; re-check after a cold SLOW
  measurement).
- Flash style (may be reworked).
- SD card pins (shared SPI bus or not).
- Minute clock: one update per minute costs power. Kept for now; revisit.
- Deep sleep: after a wake the display doesn't know what's on screen, so the
  first update always redraws. It could remember a fingerprint in RTC memory
  later.
- Text size: the 66 px capital height comes from one measurement (65 px =
  1.58 cm). Measure a capital on the panel; if it isn't 5/8 in (1.59 cm),
  correct MEASURED_CAP_* in tools/gen_busfont.py and regenerate.
