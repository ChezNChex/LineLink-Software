#include "signConfig.h"

#include "chargerMath.h"
#include "miniJson.h"

namespace {

int32_t clampTo(int32_t value, int32_t lo, int32_t hi)
{
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

void applyKey(std::string_view json, const char* key, int32_t& field)
{
    long value = 0;
    if (jsonGetInt(json, key, value)) {
        field = static_cast<int32_t>(value);
    }
}

} // namespace

void sanitizeConfig(SignConfig& cfg)
{
    cfg.layout = SIGN_CONFIG_LAYOUT;
    cfg.stopId = clampTo(cfg.stopId, 1, 999999);
    /* Never poll faster than every 30 s, that only burns battery and data. */
    cfg.pollNearS = clampTo(cfg.pollNearS, 30, 3600);
    cfg.pollMidS = clampTo(cfg.pollMidS, 30, 3600);
    cfg.pollFarS = clampTo(cfg.pollFarS, 30, 7200);
    cfg.etaNearMin = clampTo(cfg.etaNearMin, 1, 120);
    cfg.etaFarMin = clampTo(cfg.etaFarMin, cfg.etaNearMin, 240);
    cfg.svcStartMin = clampTo(cfg.svcStartMin, 0, 1439);
    cfg.svcEndMin = clampTo(cfg.svcEndMin, 0, 1439);
    cfg.sundayOff = cfg.sundayOff ? 1 : 0;
    /* Check in at least once a day so the sign stays manageable. */
    cfg.offhoursCheckinS = clampTo(cfg.offhoursCheckinS, 300, 86400);
    cfg.radioOffS = clampTo(cfg.radioOffS, 300, 86400);
    cfg.reportEvery = clampTo(cfg.reportEvery, 1, 100);
    cfg.logLevel = clampTo(cfg.logLevel, 1, 4);
    cfg.chargeMa = clampTo(cfg.chargeMa, ltc4015::CHARGE_MIN_MA, ltc4015::CHARGE_MAX_MA);
    cfg.battLowMv = clampTo(cfg.battLowMv, ltc4015::BATT_LOW_MIN_MV, ltc4015::BATT_LOW_MAX_MV);
    /* Always some hysteresis, or the sign would switch on and off at the threshold. */
    cfg.battOkMv = clampTo(cfg.battOkMv, cfg.battLowMv + ltc4015::BATT_HYSTERESIS_MIN_MV,
                           ltc4015::BATT_OK_MAX_MV);
    cfg.gpsEveryH = clampTo(cfg.gpsEveryH, 0, 168);
}

bool applyConfigJson(SignConfig& cfg, std::string_view json)
{
    SignConfig next = cfg;

    applyKey(json, "stop_id", next.stopId);
    applyKey(json, "poll_near_s", next.pollNearS);
    applyKey(json, "poll_mid_s", next.pollMidS);
    applyKey(json, "poll_far_s", next.pollFarS);
    applyKey(json, "eta_near_min", next.etaNearMin);
    applyKey(json, "eta_far_min", next.etaFarMin);
    applyKey(json, "svc_start_min", next.svcStartMin);
    applyKey(json, "svc_end_min", next.svcEndMin);
    applyKey(json, "sunday_off", next.sundayOff);
    applyKey(json, "offhours_checkin_s", next.offhoursCheckinS);
    applyKey(json, "radio_off_s", next.radioOffS);
    applyKey(json, "report_every", next.reportEvery);
    applyKey(json, "log_level", next.logLevel);
    applyKey(json, "charge_ma", next.chargeMa);
    applyKey(json, "batt_low_mv", next.battLowMv);
    applyKey(json, "batt_ok_mv", next.battOkMv);
    applyKey(json, "gps_every_h", next.gpsEveryH);

    /* Start == end means "always in service". Do not let clamping an
     * out-of-range value create that by accident. */
    bool windowDiffered = next.svcStartMin != next.svcEndMin;
    sanitizeConfig(next);
    if (windowDiffered && next.svcStartMin == next.svcEndMin) {
        next.svcStartMin = cfg.svcStartMin;
        next.svcEndMin = cfg.svcEndMin;
    }

    bool changed = !configEquals(cfg, next);
    cfg = next;
    return changed;
}

bool configEquals(const SignConfig& a, const SignConfig& b)
{
    return a.layout == b.layout && a.version == b.version && a.stopId == b.stopId &&
           a.pollNearS == b.pollNearS && a.pollMidS == b.pollMidS && a.pollFarS == b.pollFarS &&
           a.etaNearMin == b.etaNearMin && a.etaFarMin == b.etaFarMin &&
           a.svcStartMin == b.svcStartMin && a.svcEndMin == b.svcEndMin &&
           a.sundayOff == b.sundayOff && a.offhoursCheckinS == b.offhoursCheckinS &&
           a.radioOffS == b.radioOffS && a.reportEvery == b.reportEvery &&
           a.logLevel == b.logLevel && a.chargeMa == b.chargeMa && a.battLowMv == b.battLowMv &&
           a.battOkMv == b.battOkMv && a.gpsEveryH == b.gpsEveryH;
}
