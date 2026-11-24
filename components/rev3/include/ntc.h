// ntc.h - the two 10 k thermistors on the Walter-Link rev 3 board.
//
// Pure maths (no hardware), so it can be tested on a computer.

#pragma once

// Resistance in kOhm at -40, -35, ... 125 C (34 points), from the Murata tables.
constexpr int NTC_POINTS = 34;
extern const float NTC_BOARD_KOHM[NTC_POINTS];    // NCP18XH103, read through the charger
extern const float NTC_SCREEN_KOHM[NTC_POINTS];   // NXFT15XH103, read by the ESP32 on IO7

// Temperature for a resistance, interpolated on log(R) between table points.
// Returns NAN if the resistance is outside the table (-40..125 C) or not positive.
float ntcCelsius(const float table[NTC_POINTS], float kohm);

// Board thermistor from the charger's TS reading (register 0x3F as a fraction
// of REGN, 0..1). The thermistor has 47 k across it and 5.49 k above it.
// Returns NAN if the fraction cannot come from a real thermistor.
float boardNtcKohm(float fractionOfRegn);

// Screen thermistor from the voltage on IO7: 10 k to 3.3 V above it.
// Returns NAN outside 0..3.3 V.
float screenNtcKohm(float volts);
