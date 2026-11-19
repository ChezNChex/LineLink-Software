# Over-the-air updates with BlueCherry

This branch is `main` ("Version 2") plus firmware updates over LTE through the
DPTechnics BlueCherry cloud. Nothing else is changed.

**Status: not compiled and not run.** The code follows the `bluecherry`
example of walter-modem 1.6.0 and was only type-checked against stand-in
headers. Try it on a bench board first.

## What the sign does

- At start-up, and then every 60 minutes, it checks in with BlueCherry.
- If an update is scheduled, it downloads it, installs it and restarts. The
  bus times are not refreshed while a download runs (many minutes on LTE-M).
- New firmware is only kept once it has started, joined the network and
  completed a BlueCherry check-in. If it restarts before that, the previous
  firmware comes back.

## One-time setup

1. Create an account at https://blueapp.bluecherry.io, add the board and note
   the 8 character device type id.
2. Delete your existing `sdkconfig` so `sdkconfig.defaults` applies (BlueCherry
   on, two app slots from `partitions.csv`, rollback on).
3. Enter the device type id:

   ```bash
   idf.py menuconfig
   ```

   LineLink > BlueCherry (over-the-air updates) > BlueCherry device type id.
4. Flash by USB once. The flash layout changes, so erase first:

   ```bash
   idf.py erase-flash
   ```

   ```bash
   idf.py build flash monitor
   ```

5. Watch the console. On first contact the board requests its certificate
   from BlueCherry, then logs `BlueCherry check done`.

## Sending an update

1. Change the code and build:

   ```bash
   idf.py build
   ```

2. Upload `build/LineLink.bin` on the BlueCherry web page and schedule it for
   the sign.
3. The sign picks it up at its next check (within the interval, or straight
   after a restart). Log lines are tagged `bluecherry`.

## Settings (menuconfig, LineLink > BlueCherry)

| Setting | Default |
| --- | --- |
| Check BlueCherry for firmware updates | on |
| BlueCherry device type id | empty, must be set |
| Modem TLS profile for BlueCherry | 1 |
| Check for updates every (minutes) | 60 |
| Longest time one check may take (minutes) | 30 |

## Limits

- Each app slot is 3 MB. A larger firmware needs a new `partitions.csv`, and a
  partition change cannot be sent over the air.
- An update is the whole firmware image over LTE; check the SIM's data plan.
- Updates are not signed. Anyone with access to the BlueCherry account can
  replace the firmware until Secure Boot is enabled.
- The check runs in the main loop, so it only happens when that loop runs.
  Version 2 waits up to 24 hours between loop passes on Sundays.
