#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include <esp_attr.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

#include "busEntry.h"
#include "charger.h"
#include "configStore.h"
#include "modemSetup.h"
#include "schedule.h"
#include "sdLog.h"
#include "signConfig.h"
#include "telemetry.h"

static constexpr const char* TAG = "main";

static constexpr uint32_t STATE_MAGIC = 0x4C4C4B34; /* "LLK4" */

/** After this many failed cycles in a row the modem gets a full reset. */
static constexpr uint32_t FAILS_PER_MODEM_RESET = 6;

static constexpr size_t SIGN_TASK_STACK = 8192;

/** After this many failed log flushes the SD card is only tried now and then. */
static constexpr uint32_t SD_GIVE_UP_AFTER = 3;
static constexpr uint32_t SD_RETRY_EVERY_CYCLES = 20;

/** Old log files are deleted on cold boot and every this many wakes. */
static constexpr uint32_t PRUNE_EVERY_WAKES = 200;

/** Longest pause between telemetry attempts while the gateway is unreachable, in wakes. */
static constexpr uint32_t REPORT_BACKOFF_MAX_WAKES = 16;

/* The cycle watchdog must outlast the slowest legitimate cycle: registration,
 * one transit request and one report, plus margin. */
static_assert(CONFIG_LINELINK_CYCLE_TIMEOUT_S >=
                  CONFIG_LINELINK_NETWORK_TIMEOUT_S + 2 * CONFIG_LINELINK_HTTP_TIMEOUT_S + 60,
              "LINELINK_CYCLE_TIMEOUT_S is too short for the network and HTTP timeouts");

/**
 * State that survives deep sleep and software resets. It lives in RTC memory
 * that is not initialised at boot, so `magic` tells whether it holds data.
 */
struct PersistState {
    uint32_t magic;
    uint32_t bootCount;        ///< Boots that were not a wake from sleep, including recovery restarts.
    uint32_t wakeCount;        ///< Wake cycles since power-on.
    uint32_t failStreak;       ///< Failed cycles in a row.
    uint32_t watchdogTrips;    ///< Cycles aborted by the cycle watchdog.
    uint32_t missedReports;    ///< Telemetry reports not delivered since the last success.
    uint32_t nextReportWake;   ///< After a failed report: do not try again before this wake.
    uint32_t abnormalResets;   ///< Panics, brownouts and watchdog resets in a row.
    uint32_t sdFailStreak;     ///< Cycles in a row in which the SD card did not work.
    uint32_t sdSkipped;        ///< Cycles since the SD card was last tried.
    uint32_t logDropped;       ///< Log bytes that never reached the SD card, since power-on.
    uint8_t sdOk;              ///< Last log flush: 0 = none tried yet, 1 = reached the card, 2 = failed.
    uint32_t lastAwakeMs;      ///< Duration of the previous cycle.
    uint32_t lastCommandId;    ///< Last remote command that was executed.
    uint8_t coldRestartPending; ///< Restart (and so reset the modem) right after the next wake.
    uint8_t chgAlarm;          ///< Charger safety alarm (an ltc4015::Trip), latched until "chg_resume".
    uint8_t chgHold;           ///< Charger held suspended because its settings could not be applied.
    uint8_t chgMissing;        ///< The charger did not answer on the last wake-up.
    uint8_t chgSuspendFail;    ///< The charger did not confirm the suspend bit on the last wake-up.
    uint32_t chgResets;        ///< Times the charge settings had to be written again, since power-on.
    char events[400];          ///< Notable events not yet delivered to the gateway.
};

static RTC_NOINIT_ATTR PersistState s_state;

static busArray s_buses;
static SignConfig s_cfg;
static esp_timer_handle_t s_watchdog = nullptr;
static int64_t s_cycleStartUs = 0;
static bool s_modemUp = false;
[[maybe_unused]] static ChargerStatus s_chg;

/** Buffer for the "logs" command, too large for the stack. */
static char s_logTail[4096];
static char s_logFromCard[4096];

