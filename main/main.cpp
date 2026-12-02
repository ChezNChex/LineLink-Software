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
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "powerLog.h"

busArray array;

std::string day;
int hour;
std::string timeStamp;

int counter = 0;
int dataCounter = 0;

// Minute (Unix time / 60) of the board most recently sent to the display.
static time_t shownMinute = 0;

// Timing of the minute change. The ESP clock (internal RC oscillator in light
// sleep) only decides when to wake; the modem's network clock decides when the
// new minute has actually started, so the display never changes early.
static const int64_t  WAKE_EARLY_MS = 1500;      // wake this long before the minute, then watch the modem clock
static const int64_t  MIN_SLEEP_MS = 500;        // shorter than this is not worth a light sleep
static const uint32_t TICK_TIMEOUT_MS = 5000;    // extra time allowed for the modem to reach the minute

// Passes the charger's thermistor reading to the display, which picks its
// refresh mode from it. With no valid reading the display keeps the last one.
static void updateTemperature(){
    float celsius;
    bool known = powerTemperature(celsius);
    if (known) {
        displaySetTemperature(static_cast<int>(lroundf(celsius)));
    }
    // Slow refresh works across the panel's whole range, so use it while the
    // temperature is unknown rather than assuming it is warm enough for Fast.
    displayTestForceSlow(!known);
}

static bool sdLogSink(const char* text){
    return fileWrite(text);
}

// Nightly reboot. A reboot resets the modem, which then re-registers and gets
// fresh network time. Without it the modem keeps its own clock for as long as
// it stays registered, and that clock drifts (a minute in 5 days was seen in the
// field). The first draw after start-up is also a full panel refresh, which
// clears any ghosting once a day.
// The hour matters: before 4 AM fetchData() schedules the next fetch 6 hours
// later, so a reboot then would leave the morning without fresh data. 4 AM is
// still before the first buses.
static const int    NIGHTLY_REBOOT_HOUR = 4;
static const time_t MIN_UPTIME_BEFORE_REBOOT_S = 60 * 60;   // once per night: it is still the reboot hour after restarting
static time_t clockSetAt = 0;                               // wall-clock time at start-up, once the clock is set

// Reboots at the first minute tick in the reboot hour, if the sign has been up
// for at least MIN_UPTIME_BEFORE_REBOOT_S.
static void nightlyRebootIfDue()
{
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    if (local.tm_hour != NIGHTLY_REBOOT_HOUR) {
        return;
    }
    if (clockSetAt == 0 || now - clockSetAt < MIN_UPTIME_BEFORE_REBOOT_S) {
        return;
    }
    ESP_LOGW("MAIN", "nightly reboot to refresh the network time");
    fileWrite("Nightly reboot to refresh the network time");
    SDClose();
    displayPowerOff();      // waits for any drawing to finish first
    esp_restart();
}

static void rebootIfDisplayStuck()
{
    if (!displayIsHealthy()) {
        ESP_LOGE("display", "panel stuck, rebooting");
        SDClose();
        displayPowerOff();
        esp_restart();
    }
}

static void updateDisplay(){
    time_t now = time(nullptr);
    shownMinute = now / 60;
    DisplayBoard board;
    if (boardFromBuses(array, board, now)) {
        displayBoard(board);
    }
    rebootIfDisplayStuck();
}

static int64_t nowMs(){
    timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
}

