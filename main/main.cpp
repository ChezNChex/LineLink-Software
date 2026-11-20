#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>
#include <ctime>
#include <algorithm>
#include <sys/time.h>
#include "modemSetup.h"
#include "SD_Logging.h"
#include "display.h"
#include "display_adapter.h"
#include "esp32-hal.h"   // initArduino()
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "powerLog.h"

busArray array;

std::string timeStamp;

int counter = 0;        // minutes since the last fetch
int dataCounter = 0;    // minutes between fetches

// Minute (Unix time / 60) of the board most recently sent to the display.
static time_t shownMinute = 0;

// Timing of the minute change. The ESP clock (internal RC oscillator in light
// sleep) only decides when to wake; the modem's network clock decides when the
// new minute has actually started, so the display never changes early.
static const int64_t  WAKE_EARLY_MS = 1500;      // wake this long before the minute, then watch the modem clock
static const int64_t  MIN_SLEEP_MS = 500;        // shorter than this is not worth a light sleep
static const uint32_t TICK_TIMEOUT_MS = 5000;    // extra time allowed for the modem to reach the minute

// ---- Service hours ------------------------------------------------------------------
// Buses run Monday to Saturday; fetching happens from 4:00 up to 22:59.
static const int SERVICE_START_HOUR = 4;
static const int SERVICE_LAST_HOUR  = 22;
static const int NO_BUS_FETCH_MIN   = 5;         // fetch interval while the page lists no buses

// ---- Battery protection ----------------------------------------------------------------
// Below BATT_LOW_V (and not being charged) the sign shows the low battery
// screen, switches everything off and sleeps. It checks again every
// LOW_BATT_SLEEP_MIN minutes and only starts again at BATT_OK_V.
static const float BATT_LOW_V = 3.40f;           // per cell
static const float BATT_OK_V  = 3.60f;           // per cell
static const float CHARGING_A = 0.05f;           // more than this into the battery counts as charging
static const int   LOW_CONFIRM_READS = 2;        // minutes in a row below BATT_LOW_V while running
static const int   LOW_BATT_SLEEP_MIN = 30;

// Taken off the ESP32's own temperature when it is the only reading there is.
static const float ESP_SELF_HEAT_C = 15.0f;

// ---- Failures ------------------------------------------------------------------------------
static const int FETCH_FAILS_FOR_MESSAGE = 3;    // failed fetches in a row before the board is replaced by a message
static const int FETCH_FAILS_FOR_RESTART = 15;   // ...and before the sign restarts (which restarts the modem)
// Minutes asleep before each restart after a failure: longer every time in a
// row, so a sign with no signal does not drain its battery retrying.
static const int BACKOFF_MIN[] = { 1, 5, 15, 30, 60 };
static const int BACKOFF_STEPS = sizeof(BACKOFF_MIN) / sizeof(BACKOFF_MIN[0]);

static const gpio_num_t PIN_3V3_ENABLE = GPIO_NUM_0;    // Walter 3V3 output: LOW = on (display and SD card)
static const gpio_num_t PIN_PCB_ENABLE = GPIO_NUM_10;   // display PCB: HIGH = on

// Kept across restarts and deep sleep (not across loss of power).
static const uint32_t PERSIST_MAGIC = 0x4C4C5431;   // "LLT1"
struct Persist {
    uint32_t magic;
    uint8_t  failCount;       // failures in a row; cleared by a successful fetch
    uint8_t  lowBatt;         // sleeping because the battery is low
    uint8_t  lowBattShown;    // the low battery screen is on the display
    uint8_t  pad;
};
static RTC_NOINIT_ATTR Persist persist;

static bool haveData = false;       // at least one fetch has succeeded since start-up
static int  fetchFailures = 0;      // failed fetches in a row
static bool sdMounted = false;
static bool sdTried = false;
static bool displayStarted = false;
static bool battRecovered = false;  // woke from the low battery sleep on this start
static int  lowBattReads = 0;
static int  clockFallbacks = 0;     // minutes in a row timed by the ESP clock

