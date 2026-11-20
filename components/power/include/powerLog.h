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
// thermistor reading inside the charge window allows it.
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
