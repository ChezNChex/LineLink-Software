#pragma once

#include <cstdint>

/**
 * Register scaling and safety rules for the LTC4015 battery charger on the
 * walter-link board. Pure arithmetic with no ESP-IDF dependencies, so it is
 * covered by the host tests; the I2C side lives in components/power.
 *
 * Ported from the Arduino bring-up sketch (walter_link_charger_test, rev5).
 */
namespace ltc4015 {

/** Limits of the remotely settable charge current. */
constexpr int32_t CHARGE_MIN_MA = 250;
constexpr int32_t CHARGE_MAX_MA = 2500; /* 0.5C for a 5000 mAh cell */
constexpr int32_t CHARGE_DEFAULT_MA = 1000;

/** Charging stops when the current has tapered to this share of the setting. */
constexpr int32_t TERM_PERCENT = 10;

/** The firmware suspends the charger outside these limits. */
constexpr int32_t SAFE_CELL_MAX_MV = 4250;
constexpr int32_t SAFE_TEMP_MAX_DECI_C = 450;
constexpr int32_t SAFE_TEMP_MIN_DECI_C = 0;
/** Trip current with fixed-chemistry jumpers, where the setting is ignored. */
constexpr int32_t FIXED_CHEM_TRIP_MA = 2000;

/** Chemistry codes from CHEM_CELLS bits 11:8. */
constexpr uint8_t CHEM_LI_ION_PROGRAMMABLE = 0;
constexpr uint8_t CHEM_LI_ION_FIXED_4V2 = 1;

const char* chemistryName(uint8_t chem);
bool chemistryIsLeadAcid(uint8_t chem);

/** ICHARGE_TARGET / ICHARGE_JEITA code (0..31): I = (code + 1) * 1 mV / RSNSB. */
uint16_t ichargeCode(int32_t milliamps, uint32_t rsnsbMicroOhm);
int32_t ichargeMa(uint16_t code, uint32_t rsnsbMicroOhm);

/** C_OVER_X_THRESHOLD uses the scale of the IBAT measurement. */
uint16_t cOverXCode(int32_t milliamps, uint32_t rsnsbMicroOhm);

/** IBAT / IIN reading to milliamps across the given sense resistor. */
int32_t senseMa(int16_t raw, uint32_t rsnsMicroOhm);

/** VBAT reading to millivolts per cell. */
int32_t cellMv(int16_t raw, bool leadAcid);

/** VIN / VSYS reading to millivolts. */
int32_t inputMv(int16_t raw);

/** DIE_TEMP reading to tenths of a degree Celsius. */
int32_t dieDeciC(int16_t raw);

struct NtcParams {
    uint32_t biasOhm = 10000; ///< Resistor from NTCBIAS to the thermistor.
    uint32_t r25Ohm = 10000;  ///< Thermistor resistance at 25 C.
    uint32_t beta = 3435;     ///< Thermistor B value.
};

enum class NtcState : uint8_t { Ok, Open, Shorted };

/** Thermistor temperature from NTC_RATIO; `deciC` is only set for NtcState::Ok. */
NtcState ntcDeciC(uint16_t ratio, const NtcParams& ntc, int32_t& deciC);

/** Why the firmware stopped the charger. The numbers go to the gateway. */
enum class Trip : uint8_t {
    None = 0,
    Overvoltage = 1,
    Overcurrent = 2,
    Hot = 3,
    Cold = 4,
    Manual = 5, ///< Stopped by the "chg_stop" command.
};

const char* tripName(Trip trip);

struct SafetyInput {
    int32_t cellMv = 0;
    int32_t ibatMa = 0;
    int32_t setMa = 0;        ///< Charge current the chip was told to use.
    bool fixedChem = false;   ///< The chip ignores the setting.
    bool tempValid = false;   ///< False with an open or shorted thermistor.
    int32_t battDeciC = 0;
};

/** The first limit that is exceeded, in the order voltage, current, temperature. */
Trip safetyTrip(const SafetyInput& in);

/** Limits and defaults of the remote low-battery settings, millivolts per cell. */
constexpr int32_t BATT_LOW_DEFAULT_MV = 3400;
constexpr int32_t BATT_LOW_MIN_MV = 3000;
constexpr int32_t BATT_LOW_MAX_MV = 3800;
constexpr int32_t BATT_OK_DEFAULT_MV = 3600;
constexpr int32_t BATT_OK_MAX_MV = 4100;
/** The resume threshold is at least this far above the shutdown threshold. */
constexpr int32_t BATT_HYSTERESIS_MIN_MV = 100;
/** Readings below this are not a battery (none fitted, protection open). */
constexpr int32_t BATT_PLAUSIBLE_MIN_MV = 2000;

struct BatteryReading {
    bool valid = false;          ///< A fresh measurement was taken.
    int32_t cellMv = 0;
    uint16_t chargerState = 0;   ///< CHARGER_STATE, for the battery-missing flag.
};

/**
 * Whether the sign should be shut down for a low battery. Shuts down below
 * `lowMv` and stays down until the cell is back at `okMv`. Without a usable
 * reading the previous state is kept.
 */
bool batteryLow(bool wasLow, const BatteryReading& reading, int32_t lowMv, int32_t okMv);

/** Short name of the most significant condition in CHARGER_STATE. */
const char* chargerStateName(uint16_t state);

} // namespace ltc4015
