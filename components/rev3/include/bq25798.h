// bq25798.h - BQ25798 charger on the Walter-Link rev 3 board (one LiFePO4 cell).
//
// The charger powers up aiming for 4.2 V, which is too high for this cell, so
// charging is off in hardware (CE pulled high) until this code has written the
// 3.60 V limit, read it back, and only then driven IO8 low.
//
// Every write to the charger goes through one function with a fixed list of
// allowed (register, value) pairs. Nothing else can be written.
//
// All functions print what they do to the console and are safe to call from
// more than one task.

#pragma once

#include <stdint.h>

struct BqMeas {
    bool    valid;          // the charger finished a measurement; the values below are from it
    int     vbatMv;         // battery
    int     vsysMv;         // charger output (feeds the module's 3.74 V converter)
    int     vinMv;          // solar input
    int     ibatMa;         // into the battery (+ = charging)
    float   boardC;         // board thermistor; NAN if open, shorted or out of range
    float   dieC;           // charger chip
    uint8_t chargeState;    // 0 not charging, 1 trickle, 2 pre-charge, 3 fast, 4 taper, 6 top-off, 7 done
    bool    powerGood;      // input power is good
    uint8_t tempZone;       // charger's own zone bits: 8 cold, 4 cool, 2 warm, 1 hot
    uint8_t fault0, fault1; // fault status registers 0x20 and 0x21 (0 = none)
};

struct BqInitResult {
    bool present;           // the charger answered and identified itself
    bool wasReset;          // it had been reset since the last init (watchdog bits set)
    bool settingsOk;        // every setting read back correctly
    bool chargeAllowed;     // temperature inside 10..45 C, no fault, measurement valid
    bool ceLow;             // IO8 was driven low: charging is enabled
    const char* whyNot;     // why charging is not enabled ("" if it is)
    BqMeas meas;
};

// First thing after any reset: IO8 high (charging off) and the pins in a safe
// state. Also releases pins held through a deep sleep.
void bqPinsSafe();

// The full start-up sequence (specification section 4), printing each step.
// Returns true if the charger is present and every setting read back correctly.
// Charging is only enabled by this function or bqChargeOn(), never otherwise.
bool bqInit(BqInitResult& result);

bool bqPresent();           // found by the last bqInit()
bool bqSettingsOk();        // last bqInit() read everything back correctly
bool bqCharging();          // IO8 is low

// One measurement. Returns false if the charger is absent or did not finish.
bool bqMeasure(BqMeas& out);

// Turns charging on if a fresh measurement allows it and the last init was
// clean. Returns true if IO8 is now low.
bool bqChargeOn();

// IO8 high, then charging disabled in the charger as well.
void bqChargeOff(const char* why);

// Prints registers 0x00..0x48 raw, and the important ones decoded.
void bqDump();

// Call every few seconds while awake. While charging it checks that the
// charger has not reset to its 4.2 V default and that the temperature is still
// inside the window, and turns charging off if either fails.
void bqGuard();

// Before deep sleep: measurement off, confirm the charger watchdog is still
// disabled, then I2C pins released and the pull-up supply off. Returns true if
// charging may stay on through the sleep (IO8 is then still low).
bool bqPrepareSleep();

const char* bqChargeStateName(uint8_t state);
