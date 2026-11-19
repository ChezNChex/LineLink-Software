# LineLink

Firmware for a battery-friendly bus arrival sign built on the DPTechnics Walter
(ESP32-S3 + Sequans LTE-M modem). It fetches the next departures for one
Wichita Transit stop, shows them, and sleeps until the next poll.

- [docs/CHANGES.md](docs/CHANGES.md) explains what changed in version 3 and why.
- [server/README.md](server/README.md) covers the gateway and the Grafana dashboard.

## How a wake cycle works

1. Wake from deep sleep (or power on).
2. Check the battery charger: re-apply its settings, read the battery, run
   the safety limits (see "Battery charger" below).
3. Bring up the modem; attach to the network only if it is not still registered.
4. Set the clock from the network.
5. If buses are running: POST to the transit site, parse the departures.
6. Update the e-paper display (`components/display`).
7. Report to the gateway and apply any settings or command it returns.
8. Write the log of this cycle to the SD card.
9. Sleep. How long depends on how close the next bus is.

| Situation | Sleep |
| --- | --- |
| Next bus under 10 min | 2 min |
| Next bus 10 to 14 min | 3 min |
| Next bus 15 min or more, or none listed | 10 min |
| Outside service hours (before 04:00, from 23:00, Sunday) | until service starts, at most 6 h |
| Fetch failed | 1, 2, 4, 8, then 15 min |
| No network or modem not answering | as above, then 30 min after 6 failures and 1 h after 8; outside service hours until service starts |

Every sixth failure in a row the sign restarts and fully resets the modem.
With the gateway enabled, the remote setting "Report every N wake-ups" is the
main power lever: each report is a second HTTP request.

The intervals and service hours can be changed remotely. No sleep is shorter
than 30 s.

## Building

Requires ESP-IDF 6.1 and the `esp32s3` target. [SETUP.md](SETUP.md) covers the toolchain and known build problems.

```bash
idf.py set-target esp32s3
```

```bash
idf.py menuconfig
```

```bash
idf.py build flash monitor
```

`sdkconfig.defaults` holds the power-relevant project settings (80 MHz CPU,
single core, no log colours, unused modem protocols off). It is only applied
when no `sdkconfig` exists. **If you built the project before, delete your
`sdkconfig` once** so the defaults take effect, then redo any personal settings
in `menuconfig`.

### Settings to check in `menuconfig` under "LineLink"

| Setting | Why |
| --- | --- |
| SD card logging: CLK / CMD / DAT0 pins | Defaults are GPIO 5 / 4 / 6 (SD-MMC, 1-bit), as on the walter-link board. |
| SD power enable GPIO | -1 with the display (the main loop switches IO0 for both). Without the display: IO0, active low, on only while the log is written. |
| Battery charger: sense resistors, thermistor values, highest charge current | Defaults match the walter-link board (4 mOhm / 3 mOhm, 10 k B3435 thermistor, 2.5 A). **Check the thermistor values and set the ceiling to what your cell allows.** |
| Gateway: enable, host, port, device id, device token | Needed for the Grafana dashboard and remote management. Off by default. |
| Power: deep sleep | Off by default with the display (light sleep, board redrawn every minute). On by default without it. |
| Power: PSM, eDRX | Requested by default; the network decides. The log and dashboard show whether PSM was granted. |
| Power: skip the 1 s delay before deep sleep | Off by default. Saves about a second awake per poll; enable once the sign works on the bench. |
| Time zone | US Central by default. |

## SD card logs

Everything logged with `ESP_LOGx` during a wake cycle is appended to
`/LOG/YYYYMMDD.TXT` on the card (FAT32 with an MBR partition table, SD-MMC 1-bit mode) just before the sign sleeps.
Each cycle starts with a header line written at the end of that cycle:

```text
=== 2026-11-18 12:44:17 CST fw 3.0.0 rst deepsleep boot 1 wake 57 fails 0 awake 6210 ms: far ===
```

- A cycle that ends before the clock was set goes to `/LOG/NOTIME.TXT`, which
  starts over when it reaches the size limit.
- If a cycle hangs, crashes or browns out before it can write its log, its last
  1.5 KB of output is kept in RTC memory and appears at the top of the next
  cycle's log between `--- end of a previous cycle ... ---` markers.
- Old daily files are deleted on cold boot and every 200 wake-ups, keeping the
  30 newest.
- Without a working card the sign runs normally, reports `sd_ok = 0` and an
  `sd-fail` event to the gateway, and after three failed cycles only tries the
  card again after every 20 skipped cycles.
- Not in the log: the transit page itself, and panic backtraces (they go to
  the serial console only). The remote "Fetch SD card log" command returns the
  end of today's file; older days need the card.
- At log level 4 (debug) the modem traces can overflow the 8 KB RAM buffer; the
  end of the cycle is what gets dropped. Raise "RAM log buffer" for debug work.

**Wiring and power:** an SD card that stays powered typically draws 0.1 to
0.5 mA when idle, which is far more than the rest of the sign in deep sleep.
The card is powered from the Walter's 3.3 V output (IO0, active low), which
also powers the display. With the display enabled the main loop switches it:
on for a redraw and for the log write, off during every sleep. Without the
display it is switched on only for the write.

## Display

The 11.98" e-paper panel is driven by `components/display` (see its README).
What the main loop shows:

