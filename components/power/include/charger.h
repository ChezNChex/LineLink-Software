#pragma once

#include <cstdint>

#include "chargerMath.h"

/**
 * LTC4015 battery charger on the walter-link board.
 *
 * The chip keeps its settings in RAM and falls back to its defaults (8 A with
 * the board's 4 mOhm sense resistor) whenever it loses power, so
 * chargerService() is called on every wake-up: it re-applies the settings,
 * reads the measurements and suspends the charger when something is wrong.
 *
 * Between wake-ups nothing watches the charger except the chip itself (charge
 * voltage limit, JEITA temperature regions, C/x termination, timers).
 */

struct ChargerRequest {
    /** Wanted charge current; limited to LINELINK_CHARGER_MAX_MA. */
    int32_t chargeMa = ltc4015::CHARGE_DEFAULT_MA;
    /** A safety alarm from an earlier wake-up is still latched: keep the charger suspended. */
    bool alarmLatched = false;
};

struct ChargerStatus {
    bool present = false;         ///< The chip answered on the bus.
    bool measValid = false;       ///< The measurements below are fresh.
    bool hold = false;            ///< Settings could not be applied; charger held suspended.
    bool suspendWanted = false;   ///< The firmware wants the charger suspended.
    bool suspendFailed = false;   ///< ...but the chip did not confirm it.
    bool fixedChem = false;       ///< Fixed-chemistry jumpers: the current setting is ignored.
    bool settingsReapplied = false; ///< The settings had been lost and were written again.
    ltc4015::Trip trip = ltc4015::Trip::None; ///< Safety limit exceeded on this wake-up.
    uint8_t chem = 0xFF;
    uint8_t cells = 0;
    int32_t setMa = 0;            ///< Charge current the chip is set to.
    int32_t vbatMv = 0;           ///< Whole pack.
    int32_t cellMv = 0;
    int32_t ibatMa = 0;           ///< Positive = charging.
    int32_t vinMv = 0;
    int32_t iinMa = 0;
    int32_t vsysMv = 0;
    int32_t dieDeciC = 0;
    bool battTempValid = false;
    int32_t battDeciC = 0;
    uint16_t chargerState = 0;
    uint16_t chargeStatus = 0;
    uint16_t systemStatus = 0;
    uint32_t busErrors = 0;       ///< Failed I2C transfers during this call.
};

/**
 * Apply the settings, measure, run the safety checks and set the suspend bit.
 * Takes about 150 ms, up to 0.6 s when the sign runs from the battery alone.
 *
 * @return true when the chip answered. Without a charger build this returns
 * false and leaves `status` at its defaults.
 */
bool chargerService(const ChargerRequest& request, ChargerStatus& status);