static void rebootIfDisplayStuck();
static void logEvent(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Passes the temperature to the display, which picks its refresh mode from it
// and refuses to draw outside the panel's range (below -15 C or above 60 C).
// The display never draws without a temperature: it could be too cold.
//   1. Board thermistor: the real reading; fast refresh allowed.
//   2. Charger chip temperature, if the thermistor has no valid reading.
//   3. The ESP32's own temperature, if the charger is not answering at all.
//      The chip runs warmer than its surroundings, so ESP_SELF_HEAT_C is taken
//      off: it must read above 0 C before anything is drawn.
// 2 and 3 are rough, so the slow refresh (good for the whole range) is used.
// With no reading at all, drawing is blocked.
static void updateTemperature(){
    float celsius = 0;
    const char* source = "thermistor";
    bool known = powerTemperature(celsius);
    bool have = known;
    if (!have && powerDieTemperature(celsius)) {
        have = true;
        source = "no thermistor reading; charger chip";
    }
    if (!have) {
        float chip = temperatureRead();
        if (!std::isnan(chip) && chip > -60.0f && chip < 130.0f) {
            celsius = chip - ESP_SELF_HEAT_C;
            have = true;
            source = "charger not answering; ESP32 chip less self-heating allowance";
        }
    }
    if (have) {
        displaySetTemperature(static_cast<int>(lroundf(celsius)));
    } else {
        displayClearTemperature();
    }
    displayTestForceSlow(!known);

    // Log every change of refresh mode, with the reading that caused it.
    static bool modeLogged = false;
    static DisplayMode lastMode = DisplayMode::Blocked;
    DisplayMode mode = displayGetMode();
    if (!modeLogged || mode != lastMode) {
        modeLogged = true;
        lastMode = mode;
        char reading[96];
        if (have) {
            snprintf(reading, sizeof(reading), "%s %.1f C", source, celsius);
        } else {
            snprintf(reading, sizeof(reading), "no temperature reading at all");
        }
        const char* what = mode == DisplayMode::Fast ? "fast refresh"
                         : mode == DisplayMode::Slow ? "slow refresh"
                         : (have ? "NOT UPDATING, outside the panel's temperature range"
                                 : "NOT UPDATING, it could be too cold");
        logEvent("display: %s (%s)", what, reading);
    }
}

static bool sdLogSink(const char* text){
    return fileWrite(text);
}

// One event line: always to the console, and to the SD card with the date and
// time in front (or "no clock" before the modem has given the time).
static void logEvent(const char* fmt, ...){
    char message[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    ESP_LOGI("EVENT", "%s", message);
    if (!sdMounted) {
        return;
    }
    char stamp[24];
    time_t now = time(nullptr);
    if (now > 1700000000) {
        struct tm local;
        localtime_r(&now, &local);
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
    } else {
        snprintf(stamp, sizeof(stamp), "no clock");
    }
    char line[240];
    snprintf(line, sizeof(line), "[%s] %s", stamp, message);
    fileWrite(line);
}

// Mounts the SD card once per start. railOn = the display has already
// switched the shared 3V3 output on.
static void mountSd(bool railOn){
    if (sdTried) {
        return;
    }
    sdTried = true;
    sdMounted = SDInitialize(railOn);
}

// Writes the modem's collected notes (registration, clock, fetch errors) to the log.
static void logModemEvents(){
    std::string notes;
    if (!modemTakeEvents(notes)) {
        return;
    }
    size_t start = 0;
    while (start < notes.size()) {
        size_t end = notes.find('\n', start);
        if (end == std::string::npos) {
            end = notes.size();
        }
        if (end > start) {
            logEvent("%s", notes.substr(start, end - start).c_str());
        }
        start = end + 1;
    }
}

static const char* resetName(){
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "power on";
        case ESP_RST_SW:        return "restart by firmware";
        case ESP_RST_PANIC:     return "CRASH";
        case ESP_RST_INT_WDT:   return "WATCHDOG (interrupt)";
        case ESP_RST_TASK_WDT:  return "WATCHDOG (task)";
        case ESP_RST_WDT:       return "WATCHDOG";
        case ESP_RST_DEEPSLEEP: return "wake from sleep";
        case ESP_RST_BROWNOUT:  return "BROWNOUT (supply voltage dropped)";
        case ESP_RST_EXT:       return "reset pin";
        case ESP_RST_USB:       return "reset over USB";
        case ESP_RST_JTAG:      return "reset over JTAG";
        default:                return "other";
    }
}

static int64_t nowMs(){
    timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
}

void getTimeStamp(std::string& timeStamp, tm* timeinfo){
    char buffer[100];
    strftime(buffer, sizeof(buffer), "%c", timeinfo);
    timeStamp = buffer;
}

static void logTimeStamp(){
    time_t now = time(nullptr);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    getTimeStamp(timeStamp, &timeinfo);
    ESP_LOGI("MAIN", "Time Stamp: %s", timeStamp.c_str());
}

// ---- Switching off ------------------------------------------------------------------------

// Finishes any drawing, switches the display, SD card and modem radio off and
// sleeps. The picture stays on the e-paper. Does not return: the firmware
// starts again from app_main() when the time is up.
[[noreturn]] static void sleepFor(int minutes){
    if (minutes < 1) {
        minutes = 1;
    }
    logModemEvents();
    logEvent("switching off for %d min", minutes);
    if (sdMounted) {
        SDClose();
        sdMounted = false;
    }
    displayPowerOff();      // waits for drawing to finish first

    // Hold both power switches off for the whole sleep (also when the display
    // was never started on this boot). Released again at the top of app_main().
    gpio_set_direction(PIN_PCB_ENABLE, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_PCB_ENABLE, 0);
    gpio_set_direction(PIN_3V3_ENABLE, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_3V3_ENABLE, 1);
    gpio_hold_en(PIN_PCB_ENABLE);
    gpio_hold_en(PIN_3V3_ENABLE);

    modemDeepSleep(static_cast<uint32_t>(minutes) * 60);
}

// Something is wrong that only a restart may fix. Shows `message` (nullptr =
// leave the display alone) with the time until the next try, then sleeps
// before restarting: 1, 5, 15, 30, then 60 minutes for failures in a row.
[[noreturn]] static void failSleep(const char* message){
    if (persist.failCount < 250) {
        persist.failCount++;
    }
    int step = std::min<int>(persist.failCount, BACKOFF_STEPS) - 1;
    int minutes = BACKOFF_MIN[step];

    char text[80];
    snprintf(text, sizeof(text), "%s RETRY IN %d MIN", message ? message : "DISPLAY FAULT", minutes);
    logModemEvents();
    logEvent("FAILURE %d in a row: %s", static_cast<int>(persist.failCount), text);
    if (message) {
        displayMessage(text);
    }
    sleepFor(minutes);
}

static void rebootIfDisplayStuck()
{
    if (!displayIsHealthy()) {
        logEvent("display: panel stuck (an update or its start-up ran far too long)");
        failSleep(nullptr);
    }
}

// ---- Battery ------------------------------------------------------------------------------------

[[noreturn]] static void lowBatterySleep(float volts){
    persist.lowBatt = 1;
    bool drawn = false;
    if (!persist.lowBattShown) {
        // Drawn once, then left on the e-paper; later wake-ups only measure.
        if (displayInit()) {
            displayStarted = true;
            displayWaitIdle(35000);     // panel start-up, which also switches the SD card's supply on
            mountSd(true);
            updateTemperature();
            // Refused when it is too cold to draw; tried again at the next wake-up.
            if (displayLowBattery() && displayWaitIdle(120000) && displayIsHealthy()) {
                persist.lowBattShown = 1;
                drawn = true;
            }
        }
    }
    mountSd(displayStarted);    // no-op if already mounted
    logEvent("LOW BATTERY %.2f V: everything off, next check in %d min, starts again at %.2f V%s",
             volts, LOW_BATT_SLEEP_MIN, BATT_OK_V,
             drawn ? " (low battery screen drawn)" : (persist.lowBattShown ? "" : " (screen NOT drawn)"));
    sleepFor(LOW_BATT_SLEEP_MIN);
}

// Call after every charger reading. atBoot = nothing is switched on yet, so
// one reading is enough; while running the modem's bursts pull the voltage
// down for a moment, so two readings in a row are needed.
static void batteryCheck(bool atBoot){
    float volts, amps;
    if (!powerBattery(volts, amps)) {
        return;     // no reading: nothing to decide on
    }
    if (persist.lowBatt) {
        if (volts >= BATT_OK_V) {
            ESP_LOGI("BATTERY", "battery back at %.2f V: starting again", volts);
            battRecovered = true;       // logged with the start-up line, once the SD card is mounted
            persist.lowBatt = 0;
            persist.lowBattShown = 0;
            return;
        }
        lowBatterySleep(volts);
    }
    if (volts < BATT_LOW_V && amps < CHARGING_A) {
        lowBattReads++;
        if (atBoot || lowBattReads >= LOW_CONFIRM_READS) {
            lowBatterySleep(volts);
        }
    } else {
        lowBattReads = 0;
    }
}

// ---- Display ------------------------------------------------------------------------------------

// Draws what the sign should show right now. Resending the same screen costs
// nothing: the display only redraws when something changed.
static void updateDisplay(){
    time_t now = time(nullptr);
    shownMinute = now / 60;
    if (fetchFailures >= FETCH_FAILS_FOR_MESSAGE) {
        // Old bus times are worse than none.
        if (!displayMessage("BUS TIMES UNAVAILABLE")) {
            ESP_LOGW("display", "message refused");
        }
    } else if (haveData) {
        DisplayBoard board;
        if (boardFromBuses(array, board, now)) {
            displayBoard(board);
        }
    }
    // else: nothing fetched yet, "CONNECTING" stays up
    rebootIfDisplayStuck();
}

static void lightSleep(int64_t ms){
    ESP_LOGI("SLEEP", "sleep time: %lld ms", static_cast<long long>(ms));
    //modemLightSleep(next, true);                              // Set modem to light sleep (might need modem for time)
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(ms) * 1000ULL));
    esp_err_t err = esp_light_sleep_start();                    // Start light sleep and wake after timer ends
    if (err != ESP_OK) {
        // Not fatal: waitForNextMinute() still waits for the modem clock.
        ESP_LOGW("SLEEP", "light sleep refused: %s", esp_err_to_name(err));
    }
}