static const char* s_resetReasonName = "";

/** Whether this cycle was already counted as failed. */
static bool s_failCounted = false;

/** SD bookkeeping that must only be counted once per cycle. */
static bool s_sdCounted = false;
static uint32_t s_dropSeen = 0;

static uint32_t cycleElapsedMs()
{
    return static_cast<uint32_t>((esp_timer_get_time() - s_cycleStartUs) / 1000);
}

/** Remember something worth telling the gateway about. */
static void addEvent(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void addEvent(const char* fmt, ...)
{
    char text[64];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);

    size_t used = strnlen(s_state.events, sizeof(s_state.events));
    size_t need = strlen(text) + 2;
    if (used + need < sizeof(s_state.events)) {
        snprintf(s_state.events + used, sizeof(s_state.events) - used, "%s; ", text);
    }
}

static const char* resetReasonName(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:
        return "poweron";
    case ESP_RST_EXT:
        return "external";
    case ESP_RST_SW:
        return "software";
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
        return "int-wdt";
    case ESP_RST_TASK_WDT:
        return "task-wdt";
    case ESP_RST_WDT:
        return "wdt";
    case ESP_RST_DEEPSLEEP:
        return "deepsleep";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_USB:
        return "usb";
    case ESP_RST_JTAG:
        return "jtag";
    default:
        return "unknown";
    }
}

static LocalTime localNow()
{
    LocalTime t;
    t.valid = systemTimeValid();
    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    t.wday = local.tm_wday;
    t.minuteOfDay = local.tm_hour * 60 + local.tm_min;
    t.second = local.tm_sec;
    return t;
}

/** Write the captured log to the SD card with a line saying when and why. */
static void flushLogs(const char* what)
{
    char header[192];
    char stamp[32] = "no-clock";
    if (systemTimeValid()) {
        time_t now = time(nullptr);
        struct tm local = {};
        localtime_r(&now, &local);
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S %Z", &local);
    }
    snprintf(header, sizeof(header),
             "=== %s fw %s rst %s boot %lu wake %lu fails %lu awake %lu ms: %s ===", stamp,
             CONFIG_LINELINK_FW_VERSION, s_resetReasonName,
             static_cast<unsigned long>(s_state.bootCount),
             static_cast<unsigned long>(s_state.wakeCount),
             static_cast<unsigned long>(s_state.failStreak),
             static_cast<unsigned long>(cycleElapsedMs()), what);

    if (!sdLogGetStats().enabled) {
        sdLogFlush(nullptr); /* Built without SD logging: just empty the buffer. */
        return;
    }

    /* A missing card fails every time; trying costs power on each cycle. */
    bool tryCard = s_state.sdFailStreak < SD_GIVE_UP_AFTER ||
                   s_state.sdSkipped >= SD_RETRY_EVERY_CYCLES;
    if (!tryCard) {
        sdLogDiscard();
        if (!s_sdCounted) {
            s_state.sdSkipped++;
        }
    } else if (sdLogFlush(header)) {
        s_state.sdFailStreak = 0;
        s_state.sdSkipped = 0;
        s_state.sdOk = 1;
    } else {
        if (!s_sdCounted) {
            if (s_state.sdFailStreak == 0) {
                addEvent("sd-fail");
            }
            s_state.sdFailStreak++;
        }
        s_state.sdSkipped = 0;
        s_state.sdOk = 2;
    }
    s_sdCounted = true;

    uint32_t dropped = sdLogGetStats().droppedBytes;
    s_state.logDropped += dropped - s_dropSeen;
    s_dropSeen = dropped;
}

static uint32_t failureSleep()
{
    return failureSleepSeconds(s_cfg, localNow(), s_state.failStreak);
}

/**
 * Fires when a wake cycle takes far too long, e.g. because the modem stopped
 * answering. Runs on the esp_timer task while the sign task is stuck.
 */
