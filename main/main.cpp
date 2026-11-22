#include <cstdio>
#include <cstdlib>
#include <cmath>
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
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_sleep.h"

// ---------------------------------------------------------------------------
// DEMO BUILD: display-driver-only PCB. No charger, no SD card, no logging,
// display always on Fast refresh (no temperature input).
//
//   USE_CANNED_DATA 0 = live bus data over cellular (needs the SIM to connect)
//   USE_CANNED_DATA 1 = made-up buses, no cellular at all. The clock starts
//                       from the firmware's build time (Central time), so it is
//                       only right if flashed straight after building, and it
//                       restarts from that same time after every reboot.
// ---------------------------------------------------------------------------
#define USE_CANNED_DATA 1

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

static void rebootIfDisplayStuck()
{
    if (!displayIsHealthy()) {
        ESP_LOGE("display", "panel stuck, rebooting");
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

#if USE_CANNED_DATA
    // No modem: the ESP clock alone decides when the minute starts.
    while (true) {
        int64_t left = target * 1000 - nowMs();
        if (left <= 0) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(left > 20 ? left - 10 : 1));
    }
#endif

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

#if USE_CANNED_DATA
// Made-up routes: each runs every `headway` minutes, first at `offset` past
// midnight. Recomputed from the clock each minute, so ETAs count down, a bus
// at NOW leaves the next minute, and later buses move up.
struct CannedRoute { const char* route; int headway; int offset; bool gpsLost; };
static const CannedRoute CANNED_ROUTES[] = {
    {"202", 15, 4, false}, {"21", 20, 9, false}, {"202A", 30, 17, true}, {"Q", 25, 2, false},
};

static void cannedData(busArray& buses){
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    const int minuteOfDay = t.tm_hour * 60 + t.tm_min;
    buses.clear();
    for (const CannedRoute& r : CANNED_ROUTES) {
        int eta = ((r.offset - minuteOfDay) % r.headway + r.headway) % r.headway;
        buses.setEntry(r.route, eta, r.gpsLost);
        buses.setEntry(r.route, eta + r.headway, r.gpsLost);
    }
    buses.sort();
}

// Sets the clock from the build time (__DATE__ "Nov 20 2026", __TIME__ "14:03:22"),
// read as Central time.
static void setClockFromBuildTime(){
    static const char* MONTHS = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int day = 1, year = 2026, hh = 0, mm = 0, ss = 0;
    sscanf(__DATE__, "%3s %d %d", mon, &day, &year);
    sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);
    const char* m = strstr(MONTHS, mon);
    struct tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon = m ? static_cast<int>(m - MONTHS) / 3 : 0;
    t.tm_mday = day;
    t.tm_hour = hh;
    t.tm_min = mm;
    t.tm_sec = ss;
    t.tm_isdst = -1;     // let the time zone rules decide CST or CDT
    timeval tv = {};
    tv.tv_sec = mktime(&t);
    settimeofday(&tv, nullptr);
    ESP_LOGW("CLOCK", "canned mode: clock set from build time %s %s (not network time)", __DATE__, __TIME__);
}
#endif

[[maybe_unused]] static void fetchData(){   // unused in canned mode
    getData(array);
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
    } else if (array.getETA(0) >= 15) {
        dataCounter = 10;     // 10 Minutes
    } else if (array.getETA(0) >= 10) {
        dataCounter = 3;     // 3 Minutes
    } else if (array.getETA(0) >= 5) {
        dataCounter = 2;     // 2 Minutes
    } else if (array.getETA(0) >= 0) {
        dataCounter = 1;      // 1 Minute
    } else {
        ESP_LOGI("RESULT", "NO ARRIVING BUS DETECTED");
        dataCounter = 1;    // No bus detected
    }
    updateDisplay();        // Display Update on Data Received
    counter = 0;
}

extern "C" void app_main(void)
{
    // Local time zone before anything reads local time.
    setenv("TZ", "CST6CDT", 1);
    tzset();

    initArduino();      // TEST: Arduino core is needed by the display library
    power3v3Enable();   // 3.3 V peripheral rail (IO0), before the display starts

    // No temperature is ever given, so the display stays on Fast refresh.
    // Fast is out of the panel's spec below 0 C: indoor demo use only.
    displayInit();

#if USE_CANNED_DATA
    ESP_LOGW("MAIN", "DEMO: canned bus data, no cellular");
    setClockFromBuildTime();

    // Demo of the error screen: "OFFLINE" for about 10 s, counted from when it
    // is fully drawn, before the canned board.
    displayMessage("OFFLINE");
    displayWaitIdle(60000);
    vTaskDelay(pdMS_TO_TICKS(10000));
    cannedData(array);
    logBuses();
    updateDisplay();
#else
    ESP_LOGI("MAIN", "DEMO: live bus data");
    displayMessage("CONNECTING");

    //Modem Code (also sets the clock from network time; no board is drawn before this)
    if(!modemSetup()) {
        displayMessage("CONNECTION FAILED. RESTARTING");
        displayPowerOff();
        esp_restart();
    }

    fetchData();
#endif

    //Running Logic: one pass per minute, starting right after the minute changes
    while(true) {
        waitForNextMinute();
        counter += 1;

#if USE_CANNED_DATA
        cannedData(array);
        logBuses();
        updateDisplay();
#else
        // Redraw at once so the time is never left on the old minute, even on
        // minutes that fetch (the fetch takes 10+ seconds).
        array.update();
        logBuses();
        updateDisplay();

        if (counter >= dataCounter){
            fetchData();
        }
#endif

        ESP_LOGI("MAIN", "Counter: %d, Data Counter: %d", counter, dataCounter);
        logTimeStamp();
    }
    displayPowerOff();
    esp_restart();
}