// Blocks until the minute after the one on the display has started, as told
// by the modem's network clock. Returns as soon as possible after the minute
// boundary, and never before it, so the caller can redraw the time.
static void waitForNextMinute(){
    const int64_t target = static_cast<int64_t>(shownMinute + 1) * 60;   // Unix seconds

    // Light sleep would freeze the panel mid-update, so only sleep once it is idle.
    int64_t untilWake = target * 1000 - WAKE_EARLY_MS - nowMs();
    bool idle = displayWaitIdle(untilWake > 0 ? static_cast<uint32_t>(untilWake) : 0);
    if (!idle) {
        rebootIfDisplayStuck();
    }
    untilWake = target * 1000 - WAKE_EARLY_MS - nowMs();
    if (idle && untilWake >= MIN_SLEEP_MS) {
        lightSleep(untilWake);
    }

    while (true) {
        int64_t untilTick = target * 1000 - nowMs();
        if (untilTick > WAKE_EARLY_MS) {
            vTaskDelay(pdMS_TO_TICKS(untilTick - WAKE_EARLY_MS));
        }
        ClockSync result = syncTimeAt(target, WAKE_EARLY_MS + TICK_TIMEOUT_MS);
        if (result == ClockSync::Reached) {
            if (clockFallbacks > 0) {
                logEvent("clock: modem clock answering again after %d min on the ESP clock", clockFallbacks);
                clockFallbacks = 0;
            }
            return;
        }
        if (result == ClockSync::NoAnswer && nowMs() >= target * 1000) {
            // Modem not answering: fall back to the ESP clock, last set from the modem.
            ESP_LOGW("CLOCK", "modem clock unavailable, using the ESP clock for this minute");
            if (clockFallbacks++ % 60 == 0) {       // first time, then once an hour
                logEvent("clock: modem clock not answering, using the ESP clock");
            }
            return;
        }
        // Behind: the ESP clock was ahead and has been pulled back; wait again.
    }
}