static void cycleWatchdog(void* arg)
{
    (void) arg;
    /* State first: nothing below may keep the sign from going to sleep. */
    s_state.watchdogTrips++;
    if (!s_failCounted) {
        s_state.failStreak++;
    }
    s_state.coldRestartPending = 1;
    s_state.lastAwakeMs = cycleElapsedMs();
    addEvent("wdt");
    /* The modem cannot be asked to switch its radio off, so reset it. */
    modemForceResetPin();
    esp_deep_sleep(static_cast<uint64_t>(failureSleep()) * 1000000ULL);
}

static void armWatchdog()
{
    esp_timer_stop(s_watchdog); /* Fails harmlessly when it is not running. */
    esp_timer_start_once(s_watchdog,
                         static_cast<uint64_t>(CONFIG_LINELINK_CYCLE_TIMEOUT_S) * 1000000ULL);
}

/**
 * Abandon the cycle: back off in deep sleep and start over with a full modem
 * reset. Used when the modem or the network cannot be brought up.
 */
[[noreturn]] static void failCycle(const char* reason, bool modemFault)
{
    s_state.failStreak++;
    uint32_t seconds = failureSleep();
    ESP_LOGE(TAG, "Cycle failed (%s), %lu in a row, retrying in %lu s", reason,
             static_cast<unsigned long>(s_state.failStreak), static_cast<unsigned long>(seconds));
    addEvent("fail:%s", reason);

    /* A modem left searching for a network draws far more than the ESP32. */
    bool radioOff = s_modemUp && !modemNeedsReset() && modemRadioOff();
    if (!radioOff) {
        modemForceResetPin();
        modemFault = true;
    }

    /* No coverage is not the modem's fault: only reset it now and then. */
    if (modemFault || (s_state.failStreak % FAILS_PER_MODEM_RESET) == 0) {
        s_state.coldRestartPending = 1;
    }
    flushLogs(reason);
    s_state.lastAwakeMs = cycleElapsedMs();
    esp_timer_stop(s_watchdog);
    sdLogCycleEnded();
    esp_deep_sleep(static_cast<uint64_t>(seconds) * 1000000ULL);
}

/**
 * Re-apply the charger settings, read the battery and run the safety checks.
 * Runs before the modem is started so it also happens on cycles that fail.
 */
static void serviceCharger()
{
#if CONFIG_LINELINK_CHARGER_ENABLE
    ChargerRequest request;
    request.chargeMa = s_cfg.chargeMa;
    request.alarmLatched = s_state.chgAlarm != 0;

    if (!chargerService(request, s_chg)) {
        if (!s_state.chgMissing) {
            s_state.chgMissing = 1;
            addEvent("chg-missing");
        }
        return;
    }
    s_state.chgMissing = 0;

    if (s_chg.trip != ltc4015::Trip::None && !s_state.chgAlarm) {
        s_state.chgAlarm = static_cast<uint8_t>(s_chg.trip);
        addEvent("chg-alarm:%s", ltc4015::tripName(s_chg.trip));
    }
    if (s_chg.hold != (s_state.chgHold != 0)) {
        s_state.chgHold = s_chg.hold ? 1 : 0;
        addEvent(s_chg.hold ? "chg-hold" : "chg-released");
    }
    if (s_chg.suspendFailed != (s_state.chgSuspendFail != 0)) {
        s_state.chgSuspendFail = s_chg.suspendFailed ? 1 : 0;
        if (s_chg.suspendFailed) {
            addEvent("chg-write-fail");
        }
    }
    if (s_chg.settingsReapplied) {
        s_state.chgResets++;
    }
#endif
}

/**
 * Show the departures on the sign.
 *
 * @param fresh false when the departures could not be fetched this cycle; the
 * list is empty then and the display should keep what it shows.
 */
static void displayUpdate(const busArray& buses, bool inServiceNow, bool fresh)
{
    //Implement Display
    (void) buses;
    (void) inServiceNow;
    (void) fresh;
}