void getTime(int& hour, std::string& day, tm* timeinfo){
    char day_buffer[10];
    strftime(day_buffer, sizeof(day_buffer), "%A", timeinfo);
    day = day_buffer;
    hour = timeinfo->tm_hour + timeinfo->tm_isdst;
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

// A bus due later than this is not shown on the board (as MAX_ETA_MIN in
// display_adapter.cpp), so it does not count as nearby.
static const int NEARBY_ETA_MIN = 120;

// Internet time (NTP) for the modem's clock, about once an hour. The first
// request comes a couple of minutes after start-up.
static const int NTP_EVERY_MIN = 60;
static int minutesSinceNtp = NTP_EVERY_MIN - 2;

static void ntpSyncIfDue(){
    int result = takeNtpResult();
    if (result != 0) {
        fileWrite(result > 0 ? "NTP time sync: accepted by the modem" : "NTP time sync: refused by the modem");
    }
    if (++minutesSinceNtp < NTP_EVERY_MIN) {
        return;
    }
    minutesSinceNtp = 0;
    if (requestNtpSync()) {
        ESP_LOGI("CLOCK", "NTP time sync requested");
    }
}

static void fetchData(){
    // dataCounter is still the interval that led to this fetch. Fetching every
    // minute, one missed fetch is tolerated; at 2 minutes or slower, none is.
    bool fresh = getData(array, dataCounter >= 2 ? 1 : 2);
    array.sort();
    logBuses();

    time_t now = time(nullptr);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    getTime(hour, day, &timeinfo);
    if (day == "Sunday") {
                            // Temporary Solution for run time on Sunday
        dataCounter = 1440;   // 24 Hours
        //esp_deep_sleep(86400000000);  // Deep Sleep for 24 hours
    } else if (hour < 4 || hour > 22) {
                            // Temporary Solution for run time outside of bus transit operation
        dataCounter = 360;   // 6 Hours
        //esp_deep_sleep(21600000000);  // Deep Sleep for 6 hours
    } else if (array.getETA(0) < 0 || array.getETA(0) > NEARBY_ETA_MIN) {
        ESP_LOGI("RESULT", "NO BUS NEARBY");
        dataCounter = 10;    // No bus due within 2 hours (nothing on the board): every 10 minutes
    } else if (array.getETA(0) >= 11) {
        dataCounter = 2;     // Next bus 11+ minutes away: every 2 minutes
    } else {
        dataCounter = 1;     // Next bus within 10 minutes: every minute
    }
    if (!fresh && dataCounter < 360) {
        dataCounter = 1;     // The fetch failed: try again in a minute (not out of hours)
    }
    updateDisplay();        // Display Update on Data Received
    getTimeStamp(timeStamp, &timeinfo);
    fileWrite(timeStamp);
    fileWrite(array);
    fileWrite(receiveDataUsage());
    counter = 0;
}

extern "C" void app_main(void)
{
    // Local time zone before anything reads local time.
    setenv("TZ", "CST6CDT", 1);
    tzset();

    //Display Initialization
    initArduino();      // TEST: Arduino core is needed by the display library
    displayInit();
    powerSetup();       // charger: safe settings first, then the thermistor reading
    updateTemperature();    // before the first draw, so the refresh mode matches the temperature
    displayMessage("CONNECTING");

    //Modem Code (also sets the clock from network time; no board is drawn before this)
    if(!modemSetup()) {
        displayMessage("CONNECTION FAILED. RESTARTING");
        displayPowerOff();
        esp_restart();
    }

    clockSetAt = time(nullptr);

    if (SDInitialize()) {
        powerSetLogSink(sdLogSink);     // from here on the power log also goes to the SD card
    }

    fetchData();

    //Running Logic: one pass per minute, starting right after the minute changes
    while(true) {
        waitForNextMinute();
        nightlyRebootIfDue();
        counter += 1;

        // Redraw at once so the time is never left on the old minute, even on
        // minutes that fetch (the fetch takes 10+ seconds).
        array.update();
        logBuses();
        updateDisplay();

        // Charger checks and log, after the minute's redraw so they never delay it.
        powerLog();
        updateTemperature();

        if (counter >= dataCounter){
            fetchData();
        }

        ntpSyncIfDue();     // after any fetch, so the modem is not busy with it

        ESP_LOGI("MAIN", "Counter: %d, Data Counter: %d", counter, dataCounter);
        logTimeStamp();
    }
    SDClose();
    displayPowerOff();
    esp_restart();
}