static void logBuses(){
    for (int i = 0; i < array.size(); i++){
        ESP_LOGI("RESULT", "Route: %s, ETA: %d Min", array.getRoute(i).c_str(), array.getETA(i));
    }
}

// ---- Fetching -------------------------------------------------------------------------------------

static bool inService(const tm& t){
    return t.tm_wday != 0 && t.tm_hour >= SERVICE_START_HOUR && t.tm_hour <= SERVICE_LAST_HOUR;
}

// Minutes from `t` to the next start of service (Monday to Saturday).
static int minutesUntilService(const tm& t){
    int minutes;
    int day = t.tm_wday;
    if (t.tm_hour < SERVICE_START_HOUR) {
        minutes = (SERVICE_START_HOUR - t.tm_hour) * 60 - t.tm_min;             // later today
    } else {
        minutes = (24 + SERVICE_START_HOUR - t.tm_hour) * 60 - t.tm_min;        // tomorrow
        day = (day + 1) % 7;
    }
    if (day == 0) {
        minutes += 24 * 60;     // no service on Sunday: Monday instead
    }
    return minutes < 1 ? 1 : minutes;
}

// Minutes until the next fetch, from the time of day and the nearest bus.
static int nextFetchMinutes(const tm& t){
    if (!inService(t)) {
        return minutesUntilService(t);      // fetch again exactly when service starts
    }
    if (array.size() == 0) {
        ESP_LOGI("RESULT", "NO ARRIVING BUS DETECTED");
        return NO_BUS_FETCH_MIN;
    }
    int eta = array.getETA(0);
    if (eta >= 15) return 10;
    if (eta >= 10) return 3;
    if (eta >= 5)  return 2;
    return 1;
}