/** Execute a command sent by the gateway. */
static void handleCommand(const TelemetryReply& reply)
{
    /* Acknowledged before execution so a command can never run twice. */
    s_state.lastCommandId = reply.commandId;
    lastCommandIdSave(reply.commandId);
    addEvent("cmd:%s", reply.command);

    if (strcmp(reply.command, "reboot") == 0) {
        ESP_LOGW(TAG, "Rebooting on request of the gateway");
        flushLogs("reboot command");
        s_state.lastAwakeMs = cycleElapsedMs();
        sdLogCycleEnded();
        esp_restart();
    } else if (strcmp(reply.command, "logs") == 0) {
        if (cycleElapsedMs() / 1000 + 120 > CONFIG_LINELINK_CYCLE_TIMEOUT_S) {
            ESP_LOGW(TAG, "Not enough time left in this cycle to upload the log");
            addEvent("logs-skipped");
            return;
        }
        /* This cycle's log from RAM, in case the card is missing. */
        size_t n = sdLogCopyRecent(s_logTail, sizeof(s_logTail));
        flushLogs("logs command");
        const char* text = s_logTail;
        if (s_state.sdOk == 1) {
            /* The file also holds the cycles before this one. */
            size_t fromCard = sdLogReadTail(s_logFromCard, sizeof(s_logFromCard));
            if (fromCard > 0) {
                text = s_logFromCard;
                n = fromCard;
            }
        }
        /* Stop uploading in time to still sleep in an orderly way. */
        uint32_t budgetMs = (CONFIG_LINELINK_CYCLE_TIMEOUT_S - 90) * 1000u;
        uint32_t usedMs = cycleElapsedMs();
        uint32_t leftMs = usedMs < budgetMs ? budgetMs - usedMs : 0;
        if (n == 0) {
            const char* none = "(no log available)";
            telemetryUploadLog(none, strlen(none), reply.commandId, leftMs);
        } else {
            telemetryUploadLog(text, n, reply.commandId, leftMs);
        }
    } else if (strcmp(reply.command, "chg_resume") == 0) {
        ESP_LOGW(TAG, "Charger alarm cleared on request of the gateway");
        s_state.chgAlarm = 0;
        serviceCharger(); /* Releases the charger and checks the limits again. */
    } else if (strcmp(reply.command, "chg_stop") == 0) {
        ESP_LOGW(TAG, "Charging stopped on request of the gateway");
        s_state.chgAlarm = static_cast<uint8_t>(ltc4015::Trip::Manual);
        serviceCharger();
    } else {
        ESP_LOGW(TAG, "Unknown command '%s' ignored", reply.command);
    }
}

