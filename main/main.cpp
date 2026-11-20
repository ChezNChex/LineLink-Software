#include <cstdio>
#include <cstdlib>
#include <cmath>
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
static int  lowBattReads = 0;

static void rebootIfDisplayStuck();

// Passes the temperature to the display, which picks its refresh mode from it
// and refuses to draw outside the panel's range (below -15 C or above 60 C).
// The board thermistor is used if it has a valid reading. Otherwise the charger
// chip's own temperature keeps the too-cold check working, and the slow refresh
// is used because that reading is only rough. With no reading at all the
// display keeps the last one, also with the slow refresh.
static void updateTemperature(){
    float celsius;
    bool known = powerTemperature(celsius);
    if (known || powerDieTemperature(celsius)) {
        displaySetTemperature(static_cast<int>(lroundf(celsius)));
    }
    displayTestForceSlow(!known);
}

static bool sdLogSink(const char* text){
    return fileWrite(text);
}

static void sdNote(const char* text){
    if (sdMounted) {
        fileWrite(text);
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
    ESP_LOGW("SLEEP", "switching off for %d min", minutes);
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
    ESP_LOGE("MAIN", "failure %d in a row: %s", static_cast<int>(persist.failCount), text);
    sdNote(text);
    if (message) {
        displayMessage(text);
    }
    sleepFor(minutes);
}

static void rebootIfDisplayStuck()
{
    if (!displayIsHealthy()) {
        ESP_LOGE("display", "panel stuck, restarting");
        failSleep(nullptr);
    }
}

// ---- Battery ------------------------------------------------------------------------------------

[[noreturn]] static void lowBatterySleep(float volts){
    ESP_LOGW("BATTERY", "battery low (%.2f V): sleeping %d min, starts again at %.2f V",
             volts, LOW_BATT_SLEEP_MIN, BATT_OK_V);
    persist.lowBatt = 1;
    if (!persist.lowBattShown) {
        // Drawn once, then left on the e-paper; later wake-ups only measure.
        char text[64];
        snprintf(text, sizeof(text), "LOW BATTERY %.2f V, sign switched off", volts);
        sdNote(text);
        if (displayInit()) {
            updateTemperature();
            // Refused when it is too cold to draw; tried again at the next wake-up.
            if (displayLowBattery() && displayWaitIdle(120000) && displayIsHealthy()) {
                persist.lowBattShown = 1;
            }
        }
    }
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
        displayMessage("BUS TIMES UNAVAILABLE");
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
            return;
        }
        if (result == ClockSync::NoAnswer && nowMs() >= target * 1000) {
            // Modem not answering: fall back to the ESP clock, last set from the modem.
            ESP_LOGW("CLOCK", "modem clock unavailable, using the ESP clock for this minute");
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
    sdNote(timeStamp.c_str());

    if (ok) {
        array.sort();
        logBuses();
        haveData = true;
        fetchFailures = 0;
        persist.failCount = 0;      // working again: the next failure starts with the shortest wait
        dataCounter = nextFetchMinutes(timeinfo);
        if (sdMounted) {
            fileWrite(array);
            fileWrite(receiveDataUsage());
        }
    } else {
        // The buses already known are kept and go on counting down. Try again
        // next minute; after FETCH_FAILS_FOR_MESSAGE the board gives way to a message.
        fetchFailures++;
        dataCounter = 1;
        ESP_LOGE("MAIN", "fetch failed (%d in a row)", fetchFailures);
        sdNote("Fetch failed");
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
    displayInit();
    updateTemperature();    // before the first draw, so the refresh mode matches the temperature
    displayMessage("CONNECTING");

    //Modem Code (also sets the clock from network time; no board is drawn before this)
    if(!modemSetup()) {
        failSleep("NO CONNECTION");
    }

    // The display has switched the 3V3 output on by now; the SD card shares it.
    displayWaitIdle(60000);
    rebootIfDisplayStuck();
    sdMounted = SDInitialize(true);
    if (sdMounted) {
        powerSetLogSink(sdLogSink);     // from here on the power log also goes to the SD card
    }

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

        if (counter >= dataCounter){
            fetchData();
        }

        ESP_LOGI("MAIN", "Counter: %d, Data Counter: %d", counter, dataCounter);
        logTimeStamp();
    }
}
