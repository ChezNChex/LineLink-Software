#pragma once

#include <cstdint>
#include <string_view>

/**
 * Runtime configuration of the sign. Defaults reproduce the behaviour that
 * was hard coded before; every field can be changed remotely through the
 * gateway (see server/README.md). No ESP-IDF dependencies.
 *
 * The struct is stored as a blob in NVS, so only append fields and bump
 * SIGN_CONFIG_LAYOUT when the layout changes.
 */
constexpr uint32_t SIGN_CONFIG_LAYOUT = 4;

struct SignConfig {
    uint32_t layout = SIGN_CONFIG_LAYOUT;
    /** Version of the remote configuration that was last applied, 0 = built-in defaults. */
    uint32_t version = 0;
    /** Wichita Transit stop id to display. */
    int32_t stopId = 411;
    /** Poll interval in seconds when the next bus is closer than etaNearMin. */
    int32_t pollNearS = 120;
    /** Poll interval in seconds when the next bus is between etaNearMin and etaFarMin. */
    int32_t pollMidS = 180;
    /** Poll interval in seconds when the next bus is etaFarMin or more away, or none is listed. */
    int32_t pollFarS = 600;
    int32_t etaNearMin = 10;
    int32_t etaFarMin = 15;
    /** Start of transit service, minutes after local midnight (04:00). */
    int32_t svcStartMin = 240;
    /** End of transit service, minutes after local midnight (23:00). Equal to start = always on. */
    int32_t svcEndMin = 1380;
    /** 1 when there is no service on Sunday. */
    int32_t sundayOff = 1;
    /** Longest sleep outside service hours, the sign checks in with the gateway this often. */
    int32_t offhoursCheckinS = 21600;
    /** Sleeps of at least this many seconds switch the radio off completely instead of using PSM. */
    int32_t radioOffS = 1800;
    /** Send telemetry every N wake cycles. */
    int32_t reportEvery = 1;
    /** ESP log level: 1 error, 2 warning, 3 info, 4 debug. */
    int32_t logLevel = 3;
    /** Battery charge current in mA (LTC4015); the chip uses the nearest step. */
    int32_t chargeMa = 1000;
    /** Below this cell voltage (mV) the sign shows LOW BATTERY and shuts down. */
    int32_t battLowMv = 3400;
    /** The sign resumes when the cell is back at this voltage (mV). */
    int32_t battOkMv = 3600;
    /** Take a GPS fix every this many hours; 0 = GPS off. */
    int32_t gpsEveryH = 0;
};

/** Clamp every field to a range that cannot brick or drain the sign. */
void sanitizeConfig(SignConfig& cfg);

/**
 * Apply the keys present in a gateway response to the configuration. Unknown
 * keys are ignored, missing keys keep their value, the result is sanitized.
 *
 * Keys: stop_id, poll_near_s, poll_mid_s, poll_far_s, eta_near_min,
 * eta_far_min, svc_start_min, svc_end_min, sunday_off, offhours_checkin_s,
 * radio_off_s, report_every, log_level, charge_ma,
 * batt_low_mv, batt_ok_mv, gps_every_h.
 *
 * @return true when at least one field changed.
 */
bool applyConfigJson(SignConfig& cfg, std::string_view json);

bool configEquals(const SignConfig& a, const SignConfig& b);