static void fetchData(){
    bool ok = getData(array);

    time_t now = time(nullptr);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    getTimeStamp(timeStamp, &timeinfo);
    logModemEvents();

    if (ok) {
        array.sort();
        logBuses();
        if (fetchFailures > 0) {
            logEvent("fetch working again after %d failed", fetchFailures);
        }
        haveData = true;
        fetchFailures = 0;
        persist.failCount = 0;      // working again: the next failure starts with the shortest wait
        dataCounter = nextFetchMinutes(timeinfo);
        if (sdMounted) {
            fileWrite(timeStamp);
            fileWrite(array);
            fileWrite(receiveDataUsage());
        }
    } else {
        // The buses already known are kept and go on counting down. Try again
        // next minute; after FETCH_FAILS_FOR_MESSAGE the board gives way to a message.
        fetchFailures++;
        dataCounter = 1;
        logEvent("fetch FAILED (%d in a row)%s", fetchFailures,
                 fetchFailures == FETCH_FAILS_FOR_MESSAGE ? ": board replaced by BUS TIMES UNAVAILABLE" : "");
        if (fetchFailures >= FETCH_FAILS_FOR_RESTART) {
            failSleep("BUS TIMES UNAVAILABLE");
        }
    }
    updateDisplay();        // Display Update on Data Received
    counter = 0;
}

extern "C" void app_main(void)
{
    // Pins held through a deep sleep stay frozen until released.
    gpio_hold_dis(PIN_PCB_ENABLE);
    gpio_hold_dis(PIN_3V3_ENABLE);

    if (persist.magic != PERSIST_MAGIC) {       // first start after power-on
        persist = {};
        persist.magic = PERSIST_MAGIC;
    }

    // Local time zone before anything reads local time (US daylight saving rules).
    setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1);
    tzset();

    initArduino();      // Arduino core is needed by the display library and the charger code

    // Charger first: safe settings, the temperature, and the battery voltage
    // while nothing else is switched on. A low battery goes back to sleep here,
    // before the display and the modem use any of it.
    powerSetup();
    batteryCheck(true);

    //Display Initialization
    displayStarted = displayInit();

    // SD card as early as possible, so start-up problems are logged too. It
    // shares the 3V3 output with the display, which switches it on while the
    // panel starts; wait for that (the card is mounted even if the panel hangs).
    displayWaitIdle(35000);
    mountSd(true);
    {
        float volts = 0, amps = 0;
        bool battery = powerBattery(volts, amps);
        char batteryText[64] = "battery not read";
        if (battery) {
            snprintf(batteryText, sizeof(batteryText), "battery %.2f V %+.2f A", volts, amps);
        }
        logEvent("START: %s, failures in a row %d, %s%s", resetName(),
                 static_cast<int>(persist.failCount), batteryText,
                 battRecovered ? ", back from low battery sleep" : "");
    }
    if (sdMounted) {
        powerSetLogSink(sdLogSink);     // from here on the power log also goes to the SD card
    }
    rebootIfDisplayStuck();

    updateTemperature();    // before the first draw: nothing is drawn without a temperature

    // Without the charger there is no battery voltage and no charge limits, so
    // the sign does not run: it says so (if it is warm enough to draw) and
    // tries again later.
    if (!powerChargerFound()) {
        failSleep("BATTERY CHARGER NOT ANSWERING");
    }

    displayMessage("CONNECTING");

    //Modem Code (also sets the clock from network time; no board is drawn before this)
    if(!modemSetup()) {
        failSleep("NO CONNECTION");
    }

    logModemEvents();
    logEvent("connected, clock set");

    fetchData();

    //Running Logic: one pass per minute, starting right after the minute changes
    while(true) {
        const time_t before = shownMinute;
        waitForNextMinute();

        // Normally one minute; more if a fetch or a slow redraw ran past a minute.
        long elapsed = static_cast<long>(time(nullptr) / 60 - before);
        elapsed = std::clamp(elapsed, 1L, 120L);
        counter += static_cast<int>(elapsed);

        // Redraw at once so the time is never left on the old minute, even on
        // minutes that fetch (the fetch takes several seconds).
        for (long i = 0; i < elapsed; i++) {
            array.update();
        }
        logBuses();
        updateDisplay();

        // Charger checks and log, after the minute's redraw so they never delay it.
        powerLog();
        updateTemperature();
        batteryCheck(false);
        logModemEvents();
        if (!powerChargerFound()) {     // lost while running (several minutes of failed reads)
            failSleep("BATTERY CHARGER NOT ANSWERING");
        }

        if (counter >= dataCounter){
            fetchData();
        }

        ESP_LOGI("MAIN", "Counter: %d, Data Counter: %d", counter, dataCounter);
        logTimeStamp();
    }
}
