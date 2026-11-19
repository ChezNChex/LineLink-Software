#include "schedule.h"

namespace {

constexpr int kMinutesPerDay = 1440;
constexpr int kSunday = 0;
constexpr uint32_t EARLY_WAKE_MARGIN_S = 30;

bool alwaysOn(const SignConfig& cfg)
{
    return cfg.svcStartMin == cfg.svcEndMin;
}

/** Service window continues past midnight, e.g. 05:00 to 01:00. */
bool wrapsMidnight(const SignConfig& cfg)
{
    return cfg.svcStartMin > cfg.svcEndMin;
}

SleepPlan makePlan(const SignConfig& cfg, uint32_t seconds, const char* reason)
{
    SleepPlan plan;
    plan.seconds = seconds < 30 ? 30 : seconds;
    plan.radioOff = plan.seconds >= static_cast<uint32_t>(cfg.radioOffS);
    plan.reason = reason;
    return plan;
}

} // namespace

bool inService(const SignConfig& cfg, const LocalTime& now)
{
    int m = now.minuteOfDay;
    /* The day whose service this minute belongs to. With a window that wraps
     * past midnight the early morning still counts as the previous day. */
    int serviceDay = now.wday;
    bool inWindow;

    if (alwaysOn(cfg)) {
        inWindow = true;
    } else if (!wrapsMidnight(cfg)) {
        inWindow = m >= cfg.svcStartMin && m < cfg.svcEndMin;
    } else if (m >= cfg.svcStartMin) {
        inWindow = true;
    } else if (m < cfg.svcEndMin) {
        inWindow = true;
        serviceDay = (now.wday + 6) % 7;
    } else {
        inWindow = false;
    }

    if (!inWindow) {
        return false;
    }
    return !(cfg.sundayOff && serviceDay == kSunday);
}

uint32_t secondsUntilService(const SignConfig& cfg, const LocalTime& now)
{
    if (inService(cfg, now)) {
        return 0;
    }

    for (int day = 0; day <= 7; ++day) {
        int wday = (now.wday + day) % 7;
        if (cfg.sundayOff && wday == kSunday) {
            continue;
        }
        /* With a start equal to the end the sign runs around the clock, so
         * service resumes at midnight after a day off. */
        int start = alwaysOn(cfg) ? 0 : cfg.svcStartMin;
        int minutes = day * kMinutesPerDay + start - now.minuteOfDay;
        if (minutes <= 0) {
            continue; /* Today's start has already passed. */
        }
        int seconds = minutes * 60 - now.second;
        return seconds > 0 ? static_cast<uint32_t>(seconds) : 1;
    }

    return kMinutesPerDay * 60; /* Unreachable with a sane configuration. */
}

uint32_t backoffSeconds(uint32_t consecutiveFailures)
{
    uint32_t shift = consecutiveFailures > 0 ? consecutiveFailures - 1 : 0;
    if (shift > 4) {
        shift = 4;
    }
    uint32_t seconds = 60u << shift;
    return seconds > MAX_BACKOFF_S ? MAX_BACKOFF_S : seconds;
}

uint32_t failureSleepSeconds(const SignConfig& cfg, const LocalTime& now,
                             uint32_t consecutiveFailures)
{
    if (now.valid && !inService(cfg, now)) {
        uint32_t seconds = secondsUntilService(cfg, now) + EARLY_WAKE_MARGIN_S;
        uint32_t checkin = static_cast<uint32_t>(cfg.offhoursCheckinS);
        return seconds > checkin ? checkin : seconds;
    }
    if (consecutiveFailures > 7) {
        return 3600;
    }
    if (consecutiveFailures > 5) {
        return 1800;
    }
    return backoffSeconds(consecutiveFailures);
}

SleepPlan planSleep(const SignConfig& cfg, const LocalTime& now, bool fetchOk, int nextEta,
                    uint32_t consecutiveFailures)
{
    if (!now.valid) {
        /* Without a clock neither the service hours nor ETAs can be computed. */
        return makePlan(cfg, backoffSeconds(consecutiveFailures), "no-clock");
    }

    if (!inService(cfg, now)) {
        /* Aim a little past the start: the RTC drifts, and waking early costs
         * a full network attach for nothing. */
        uint32_t seconds = secondsUntilService(cfg, now) + EARLY_WAKE_MARGIN_S;
        uint32_t checkin = static_cast<uint32_t>(cfg.offhoursCheckinS);
        if (seconds > checkin) {
            seconds = checkin;
        }
        return makePlan(cfg, seconds, "off-hours");
    }

    if (!fetchOk) {
        return makePlan(cfg, backoffSeconds(consecutiveFailures), "retry");
    }

    if (nextEta < 0) {
        return makePlan(cfg, static_cast<uint32_t>(cfg.pollFarS), "no-departures");
    }
    if (nextEta >= cfg.etaFarMin) {
        return makePlan(cfg, static_cast<uint32_t>(cfg.pollFarS), "far");
    }
    if (nextEta >= cfg.etaNearMin) {
        return makePlan(cfg, static_cast<uint32_t>(cfg.pollMidS), "mid");
    }
    return makePlan(cfg, static_cast<uint32_t>(cfg.pollNearS), "near");
}

bool gpsFixDue(int64_t nowEpoch, int64_t lastAttemptEpoch, int32_t everyH, bool longSleepAhead)
{
    if (everyH <= 0) {
        return false;
    }
    int64_t overdue = nowEpoch - lastAttemptEpoch - static_cast<int64_t>(everyH) * 3600;
    if (overdue < 0) {
        return false;
    }
    return longSleepAhead || overdue >= GPS_GRACE_S;
}