/** One wake cycle: fetch, display, report. Returns how to sleep afterwards. */
static SleepPlan runCycle(bool coldBoot, const char* resetReason)
{
    uint32_t registerMs = 0;
    if (!modemEnsureNetwork(&registerMs)) {
        failCycle("no-network", false);
    }

    /* The RTC drifts by minutes per day, the network time costs one command. */
    modemSyncClock((coldBoot || !systemTimeValid()) ? 5 : 1);

    LocalTime now = localNow();
    bool service = now.valid && inService(s_cfg, now);

    FetchResult fetch;
    if (service) {
        fetchDepartures(s_cfg, now.minuteOfDay, s_buses, fetch);
        /* One quick retry, but not after a slow failure: a second long wait
         * costs more than trying again after a short sleep. */
        if (!fetch.ok && fetch.ms < 15000 && !modemNeedsReset()) {
            fetchDepartures(s_cfg, now.minuteOfDay, s_buses, fetch);
        }
    } else {
        s_buses.clear();
    }

    s_buses.sort();
    for (int i = 0; i < s_buses.size(); i++) {
        ESP_LOGI(TAG, "Route: %s, ETA: %d min", s_buses.getRoute(i).c_str(), s_buses.getETA(i));
    }
    int nextEta = s_buses.getETA(0);
    std::string nextRoute = s_buses.size() > 0 ? s_buses.getRoute(0) : std::string();

    displayUpdate(s_buses, service, !service || fetch.ok);

    bool cycleOk = now.valid && (!service || fetch.ok);
    if (cycleOk) {
        s_state.failStreak = 0;
    } else {
        s_state.failStreak++;
        s_failCounted = true;
        if (now.valid) {
            addEvent("fetch-fail:http%d", fetch.httpStatus);
        } else {
            addEvent("no-clock");
        }
    }

    SleepPlan plan = planSleep(s_cfg, now, fetch.ok, nextEta, s_state.failStreak);

    bool reportDue = coldBoot || s_state.events[0] != '\0' || s_state.missedReports > 0 ||
                     (s_state.wakeCount % static_cast<uint32_t>(s_cfg.reportEvery)) == 0;
    /* While the gateway is unreachable, try less and less often. */
    if (s_state.missedReports > 0 && s_state.wakeCount < s_state.nextReportWake) {
        reportDue = false;
    }
    /* A transit request that got no answer at all means the data connection
     * is down; a report would only wait for the same timeout. */
    bool linkDown = service && !fetch.ok && fetch.httpStatus == 0;
    /* It may also be only the transit site that is down. Try a report on the
     * first failure and then every fourth, so the sign stays visible and
     * manageable through such an outage. */
    if (linkDown && (s_state.failStreak == 1 || (s_state.failStreak % 4) == 0)) {
        linkDown = false;
    }
    /* Two cheap commands; the SD log is the only record when no report gets out. */
    ModemHealth health;
    modemGetHealth(health);
    ESP_LOGI(TAG, "Signal: RSRP %d dBm, RSRQ %d.%d dB%s, supply %d mV, PSM %d, registered in %lu ms",
             health.rsrpDbm, health.rsrqTenthDb / 10, abs(health.rsrqTenthDb % 10),
             health.signalValid ? "" : " (not measured)", health.supplyMv, health.psmGranted,
             static_cast<unsigned long>(registerMs));

    if (modemGatewayReady() && reportDue && !linkDown && !modemNeedsReset()) {

        TelemetryReport report;
        report.bootCount = s_state.bootCount;
        report.wakeCount = s_state.wakeCount;
        report.resetReason = resetReason;
        report.awakeMs = cycleElapsedMs();
        report.lastAwakeMs = s_state.lastAwakeMs;
        report.sleepS = plan.seconds;
        report.sleepReason = plan.reason;
        report.radioOff = plan.radioOff;
        report.inService = service;
        report.fetchOk = fetch.ok;
        report.httpStatus = fetch.httpStatus;
        report.fetchMs = fetch.ms;
        report.registerMs = registerMs;
        report.departures = s_buses.size();
        report.nextRoute = nextRoute.c_str();
        report.nextEta = nextEta;
        report.failStreak = s_state.failStreak;
        report.watchdogTrips = s_state.watchdogTrips;
        report.missedReports = s_state.missedReports;
        report.signalValid = health.signalValid;
        report.rsrpDbm = health.rsrpDbm;
        report.rsrqTenthDb = health.rsrqTenthDb;
        report.supplyMv = health.supplyMv;
        report.psmGranted = health.psmGranted;
        /* The log is written after the report, so these describe the previous cycle. */
        report.sdOk = s_state.sdOk == 0 ? -1 : (s_state.sdOk == 1 ? 1 : 0);
        report.reportEvery = static_cast<uint32_t>(s_cfg.reportEvery);
        report.logDropped = s_state.logDropped;
        report.heapMinFree = esp_get_minimum_free_heap_size();
        report.lastCommandId = s_state.lastCommandId;
#if CONFIG_LINELINK_CHARGER_ENABLE
        report.chgPresent = s_chg.present ? 1 : 0;
        report.chgMeasValid = s_chg.measValid;
        report.vbatMv = s_chg.vbatMv;
        report.ibatMa = s_chg.ibatMa;
        report.vinMv = s_chg.vinMv;
        report.iinMa = s_chg.iinMa;
        report.vsysMv = s_chg.vsysMv;
        report.battTempValid = s_chg.battTempValid;
        report.battDeciC = s_chg.battDeciC;
        report.dieC = s_chg.dieDeciC / 10;
        report.chgState = s_chg.chargerState;
        report.chgSetMa = s_chg.setMa;
        report.chgAlarm = s_state.chgAlarm;
        report.chgHold = s_state.chgHold;
        report.chgResets = s_state.chgResets;
#endif
        report.events = s_state.events;

        TelemetryReply reply;
        if (telemetrySend(report, s_cfg, reply)) {
            s_state.events[0] = '\0';
            s_state.missedReports = 0;

            if (reply.configChanged) {
                if (!configSave(s_cfg)) {
                    addEvent("cfg-save-fail");
                }
                esp_log_level_set("*", static_cast<esp_log_level_t>(s_cfg.logLevel));
                addEvent("cfg:v%lu", static_cast<unsigned long>(s_cfg.version));
                /* The new intervals and service hours apply to this sleep already. */
                plan = planSleep(s_cfg, now, fetch.ok, nextEta, s_state.failStreak);
            }
            if (reply.command[0] != '\0') {
                handleCommand(reply);
            }
        } else {
            s_state.missedReports++;
            uint32_t pause = 1u << (s_state.missedReports > 4 ? 4 : s_state.missedReports);
            if (pause > REPORT_BACKOFF_MAX_WAKES) {
                pause = REPORT_BACKOFF_MAX_WAKES;
            }
            s_state.nextReportWake = s_state.wakeCount + pause;
        }
    }

    return plan;
}

