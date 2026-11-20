// powerLog.h - LTC4015 battery charger on the walter-link board.
//
// Applies safe charge settings, enforces the charge temperature window (no
// charging near or below freezing), checks battery voltage and current, reads
// the board thermistor, and logs all charger settings and telemetry.
//
// The LTC4015 keeps charging on its own while the ESP32 sleeps, so the cold
// limit is also programmed into the chip (JEITA_T1), not only checked here.

#pragma once

// Receives blocks of log text for the SD card (one or more lines, no trailing newline).
typedef bool (*PowerLogSink)(const char* text);

// Finds the charger, applies the safe settings, logs every setting register and
// takes a first temperature reading. Charging stays suspended until a valid
// thermistor reading inside the charge window allows it. A lockout for cold or
// heat is remembered across restarts and deep sleep.
void powerSetup();

// Call once per minute. Re-applies the settings if the chip lost them, reads
// telemetry and the thermistor, enforces the temperature window and the
// voltage/current limits, and logs a telemetry line.
void powerLog();

// Sends the power log to `sink` from now on (pass nullptr to stop). Writes the
// full settings dump to it straight away.
void powerSetLogSink(PowerLogSink sink);

// Latest valid thermistor reading. Returns false if there is none (charger not
// found, thermistor open/shorted, or the last read failed).
bool powerTemperature(float& celsius);

// Temperature of the charger chip itself, for when the thermistor has no valid
// reading. It runs warmer than the surroundings, so it is only a rough guide.
// Returns false if the last read failed.
bool powerDieTemperature(float& celsius);

// Battery voltage per cell and current into the battery (positive = charging,
// negative = discharging) from the latest reading. Returns false if there is
// no valid reading (charger not found, read failed, or the chemistry jumpers
// are not Li-ion).
bool powerBattery(float& voltsPerCell, float& chargeAmps);

// false = the charger is not answering (never found, or lost after several
// minutes of failed reads). The battery and the charge limits are then unknown.
bool powerChargerFound();
