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
6. Update the display (not implemented yet, see `displayUpdate()` in `main/main.cpp`).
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

Requires ESP-IDF 6.1 and the `esp32s3` target.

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
| SD power enable GPIO | Default IO0, active low: the Walter's 3.3 V output, switched on only while the log is written. Set -1 if the card is always powered. |
| Battery charger: sense resistors, thermistor values, highest charge current | Defaults match the walter-link board (4 mOhm / 3 mOhm, 10 k B3435 thermistor, 2.5 A). **Check the thermistor values and set the ceiling to what your cell allows.** |
| Gateway: enable, host, port, device id, device token | Needed for the Grafana dashboard and remote management. Off by default. |
| Power: deep sleep | On by default. Turn off (light sleep) if the display must be driven continuously. |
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
By default the card's supply (IO0, the Walter's 3.3 V output, active low) is
switched on only for the write. IO0 also powers the display on the `time`
branch; when that code is merged the two have to share the pin.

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
| `server/` | Gateway, Grafana dashboard, Docker Compose stack |
| `tests/host/` | Host unit tests |