/** Sleep as planned. Returns only in light sleep mode. */
static void sleepNow(const SleepPlan& plan)
{
    bool deepSleep = false;
#if CONFIG_LINELINK_DEEP_SLEEP
    deepSleep = true;
#endif

    if (modemNeedsReset() ||
        (s_state.failStreak > 0 && (s_state.failStreak % FAILS_PER_MODEM_RESET) == 0)) {
        /* Nothing has worked for a while, or the modem's command stream is
         * out of step: give the modem a full reset on the next wake. */
        s_state.coldRestartPending = 1;
        deepSleep = true;
    }

    ESP_LOGI(TAG, "Sleeping %lu s (%s%s)", static_cast<unsigned long>(plan.seconds), plan.reason,
             plan.radioOff ? ", radio off" : "");

    if (modemNeedsReset()) {
        /* The modem is not answering reliably; do not wait on it again. */
        modemForceResetPin();
    } else if (plan.radioOff) {
        modemRadioOff();
    } else {
        modemCloseConnections();
    }

    ESP_LOGI(TAG, "Summary: fails %lu, watchdog %lu, crashes %lu, reports missed %lu, "
                  "sd fails %lu, min heap %lu, pending events [%s]",
             static_cast<unsigned long>(s_state.failStreak),
             static_cast<unsigned long>(s_state.watchdogTrips),
             static_cast<unsigned long>(s_state.abnormalResets),
             static_cast<unsigned long>(s_state.missedReports),
             static_cast<unsigned long>(s_state.sdFailStreak),
             static_cast<unsigned long>(esp_get_minimum_free_heap_size()), s_state.events);

    /* The watchdog stays armed during the write on purpose: a card that
     * hangs must not keep the sign awake. */
    flushLogs(plan.reason);
    esp_timer_stop(s_watchdog);
    s_state.lastAwakeMs = cycleElapsedMs();
    sdLogCycleEnded();
    modemSleep(plan.seconds, deepSleep);
    /* Light sleep: a new cycle starts. */
    s_sdCounted = false;
    s_failCounted = false;
    sdLogCycleStarted();
}

