# LineLink version 3: what changed

Date: 2026-11-18. Compared against commit `e7f08c1` ("Version 2"). On branch `v3-integration`.

## Read this first: what has and has not been tested

| Part | Status |
| --- | --- |
| Departure parser, sleep schedule, settings, JSON helpers | **Tested** on a PC: 335 checks (including the charger arithmetic and safety limits) (`tests/host`), plus a reviewer's fuzzing (about 1 million parses, no memory errors) and a comparison against all 1,143 live stop pages. |
| Gateway | **Tested**: 32 unit tests; reviewers also ran it locally with the simulator, the control page in a browser, and connection floods. |
| Dashboard queries | **Tested**: all 40 queries run against simulated and deliberately awkward data. |
| Dashboard in Grafana, Docker Compose stack | **Not run.** No Docker on this machine. The panels have never been rendered. |
| Firmware (modem, sleep, SD card, charger, telemetry, main loop) | **Not compiled, not run.** No ESP-IDF toolchain here and too little disk to install one. It was type-checked against hand-written stand-ins for the ESP-IDF and modem headers and read against the real `walter-modem` 1.6.0 source. That is not a build. |
| Power consumption | **Not measured.** Every figure below is an estimate. |

Expect the first real build to need small fixes. Flash it on the bench with a serial monitor first.

All ten review rounds were run, each by a fresh independent reviewer, and
every round's findings were fixed. The fixes from round 10 itself (four small
ones) have not been re-reviewed, and neither has the battery charger support,
which was added after the reviews. The final reviewer's verdict: go for a bench
flash with a serial console and a current meter; not ready for unattended
battery deployment until it has been built, run and measured.

## Merge with the `time` and `display-support` branches

Branch `v3-integration` merges `origin/time` (which already contains `display-support`) into version 3.

| From `time` | What happened to it |
| --- | --- |
| `components/display`, the vendored Pervasive libraries, PSRAM settings, `SETUP.md`, dev container, `tools/` | Kept unchanged, apart from one sentence in the display README about the shared 3.3 V output. |
| `main.cpp`, `modemSetup.*`, `busEntry.*` | Version 3's files kept. The branch's versions had the bugs listed in the review (time read once, memory corruption in `busArray::update()`, double sleep). Their behaviour is reimplemented: board after each fetch, countdown redraw every minute in light sleep, `CONNECTING` at boot, restart on a stuck panel. |
| `components/SD_Card` | Removed. It truncated the log on every write and power-glitched the display. Version 3's SD log replaces it, on the same pins. |
| Bytes-received counter (`receiveDataUsage`) | Not carried over. |

New in the merge:

- The 3.3 V output (IO0) is switched by the main loop for both the display and the SD card. The log is always written before the panel and the output are powered off.
- The display is switched off with its enable pin (IO10), together with the 3.3 V output, after every redraw and before every sleep. Unverified: that the fast refresh stays clean after the panel has been power-cycled; there is a menuconfig switch to keep it powered instead.
- Light sleep is the default while the display is enabled; off-hours and failure backoff still use deep sleep with the panel off. This raises the power estimate above considerably during service hours: the earlier 3 to 10 mA figure assumed deep sleep and no display.
- The battery thermistor from the charger is passed to the display as the panel temperature.
- A stuck panel restarts the sign at most three times in a row.
- Low-battery shutdown: below 3.4 V per cell the sign reports once, shows `LOW BATTERY`, and deep-sleeps with radio and display off, checking the voltage every 30 minutes until it is back at 3.6 V. Both thresholds are remote settings. The numbers are a starting point for one Li-ion cell, not measured on this pack.
- `sdkconfig.defaults`: single-core removed (the display task is pinned to core 1), PSRAM and a 1 ms tick added.

Not verified: the merged firmware has not been compiled. `main.cpp` was type-checked against stand-in headers with the real `display.h`; `display.cpp` and the Pervasive libraries could not be checked here at all. Version 3 targets ESP-IDF 6.1 and walter-modem 1.6.0; whether `arduino-esp32 ^3.1.0` builds against that ESP-IDF version is unknown.

## Bugs found in the original code