| Situation | Screen |
| --- | --- |
| Power-on, restart | `CONNECTING` |
| In service, fetch worked | Board: up to four buses, date and time |
| Between fetches | The same board, counted down and redrawn every minute |
| Fetch failed | The last board keeps counting down for up to 20 minutes, then `NO CONNECTION` |
| No network, modem fault, no clock | `NO CONNECTION` |
| Outside service hours | `NOT IN SERVICE` |
| Battery below the shutdown voltage | `LOW BATTERY` |

- **Light sleep is the default with the display.** The ESP32 wakes for a
  second or two every minute to redraw the board; the modem stays in power
  saving and is only used at the poll intervals. This costs more than deep
  sleep (the ESP32 draws around 1 mA asleep and each redraw takes about 2 s)
  but the board would otherwise show stale times for up to 10 minutes.
- **The panel is off whenever it is not being redrawn.** After each redraw
  the display PCB is switched off with its enable pin (IO10) and the 3.3 V
  output (IO0) with it; the next redraw powers it up again. If the fast
  refresh ghosts after such a power cycle, turn off "Switch the display off
  between updates" in menuconfig.
- Off-hours and failure backoff use deep sleep with the panel powered off;
  the message stays on the e-paper. The next wake-up starts with a full
  black/white clean refresh.
- The battery thermistor is used as the panel temperature (slow refresh
  below 0 C, no refresh below -15 C or above 60 C). It is an approximation;
  turn it off in menuconfig if it misbehaves.
- A panel that hangs restarts the sign; after three hangs in a row the
  display is left off until the sign is power-cycled.
- The 3.3 V output (IO0) powers both the panel and the SD card.

## Battery charger

The walter-link board's LTC4015 forgets its settings when it loses power and
then defaults to 8 A, so the sign re-applies them on every wake-up, reads the
battery and suspends the charger when a limit is exceeded (cell above 4.25 V,
current above 1.3 x the setting + 0.1 A, thermistor above 45 C or below 0 C).

- Needs the **Li-ion programmable jumpers** (CHEM1 = L, CHEM0 = L). With any
  other setting the charge current cannot be set and the sign keeps the
  charger suspended.
- The charge current is the remote setting "Battery charge current"
  (default 1000 mA, steps of 250 mA with the 4 mOhm sense resistor).
- A tripped limit latches: charging stays off until "Resume charging / clear
  alarm" in the control panel, or a power cycle.
- The sign only looks at the charger when it wakes. Between wake-ups the
  chip's own protections are all there is; see docs/CHANGES.md for what that
  means if the chip resets while the sign sleeps.
- Log lines are tagged `charger`; one line per wake-up shows voltages,
  currents, temperatures and the charger state.

## GPS position

Off by default. Switch it on per sign from the control panel:

- **"GPS fix every (hours)"**: 0 = off (default), up to 168. 24 is a sensible
  value for a sign that should not move.
- **"Locate now (GPS)"**: one fix at the end of the sign's next wake-up,
  whatever the setting.

The modem cannot use LTE and GPS at the same time, so a fix is taken last in
a wake-up, after the report: the sign downloads satellite assistance data if
it is out of date, detaches from the network, waits up to 120 s for a fix and
sleeps. The position is written to the SD log (`GPS: lat, lon, accuracy`) and
sent with the **next** report; the dashboard's "Location" section shows it on
a map. A fix that is due waits up to 6 hours for an off-hours sleep, when the
radio is switched off anyway and the fix costs no extra network attach.

- Needs a GNSS antenna on the Walter and a view of the sky. A failed attempt
  is reported as `gps-fail:<reason>` and retried six hours later.
- Each attempt keeps the sign awake with the radio busy for up to two to
  three minutes, and the wake-up after it has to attach to the network again.
  Daily is cheap; hourly is not.
- No fix is taken while the battery is low or a cycle has failed.

## Low battery

The charger measures the battery on every wake-up, before the modem starts.

- Below **3.4 V** per cell the sign sends one last report (event
  `low-battery:<mV>`), shows `LOW BATTERY`, switches the radio and the
  display off and goes into deep sleep.
- It then wakes every 30 minutes for a fraction of a second to service the
  charger and read the voltage, without modem, display or SD card.
- At **3.6 V** it resumes normally (event `battery-ok:<mV>`).

Both voltages are remote settings ("Low battery: shut down below" and
"resume from"); the resume voltage is always kept at least 100 mV above the
shutdown voltage. A sign without a battery, or without a fresh reading, is
never treated as low. The voltage is read with the modem idle, so it sags
further once the modem transmits: leave margin above the cell protection's
cut-off.

## Tests without hardware

```bash
sh tests/host/run.sh
```

```bash
python3 -m unittest discover -s server/gateway
```

The first runs the parser, schedule, configuration, JSON and charger arithmetic code on your
computer against a captured transit page. The second tests the gateway.

## Layout

| Path | Contents |
| --- | --- |
| `main/` | Wake cycle, sleep, recovery, `Kconfig.projbuild` |
| `components/data/` | Departure parser, sleep schedule, configuration, JSON helpers, charger arithmetic (no ESP-IDF dependencies) |
| `components/internet/` | Modem, HTTP, telemetry client |
| `components/storage/` | SD card log, configuration in NVS |
| `components/power/` | LTC4015 battery charger |
| `components/display/` | E-paper board and messages |
| `components/PDLS_*`, `components/Pervasive_Wide_Large/` | Vendored Pervasive Displays libraries |
| `server/` | Gateway, Grafana dashboard, Docker Compose stack |
| `tests/host/` | Host unit tests |
