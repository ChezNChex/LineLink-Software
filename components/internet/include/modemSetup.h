#pragma once

#include <cstddef>
#include <cstdint>

#include "busEntry.h"
#include "signConfig.h"

#define TRANSIT_HTTP_PORT 80
#define TRANSIT_HTTP_HOST "bus.wichitatransit.org"
#define TRANSIT_HTTP_POST_ENDPOINT "/InfoPoint/Stops/Detail"

/** Modem HTTP profile used for the transit site. */
#define TRANSIT_HTTP_PROFILE 1
/** Modem HTTP profile used for the LineLink gateway (telemetry and remote management). */
#define GATEWAY_HTTP_PROFILE 2

/** Largest HTTP response body that can be received, including the terminator. */
/* Busy stops list 40+ departures at about 1 KB each; the modem reports body
 * lengths as 16 bit, so anything close to 64 KB cannot be received anyway. */
#define MAX_BUFFER_SIZE 50000

struct HttpResponse {
    int status = 0;           ///< HTTP status code.
    const char* body = "";    ///< NUL terminated body, valid until the next request.
    size_t len = 0;           ///< Body length in bytes.
};

struct FetchResult {
    bool ok = false;
    int httpStatus = 0;
    int rows = 0;       ///< Departure rows on the page.
    int kept = 0;       ///< Upcoming departures stored.
    uint32_t ms = 0;    ///< Time the request took.
};

struct ModemHealth {
    bool signalValid = false;
    int rsrpDbm = 0;
    int rsrqTenthDb = 0;   ///< RSRQ in tenths of a dB.
    int supplyMv = -1;     ///< Modem supply voltage as reported by the modem, -1 when unknown.
    int psmGranted = -1;   ///< 1 = network granted PSM, 0 = refused, -1 = not reported yet.
};

/**
 * Start the modem driver and configure the HTTP profiles. Does not register
 * to the network, see modemEnsureNetwork().
 *
 * @param coldBoot false after a wake from deep sleep, when the modem kept
 * running and still holds its configuration.
 * @return false when the modem does not respond.
 */
bool modemSetup(bool coldBoot);

/**
 * True when the modem's command stream can no longer be trusted (a response
 * could not be read out). HTTP requests are refused until the modem has been
 * reset, which a software restart of the ESP32 does.
 */
bool modemNeedsReset();

/**
 * Make sure the modem is registered to the LTE network, attaching if needed.
 *
 * @param[out] elapsedMs Time spent, may be NULL.
 */
bool modemEnsureNetwork(uint32_t* elapsedMs);

/**
 * Set the ESP32 system clock (UTC) from the modem's network time.
 *
 * @param attempts Number of tries, one second apart. The network time can
 * arrive a little after registration.
 * @return true when the system clock was set.
 */
bool modemSyncClock(int attempts);

/** True once the system clock holds a plausible date. */
bool systemTimeValid();

/**
 * Send a JSON body with HTTP POST and wait for the response.
 *
 * Only one request can be in flight. Must not be called from a modem event
 * handler.
 *
 * @return true when a response was received (any HTTP status).
 */
bool modemHttpPost(int profile, const char* path, const char* body, size_t bodyLen,
                   uint32_t timeoutMs, HttpResponse& response);

/** True when the gateway HTTP profile was configured and telemetry can be sent. */
bool modemGatewayReady();

/**
 * Download and parse the departures of the configured stop.
 *
 * On failure the array is left empty, never holding stale departures.
 *
 * @param nowMinuteOfDay Local time in minutes since midnight.
 */
bool fetchDepartures(const SignConfig& cfg, int nowMinuteOfDay, busArray& array,
                     FetchResult& result);

/** Read signal quality and supply voltage. Cheap, two AT commands. */
void modemGetHealth(ModemHealth& health);

/**
 * Switch the radio off (AT+CFUN=0). The modem then draws only its sleep
 * current no matter what the network supports; the next cycle has to attach
 * again.
 */
bool modemRadioOff();

/**
 * Close the HTTP connections so the modem can go to sleep right away. Call
 * once, after the last request of a cycle.
 */
void modemCloseConnections();

/**
 * Hard reset the modem through its reset pin without talking to it. For use
 * when the modem stopped answering and the sign is about to sleep: a modem
 * left searching for a network draws far more than a freshly reset one.
 * Safe to call from any task. The modem library must be reinitialised
 * afterwards (software restart).
 */
void modemForceResetPin();

/**
 * Sleep for the given time.
 *
 * Deep sleep (the default) does not return: the ESP32 restarts in app_main
 * when the time has passed. Light sleep returns after the time has passed.
 */
void modemSleep(uint32_t seconds, bool deepSleep);

struct GnssFix {
    bool valid = false;
    int32_t latE6 = 0;       ///< Latitude in millionths of a degree.
    int32_t lonE6 = 0;
    uint32_t accuracyM = 0;  ///< Estimated horizontal accuracy in metres.
    uint32_t ttfS = 0;       ///< Seconds the receiver needed.
    uint8_t sats = 0;
    int64_t timestamp = 0;   ///< Unix time of the fix.
    bool radioOff = false;   ///< The modem was detached from the network for the attempt.
    const char* error = "";  ///< Why there is no fix.
};

/**
 * Take one GPS fix. The modem cannot use LTE and GNSS at the same time, so
 * this downloads fresh assistance data if needed, detaches from the network
 * and leaves the radio off: call it last in a wake-up.
 *
 * @param timeoutS Longest time to wait for the satellites.
 * @return true when `fix` holds a position.
 */
bool modemGnssFix(uint32_t timeoutS, GnssFix& fix);