| Where | Bug |
| --- | --- |
| `main.cpp` | `hour_buffer[2]` is too small for `"%H"`, so `strftime` wrote nothing and `stoi` read garbage. |
| `main.cpp` | `strftime(..., "A", ...)` instead of `"%A"`: the Sunday check never matched. |
| `main.cpp` | The time was read once before the loop and never refreshed. |
| `main.cpp` | The time zone was set only inside `parseData`, after `localtime` had already been used. |
| `main.cpp` | `getETA(0)` is -1 when no bus is listed, which hit the `esp_restart()` branch: a reboot loop whenever the stop had no departures. |
| `main.cpp` | `hour > 22` only matched 23:00; printing happened before sorting. |
| `modemSetup.cpp` | `getClock` was called with a callback and returned immediately, so the clock could be unset when first used; an invalid modem time (-1) was written to the system clock. |
| `modemSetup.cpp` | `"CST6CDT"` has no daylight saving rules. |
| `modemSetup.cpp` | `getData` slept a fixed 13 s and then read the buffer whether or not a response had arrived; a failed request re-parsed the previous page. |
| `modemSetup.cpp` | The buffer was written by the modem task and read by the main task with no locking. |
| `modemSetup.cpp` | 12 PM was computed as 24:xx and 12 AM as 12:xx; no handling of departures after midnight. |
| `modemSetup.cpp` | Route and time were cut out with fixed character offsets; parsing stopped at the first row without a time, hiding every later route. |
| `modemSetup.cpp` | `lteDisconnect` could loop forever; a failed modem start waited 30 s at full power and restarted, forever. |
| `modemSetup.cpp` | The whole 10 KB page was logged over the serial port on every poll. |
| headers | No include guards; `espPrint` declared but never defined. |

## Power

The prototype never slept: the CPU ran at 240 MHz in `vTaskDelay`, the modem stayed attached, and each poll held 13 s of fixed delays.

| Change | Effect |
| --- | --- |
| Deep sleep between polls (light sleep selectable) | ESP32 about 10 µA instead of tens of mA while waiting. |
| LTE PSM and eDRX requested; radio switched off for sleeps of 30 min or more | Modem sleeps between polls. Whether PSM is granted depends on the network and is reported in telemetry. |
| No fixed delays; the response is awaited with an event | About 13 s less awake per poll. |
| No fetch outside service hours; sleep until service starts (6 h check-in) | Nights and Sundays cost almost nothing. |
| 80 MHz CPU, single core, quiet boot, bootloader skips image check on wake | Lower current while awake, faster wake. |
| HTTP connections closed before sleeping | Lets the modem sleep sooner (unverified). |
| A few seconds of patience before re-attaching after a wake | Avoids a full network attach if the modem briefly reports "searching" when leaving power saving (unverified). |
| Failure handling: growing backoff, radio off or modem reset before sleeping, a cycle watchdog, backoff after repeated crashes or brownouts, telemetry backoff when the gateway is down | A fault cannot keep the sign awake or reboot-looping. |

**Estimate, not a measurement:** the final reviewer walked a normal cycle command by command and guessed 8 to 15 s awake with a gateway report, 5 to 9 s without. At 50 to 100 mA awake and polls every 2 to 10 minutes that suggests low single-digit to about 10 mA average during service and well under 1 mA off hours, excluding the display. The real figure depends on whether your network grants PSM, the SD card (an always-powered card idles at 0.1 to 0.5 mA, more than everything else asleep), and the display. Measure it.

What to measure on the bench: sleep current with PSM granted and with PSM refused, awake seconds per cycle, and the "registered in N ms" log line on warm wakes (it should be well under a second; thousands mean the modem re-attaches every time).

Cheapest further savings, both off by default: set "Report every N wake-ups" above 1 (each report is a second HTTP request), and enable "Skip the modem library's 1 s delay before deep sleep" after bench testing.

## SD card logging

All `ESP_LOGx` output of a cycle is buffered in RAM and appended to `/LOG/YYYYMMDD.TXT` just before sleep, under a header with time, firmware, reset reason and counters. The card is mounted only for that write. The last 1.5 KB of output is also kept in RTC memory, so the log of a cycle that hung, crashed or browned out appears at the start of the next one. Details in the README.

The card is driven in SD-MMC 1-bit mode on CLK 5, CMD 4, DAT0 6, with its supply switched by IO0 (active low), taken from the `time` branch's working SD code. IO0 is also the display's supply: when the display is merged, the two must share it (the log writer switches it off after each write). The `time` branch ramps IO0 with PWM when switching on; this code switches it directly, as the display code does.

## Battery charger (LTC4015)

Ported from the Arduino bring-up sketch (`walter_link_charger_test`, rev5) into `components/power` (I2C and chip handling) and `components/data/chargerMath.*` (register scaling and safety limits, host-tested). The same bit-banged 10 kHz I2C on IO1 (bus power), IO2 (SDA) and IO42 (SCL).

