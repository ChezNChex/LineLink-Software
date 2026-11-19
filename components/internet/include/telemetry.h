#pragma once

#include <cstddef>
#include <cstdint>

#include "signConfig.h"

/**
 * Telemetry and remote management through the LineLink gateway
 * (see server/README.md for the protocol).
 *
 * Every report is a small JSON POST. The gateway's answer can carry a new
 * configuration and one command, so monitoring and management share a single
 * round trip per wake cycle.
 */

struct TelemetryReport {
    uint32_t bootCount = 0;      ///< Cold boots since power-on.
    uint32_t wakeCount = 0;      ///< Wake cycles since power-on.
    const char* resetReason = "";
    uint32_t awakeMs = 0;        ///< Time awake so far in this cycle.
    uint32_t lastAwakeMs = 0;    ///< Total time awake in the previous cycle.
    uint32_t sleepS = 0;         ///< Sleep planned after this cycle.
    const char* sleepReason = "";
    bool radioOff = false;       ///< The radio is switched off for this sleep.
    bool inService = false;
    bool fetchOk = false;
    int httpStatus = 0;
    uint32_t fetchMs = 0;
    uint32_t registerMs = 0;     ///< Time needed to get on the network this cycle.
    int departures = 0;
    const char* nextRoute = "";
    int nextEta = -1;
    uint32_t failStreak = 0;     ///< Failed cycles in a row.
    uint32_t watchdogTrips = 0;
    uint32_t missedReports = 0;  ///< Reports that could not be delivered since the last success.
    bool signalValid = false;
    int rsrpDbm = 0;
    int rsrqTenthDb = 0;
    int supplyMv = -1;
    int psmGranted = -1;
    int sdOk = -1;               ///< 1 = last log flush reached the card, 0 = it did not, -1 = not tried.
    uint32_t reportEvery = 1;    ///< A report is sent every this many wake-ups.
    uint32_t logDropped = 0;
    uint32_t heapMinFree = 0;
    int chgPresent = -1;         ///< Charger: 1 = answered, 0 = did not, -1 = built without it.
    bool chgMeasValid = false;   ///< The five measurements below are fresh.
    int vbatMv = 0;
    int ibatMa = 0;              ///< Positive = charging.
    int vinMv = 0;
    int iinMa = 0;
    int vsysMv = 0;
    bool battTempValid = false;
    int battDeciC = 0;           ///< Battery thermistor, tenths of a degree C.
    int dieC = 0;
    int chgState = 0;            ///< LTC4015 CHARGER_STATE register.
    int chgSetMa = 0;            ///< Charge current the chip is set to.
    int chgAlarm = 0;            ///< Latched safety alarm (ltc4015::Trip), 0 = none.
    int chgHold = 0;             ///< 1 = held suspended, settings not applied.
    uint32_t chgResets = 0;      ///< Times the settings had to be written again.
    bool gpsValid = false;       ///< A GPS fix that has not been reported yet.
    int gpsLatE6 = 0;            ///< Millionths of a degree.
    int gpsLonE6 = 0;
    uint32_t gpsAccuracyM = 0;
    uint32_t gpsFixTime = 0;     ///< Unix time of the fix.
    uint32_t gpsTtfS = 0;
    int gpsSats = 0;
    uint32_t lastCommandId = 0;  ///< Acknowledges the last executed command.
    const char* events = "";     ///< Notable events since the last delivered report.
};

struct TelemetryReply {
    bool configChanged = false;
    char command[16] = { 0 };    ///< Empty when there is no new command.
    uint32_t commandId = 0;
};

/**
 * Send a report and apply the configuration contained in the answer.
 *
 * @param[in,out] cfg Updated in place when the gateway sent a newer
 * configuration. The caller is responsible for persisting it.
 * @return true when the gateway accepted the report.
 */
bool telemetrySend(const TelemetryReport& report, SignConfig& cfg, TelemetryReply& reply);

/**
 * Upload a piece of the SD card log, used by the "logs" command.
 *
 * @param text Raw log text.
 * @param len Length of the text.
 * @param commandId The command this upload answers.
 * @param maxMs No further piece is started once this much time has passed.
 * @return Number of bytes of `text` that were delivered, 0 on failure.
 */
size_t telemetryUploadLog(const char* text, size_t len, uint32_t commandId, uint32_t maxMs);
