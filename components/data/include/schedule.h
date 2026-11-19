#pragma once

#include <cstdint>

#include "signConfig.h"

/**
 * Decides how long the sign sleeps between polls. No ESP-IDF dependencies.
 */

struct LocalTime {
    bool valid = false;  ///< False until the clock has been set from the network.
    int wday = 0;        ///< Day of week, 0 = Sunday.
    int minuteOfDay = 0; ///< Minutes since local midnight.
    int second = 0;
};

struct SleepPlan {
    uint32_t seconds = 60;
    /** Switch the radio off for this sleep instead of staying registered. */
    bool radioOff = false;
    const char* reason = "";
};

/** Longest sleep after a failed cycle. */
constexpr uint32_t MAX_BACKOFF_S = 900;

/** True when buses are running at the given time. */
bool inService(const SignConfig& cfg, const LocalTime& now);

/** Seconds until service next starts. 0 when already in service. */
uint32_t secondsUntilService(const SignConfig& cfg, const LocalTime& now);

/** Exponential backoff: 60, 120, 240, 480, 900, 900, ... seconds. */
uint32_t backoffSeconds(uint32_t consecutiveFailures);

/**
 * Sleep after a cycle that could not reach the network or the modem.
 *
 * Outside service hours there is nothing to fetch, so the sign waits for
 * service to start instead of retrying. During service the backoff keeps
 * growing past MAX_BACKOFF_S (30 min, then 1 h) once a problem has lasted for
 * more than five cycles, because searching for a network is the most
 * expensive thing the sign does.
 */
uint32_t failureSleepSeconds(const SignConfig& cfg, const LocalTime& now,
                             uint32_t consecutiveFailures);

/**
 * Plan the next sleep.
 *
 * @param fetchOk Whether departures were fetched this cycle (ignored outside service hours).
 * @param nextEta Minutes until the next bus, negative when none is listed.
 * @param consecutiveFailures Failed cycles in a row including this one.
 */
SleepPlan planSleep(const SignConfig& cfg, const LocalTime& now, bool fetchOk, int nextEta,
                    uint32_t consecutiveFailures);

/** A fix that is due waits this long for a long (radio off) sleep before it is taken anyway. */
constexpr int64_t GPS_GRACE_S = 6 * 3600;

/**
 * Whether to take a GPS fix at the end of this wake-up.
 *
 * A fix needs the modem detached from the network, so it is cheapest right
 * before a sleep for which the radio is switched off anyway.
 *
 * @param everyH Interval in hours, 0 = GPS off.
 * @param longSleepAhead The coming sleep switches the radio off.
 */
bool gpsFixDue(int64_t nowEpoch, int64_t lastAttemptEpoch, int32_t everyH, bool longSleepAhead);