On every wake-up, before the modem starts, the sign:

1. Writes the charge current into all JEITA regions and turns on C/x termination at 10 % and JEITA, but only if the chip does not already hold them. If they cannot be written and verified (wrong chemistry jumpers, bus errors) the charger is **held suspended** so it never runs at the chip's 8 A default.
2. Reads battery, input and system voltage, battery and input current, the thermistor and the chip temperature. On battery alone it switches the chip's measurement system on for the reading and off again.
3. Suspends the charger and latches an alarm if the cell is above 4.25 V, the charge current is above 1.3 times the setting plus 0.1 A, or the thermistor reads above 45 C or below 0 C. The alarm stays latched through sleep until "Resume charging" is pressed in the control panel, or the sign loses power.

The charge current (default 1.0 A, 0.25 to 2.5 A) is a remote setting; `LINELINK_CHARGER_MAX_MA` in menuconfig caps it. "Stop charging" and "Resume charging / clear alarm" are remote commands. The dashboard has a "Battery and charger" section.

Differences from the sketch, and limits:

- **The sign only checks the charger when it wakes**, every 2 to 10 minutes in service and as rarely as every 6 hours off-hours (the sketch checked every 2 s). In between, only the chip's own protections apply: the 4.2 V charge limit, JEITA, C/x and its timers. If the chip loses power and comes back while the sign sleeps, it charges at its 8 A default until the next wake-up. The sketch has the same gap for up to 2 s; here it can be hours. A sense resistor sized so that the chip's maximum is safe for the cell would close it in hardware.
- **Fixed-chemistry jumpers stop charging.** The sketch allowed charging with the Li-ion 4.2 V fixed jumpers on a bench supply (`ALLOW_FIXED_CHEM_ON_BENCH = true`). The firmware holds the charger suspended instead, unless "BENCH ONLY: allow charging with the fixed Li-ion 4.2 V jumpers" is enabled in menuconfig. If your board still has CHEM = H H, the battery will not charge until it is re-jumpered to CHEM1 = L, CHEM0 = L.
- The bus power pin (IO1) is held high through sleep, as in the sketch. Switching it off in sleep is a menuconfig option, off by default because it is unverified that the chip keeps its settings without DVCC.
- A power cycle of the sign clears a latched alarm; the limits are checked again on that first wake-up.
- The rise-time measurement, register dump and serial commands of the sketch are not ported; use the sketch for bring-up.
- Not run on hardware. The register addresses and scale factors are taken from the sketch unchanged. Wait time for the measurement system on battery (up to 0.5 s) is a guess.
- The battery current is sampled while the sign is awake, so it shows awake current, not the average. The LTC4015's coulomb counter could measure the true average; it is not used yet.

## GPS position

Optional and **off by default**: the remote setting "GPS fix every (hours)" (0 = off) or the "Locate now" command switch it on. A fix is taken with the modem's GNSS receiver at the end of a wake-up, logged to the SD card and reported on the next wake-up; the dashboard has a "Location" section with a map, the last position, and a table of fixes. Details in the README.

Not run on hardware. The sequence (clock check, assistance update, detach, single fix) follows the modem library's `positioning` example for walter-modem 1.6.0. Unverified: how long a fix takes at the sign's location, and that the modem re-attaches cleanly on the wake-up after a fix. The map panel has never been rendered in Grafana.

## Grafana and remote management

`server/` holds a small gateway (Python standard library, SQLite), a provisioned Grafana dashboard (40 panels in 7 sections) and a Docker Compose file. Each sign has its own token derived from a master secret on the server. The sign posts one JSON report per wake-up; the answer can carry new settings or a command (`reboot`, `logs`, `chg_stop`, `chg_resume`, `locate`), so management costs no extra radio time. Settings and commands are entered in a control page served by the gateway and embedded in the dashboard. See `server/README.md`. The gateway is off in the firmware by default.

Not done: Grafana alert rules; HTTPS (needs a TLS profile in the modem and a reverse proxy in front of the gateway).

## Review rounds

