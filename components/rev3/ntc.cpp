// ntc.cpp - see ntc.h.

#include "ntc.h"

#include <cmath>

const float NTC_BOARD_KOHM[NTC_POINTS] = {
    195.652f, 148.171f, 113.347f, 87.559f, 68.237f, 53.650f, 42.506f, 33.892f, 27.219f, 22.021f,
    17.926f, 14.674f, 12.081f, 10.000f, 8.315f, 6.948f, 5.834f, 4.917f, 4.161f, 3.535f,
    3.014f, 2.586f, 2.228f, 1.925f, 1.669f, 1.452f, 1.268f, 1.110f, 0.974f, 0.858f,
    0.758f, 0.672f, 0.596f, 0.531f };

const float NTC_SCREEN_KOHM[NTC_POINTS] = {
    197.388f, 149.395f, 114.345f, 88.381f, 68.915f, 54.166f, 42.889f, 34.196f, 27.445f, 22.165f,
    18.010f, 14.720f, 12.099f, 10.000f, 8.309f, 6.939f, 5.824f, 4.911f, 4.160f, 3.539f,
    3.024f, 2.593f, 2.233f, 1.929f, 1.673f, 1.455f, 1.270f, 1.112f, 0.976f, 0.860f,
    0.759f, 0.673f, 0.598f, 0.532f };

static const float TABLE_START_C = -40.0f;
static const float TABLE_STEP_C = 5.0f;

float ntcCelsius(const float table[NTC_POINTS], float kohm)
{
    // Half a percent beyond either end still counts as the end point, so a
    // reading exactly at -40 or 125 C is not lost to rounding.
    if (!(kohm > 0.0f) || kohm > table[0] * 1.005f || kohm < table[NTC_POINTS - 1] * 0.995f) {
        return NAN;
    }
    if (kohm > table[0]) kohm = table[0];
    if (kohm < table[NTC_POINTS - 1]) kohm = table[NTC_POINTS - 1];
    for (int i = 0; i < NTC_POINTS - 1; i++) {
        if (kohm <= table[i] && kohm >= table[i + 1]) {
            float span = logf(table[i]) - logf(table[i + 1]);
            float part = (logf(table[i]) - logf(kohm)) / span;      // 0 at point i, 1 at point i+1
            return TABLE_START_C + TABLE_STEP_C * (static_cast<float>(i) + part);
        }
    }
    return NAN;
}

float boardNtcKohm(float f)
{
    static const float R_TOP_KOHM = 5.49f;        // REGN to TS
    static const float R_PARALLEL_KOHM = 47.0f;   // across the thermistor
    if (!(f > 0.0f) || !(f < 1.0f)) {
        return NAN;
    }
    float rp = R_TOP_KOHM * f / (1.0f - f);       // thermistor and 47 k together
    float conductance = 1.0f / rp - 1.0f / R_PARALLEL_KOHM;
    if (!(conductance > 0.0f)) {
        return NAN;                               // reads higher than 47 k alone: open thermistor
    }
    return 1.0f / conductance;
}

float screenNtcKohm(float volts)
{
    static const float R_TOP_KOHM = 10.0f;
    static const float SUPPLY_V = 3.3f;
    if (!(volts > 0.0f) || !(volts < SUPPLY_V)) {
        return NAN;
    }
    return R_TOP_KOHM * volts / (SUPPLY_V - volts);
}