static void signTask(void* arg)
{
    (void) arg;
    s_cycleStartUs = esp_timer_get_time();

    esp_reset_reason_t reason = esp_reset_reason();
    bool coldBoot = reason != ESP_RST_DEEPSLEEP;
    const char* reasonName = resetReasonName(reason);

    bool stateLost = s_state.magic != STATE_MAGIC;
    if (stateLost) {
        memset(&s_state, 0, sizeof(s_state));
        s_state.magic = STATE_MAGIC;
    }
    s_state.events[sizeof(s_state.events) - 1] = '\0';

    if (!coldBoot && s_state.coldRestartPending) {
        /* The last cycle failed. A software restart makes the modem library
         * hard reset the modem, which a wake from deep sleep does not. */
        s_state.coldRestartPending = 0;
        esp_restart();
    }
    s_state.coldRestartPending = 0;

    if (coldBoot) {
        s_state.bootCount++;
    }
    /* Counted here so that cycles that fail before reaching the network are
     * visible as gaps in the gateway's data. */
    s_state.wakeCount++;

    /* A crash or brownout that repeats must not turn into a tight reboot loop
     * with the modem attaching each time: from the second one in a row, sleep
     * first. A completed cycle clears the count. This runs before the logger
     * is installed so the crashed cycle's log stays in RTC memory until a
     * cycle gets far enough to write it to the card. */
    bool abnormal = reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
                    reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
                    reason == ESP_RST_BROWNOUT || reason == ESP_RST_CPU_LOCKUP;
    if (abnormal) {
        s_state.abnormalResets++;
        addEvent("reset:%s", reasonName);
        if (s_state.abnormalResets >= 2) {
            s_state.coldRestartPending = 1;
            modemForceResetPin();
            esp_deep_sleep(static_cast<uint64_t>(backoffSeconds(s_state.abnormalResets - 1)) *
                           1000000ULL);
        }
    }

    sdLogInstall();
    /* Info from the first line on; the stored log level is applied below. */
    esp_log_level_set("*", ESP_LOG_INFO);
    s_resetReasonName = reasonName;
    setenv("TZ", CONFIG_LINELINK_TIMEZONE, 1);
    tzset();
    ESP_LOGI(TAG, "LineLink %s, reset: %s, boot %lu, wake %lu", CONFIG_LINELINK_FW_VERSION,
             reasonName, static_cast<unsigned long>(s_state.bootCount),
             static_cast<unsigned long>(s_state.wakeCount));

    if (!storageInit()) {
        addEvent("nvs-fail");
    }
    if (configLoad(s_cfg)) {
        ESP_LOGI(TAG, "Using stored configuration version %lu",
                 static_cast<unsigned long>(s_cfg.version));
    }
    esp_log_level_set("*", static_cast<esp_log_level_t>(s_cfg.logLevel));

    if (coldBoot) {
        if (stateLost) {
            s_state.lastCommandId = lastCommandIdLoad();
        }
        addEvent("boot:%s", reasonName);
    }
    if (coldBoot || (s_state.wakeCount % PRUNE_EVERY_WAKES) == 0) {
        sdLogPrune();
    }

    const esp_timer_create_args_t watchdogArgs = {
        .callback = &cycleWatchdog,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "cycle_wdt",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&watchdogArgs, &s_watchdog));
    armWatchdog();

    serviceCharger();

    //Display Initialization

    //Modem Code
    if (!modemSetup(coldBoot)) {
        failCycle("modem-init", true);
    }
    s_modemUp = true;

    //Running Logic
    while (true) {
        SleepPlan plan = runCycle(coldBoot, reasonName);
        s_state.abnormalResets = 0;
        sleepNow(plan);

        /* Only reached in light sleep mode. */
        coldBoot = false;
        reasonName = "lightsleep";
        s_resetReasonName = reasonName;
        s_cycleStartUs = esp_timer_get_time();
        s_state.wakeCount++;
        armWatchdog();
        serviceCharger();
    }
}

extern "C" void app_main(void)
{
    /* The work runs in its own task so its stack size does not depend on the
     * project configuration. */
    xTaskCreate(signTask, "sign", SIGN_TASK_STACK, nullptr, 5, nullptr);
}