| Round | Focus | Main findings, all fixed |
| --- | --- | --- |
| 1 | Modem API | Discarding a response with a short buffer would desynchronise the AT stream; a stale "connection closed" event cut the next request's timeout to 3 s; firmware timeout shorter than the modem's; invalid signal values reported. |
| 2 | Power and recovery | Reboot loop after brownout or panic; gateway outage kept the sign awake 45 s per cycle; failure backoff ignored off-hours; modem left searching on watchdog paths; SD status always reported as failed. |
| 3 | SD logging | Reset reason filtered out of the log; logs of crashed cycles lost; "fetch log" returned the wrong data; a full file counted as a dead card. |
| 4 | Gateway security | One shared token let any sign impersonate another (now per-sign tokens); a recreated database would reset every sign to defaults; a sign could push the settings version out of the firmware's range; a dashboard variable allowed token phishing. |
| 5 | Dashboard | Power and health panels ignored wake-ups that never reported, so they looked best when the sign was struggling; one sleep current could not model PSM refused. |
| 6 | Parser and schedule (fuzzing) | "Skipped" buses shown as coming; truncated pages accepted; the entry cap could drop the soonest bus; pages over 20 KB rejected (three stops today; buffer now 50 KB). |
| 7 | Whole-firmware regression | A crash loop lost every crash log after the first; false "previous cycle crashed" markers; reset-pin hold not lasting through sleep; SD-less builds reporting a card failure. No compile breaks found. |
| 8 | Firmware, gateway, dashboard and docs against each other | `.env.example` told users to flash the master secret; dashboard missed failed wake-ups after recovery restarts; gateway dropped events after an outage; "overdue" ignored the report interval. |
| 9 | Server, re-reviewed after its changes | Three denial-of-service paths demonstrated (stalled connections, bad-token flood, one token filling the disk), now bounded by a request deadline, connection cap and per-sign rate limit; control page could not push defaults after a database loss; dashboard lost the first interval of a range. |
| 10 | Final go/no-go | Sign went silent on the dashboard while only the transit site was down; sleeping path waited on a modem known to be stuck; one bad registration read forced a full re-attach; "fetch log" could lose the RAM copy. |

## First flash: what is most likely to go wrong

From the final review, most likely first:

0. **Charger.** Watch the `charger:` lines on the first boot. `Chemistry jumpers are ...` means charging is held off until the jumpers are changed. `Charge settings written` should appear once after power-on and not again on later wake-ups. `No fresh measurements (measurement system off)` on battery means the 0.5 s wait is too short.
1. **Compile errors.** Never built against real ESP-IDF 6.1. Most likely in `sdLog.cpp` (SD macros in C++), a format warning treated as an error, or a missing component in a `REQUIRES` line. Fix per the compiler message.
2. **SD card.** Console: `sdlog: SD card mount failed`. The card must be FAT32 with an MBR partition table. The SD-MMC mount was rewritten from the SPI version without a compile, so check this code first if a good card fails.
3. **Modem not answering after a power-saving sleep.** Console: `Modem initialization failed` on every wake, alternating with restarts. Try with PSM disabled to confirm.
4. **Re-attach on every wake.** `Connecting to the network...` on warm wakes.
5. **PSM refused by the network.** `PSM not granted by the network`. Measure sleep current; consider lowering the radio-off threshold (minimum 300 s).
6. **Closing an already-closed HTTP connection is slow.** A long gap between the `Sleeping N s` and `Summary:` lines.
7. **No network time.** `Modem has no valid network time`, sleep reason `no-clock`; the sign cannot fetch without a clock.
8. **App too large for the default partition.** The build ends with a size error; pick a larger single-app partition table.
9. **Stale `sdkconfig`.** `sdkconfig.defaults` is ignored if an `sdkconfig` already exists: delete it once.

## Known limits

- The display flash effect (`flash`) is never used, and ETAs above 99 minutes show as `1+ HR`, as on the `time` branch.
- The display runs the CPU at 80 MHz; redraws will be slower than the 1.8 s measured on the `time` branch.
- The sign now really stops polling outside 04:00 to 23:00 and on Sundays. The prototype's time bugs meant it polled around the clock.
- Without network time the sign does not fetch; the prototype carried on with wrong ETAs.
- Bodies over 50 KB (and anything near 64 KB, a modem library limit) cannot be received; the busiest stop today is 46 KB.
- The gateway has no per-IP limits; put a reverse proxy in front before exposing it widely. Grafana runs with HTML sanitising off so the control page can be embedded.
- The dashboard has no alert rules.

- A mistyped stop id cannot be told from a stop with no service: the transit site answers both the same way.
- A bus is dropped as "departed" by the sign's clock; a clock one minute fast drops a bus that is due now.
- The modem's supply voltage reading is passed through as millivolts; the unit is unconfirmed.
