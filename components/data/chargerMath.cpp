#include "chargerMath.h"

#include <cmath>

namespace ltc4015 {

namespace {

/** Volts per count of the current sense ADC (IBAT, IIN, C/x threshold). */
constexpr double ISENSE_LSB_UV = 1.46487;
constexpr double VBAT_LSB_LI_UV = 192.264;
constexpr double VBAT_LSB_PB_UV = 128.176;
constexpr double VIN_LSB_MV = 1.648;
constexpr double NTC_FULL_SCALE = 21845.0;

} // namespace

const char* chemistryName(uint8_t chem)
{
    switch (chem) {
    case 0:
        return "Li-ion programmable";
    case 1:
        return "Li-ion fixed 4.2 V";
    case 2:
        return "Li-ion fixed 4.1 V";
    case 3:
        return "Li-ion fixed 4.0 V";
    case 4:
        return "LiFePO4 programmable";
    case 5:
        return "LiFePO4 fixed fast charge";
    case 6:
        return "LiFePO4 fixed 3.6 V";
    case 7:
        return "lead-acid fixed";
    case 8:
        return "lead-acid programmable";
    default:
        return "unknown";
    }
}

bool chemistryIsLeadAcid(uint8_t chem)
{
    return chem == 7 || chem == 8;
}

uint16_t ichargeCode(int32_t milliamps, uint32_t rsnsbMicroOhm)
{
    if (milliamps < 0) {
        milliamps = 0;
    }
    /* Sense voltage in millivolts, rounded; one code step is 1 mV. */
    int64_t mv = (static_cast<int64_t>(milliamps) * rsnsbMicroOhm + 500000) / 1000000;
    int64_t code = mv - 1;
    if (code < 0) {
        code = 0;
    }
    if (code > 31) {
        code = 31;
    }
    return static_cast<uint16_t>(code);
}

int32_t ichargeMa(uint16_t code, uint32_t rsnsbMicroOhm)
{
    if (rsnsbMicroOhm == 0) {
        return 0;
    }
    return static_cast<int32_t>(((code & 0x1F) + 1) * 1000000LL / rsnsbMicroOhm);
}

uint16_t cOverXCode(int32_t milliamps, uint32_t rsnsbMicroOhm)
{
    if (milliamps < 0) {
        milliamps = 0;
    }
    /* mA * micro-ohm = nanovolts. */
    double code = std::lround(static_cast<double>(milliamps) * rsnsbMicroOhm /
                              (ISENSE_LSB_UV * 1000.0));
    if (code > 32767.0) {
        code = 32767.0;
    }
    return static_cast<uint16_t>(code);
}

int32_t senseMa(int16_t raw, uint32_t rsnsMicroOhm)
{
    if (rsnsMicroOhm == 0) {
        return 0;
    }
    return static_cast<int32_t>(std::lround(raw * ISENSE_LSB_UV * 1000.0 / rsnsMicroOhm));
}

int32_t cellMv(int16_t raw, bool leadAcid)
{
    return static_cast<int32_t>(
        std::lround(raw * (leadAcid ? VBAT_LSB_PB_UV : VBAT_LSB_LI_UV) / 1000.0));
}

int32_t inputMv(int16_t raw)
{
    return static_cast<int32_t>(std::lround(raw * VIN_LSB_MV));
}

int32_t dieDeciC(int16_t raw)
{
    return static_cast<int32_t>(std::lround((raw - 12010) / 45.6 * 10.0));
}

NtcState ntcDeciC(uint16_t ratio, const NtcParams& ntc, int32_t& deciC)
{
    double r = ratio / NTC_FULL_SCALE;
    if (r >= 0.98) {
        return NtcState::Open;
    }
    if (r <= 0.02) {
        return NtcState::Shorted;
    }
    if (ntc.r25Ohm == 0 || ntc.beta == 0) {
        return NtcState::Open;
    }
    double rntc = ntc.biasOhm * r / (1.0 - r);
    double invT = 1.0 / 298.15 + std::log(rntc / ntc.r25Ohm) / ntc.beta;
    deciC = static_cast<int32_t>(std::lround((1.0 / invT - 273.15) * 10.0));
    return NtcState::Ok;
}

const char* tripName(Trip trip)
{
    switch (trip) {
    case Trip::None:
        return "none";
    case Trip::Overvoltage:
        return "overvoltage";
    case Trip::Overcurrent:
        return "overcurrent";
    case Trip::Hot:
        return "hot";
    case Trip::Cold:
        return "cold";
    case Trip::Manual:
        return "manual";
    }
    return "unknown";
}

Trip safetyTrip(const SafetyInput& in)
{
    int32_t tripMa = in.fixedChem ? FIXED_CHEM_TRIP_MA : in.setMa * 13 / 10 + 100;
    if (in.cellMv > SAFE_CELL_MAX_MV) {
        return Trip::Overvoltage;
    }
    if (in.ibatMa > tripMa) {
        return Trip::Overcurrent;
    }
    if (in.tempValid && in.battDeciC > SAFE_TEMP_MAX_DECI_C) {
        return Trip::Hot;
    }
    if (in.tempValid && in.battDeciC < SAFE_TEMP_MIN_DECI_C) {
        return Trip::Cold;
    }
    return Trip::None;
}

bool batteryLow(bool wasLow, const BatteryReading& reading, int32_t lowMv, int32_t okMv)
{
    constexpr uint16_t BAT_MISSING_FAULT = 1u << 1;
    if (!reading.valid) {
        return wasLow;
    }
    if ((reading.chargerState & BAT_MISSING_FAULT) || reading.cellMv < BATT_PLAUSIBLE_MIN_MV) {
        return false; /* Running without a battery, e.g. on the bench. */
    }
    if (wasLow) {
        return reading.cellMv < okMv;
    }
    return reading.cellMv < lowMv;
}

const char* chargerStateName(uint16_t state)
{
    /* Faults first, then what the charger is doing. */
    static const struct {
        uint16_t mask;
        const char* name;
    } NAMES[] = {
        { 1u << 0, "battery-short" },
        { 1u << 1, "battery-missing" },
        { 1u << 2, "max-charge-time" },
        { 1u << 8, "suspended" },
        { 1u << 5, "ntc-pause" },
        { 1u << 7, "precharge" },
        { 1u << 6, "charging" },
        { 1u << 9, "absorb" },
        { 1u << 10, "equalize" },
        { 1u << 3, "done-c/x" },
        { 1u << 4, "done-timer" },
    };
    for (const auto& entry : NAMES) {
        if (state & entry.mask) {
            return entry.name;
        }
    }
    return "idle";
}

} // namespace ltc4015
