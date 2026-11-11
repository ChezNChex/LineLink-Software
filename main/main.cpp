#include <cstdio>
#include <string>
#include <vector>
#include <ctime>
#include <algorithm>
#include "modemSetup.h"
#include "display.h"
#include "display_adapter.h"
#include "esp32-hal.h"   // initArduino()
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"

// TEST: fixed fetch interval while testing the display (his dynamic timer is bypassed below)
static const int TEST_FETCH_MS = 60000;

// TEST: display demo. Runs once at boot, before the modem, so every screen can
// be checked on the panel without a network. Logs update times and free memory.
// Remove together with the other TEST lines before merging into main.
static void demoLogMemory(const char* when)
{
    ESP_LOGI("demo", "%s: free internal %u, free PSRAM %u", when,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void demoWait(const char* step)
{
    int64_t t0 = esp_timer_get_time();
    if (!displayWaitIdle(120000)) {
        ESP_LOGE("demo", "%s: display still busy after 120 s (healthy=%d)", step, displayIsHealthy());
    }
    ESP_LOGI("demo", "%s: finished in %lld ms", step, (long long)((esp_timer_get_time() - t0) / 1000));
    vTaskDelay(pdMS_TO_TICKS(4000));   // leave it on screen to look at
}

static void displayDemo()
{
    demoLogMemory("before displayInit");
    displayInit();
    demoWait("init");
    demoLogMemory("after displayInit");

    displayMessage("CONNECTING");
    demoWait("short message");

    displayMessage("connection lost error 53 please wait for reconnect");
    demoWait("long message (wrapping)");

    DisplayBoard b;
    memset(&b, 0, sizeof(b));
    strcpy(b.rows[0].route, "2022"); strcpy(b.rows[0].eta, "7 MIN");
    strcpy(b.rows[1].route, "17");   strcpy(b.rows[1].eta, "NOW");
    b.rowCount = 2;
    strcpy(b.date, "NOV 10");
    strcpy(b.time, "2:10 PM");
    displayBoard(b);
    demoWait("board with 2 rows (placeholders)");

    strcpy(b.rows[0].eta, "6 MIN"); b.rows[0].flash = true;     // ETA changed -> flash
    strcpy(b.rows[2].route, "202A"); strcpy(b.rows[2].eta, "23 MIN");
    b.rowCount = 3;
    strcpy(b.time, "2:11 PM");
    displayBoard(b);
    demoWait("board with flash");

    b.rows[0].flash = false;
    memcpy(b.rows[3].route, "202AB", 5);                         // too long on purpose -> dash + error log
    strcpy(b.rows[3].eta, "45 MIN");
    b.rowCount = 4;
    displayBoard(b);
    demoWait("board with an invalid route (expect dash + error)");

    displayBoard(b);
    demoWait("identical board (expect no update)");

    displayTestForceSlow(true);
    strcpy(b.time, "2:12 PM");
    displayBoard(b);
    demoWait("board in SLOW mode");
    displayTestForceSlow(false);

    displayMessage("CONNECTING");
    demoWait("back to CONNECTING");
    demoLogMemory("end of demo");
}


busArray array;

char hour_buffer[4];
char day_buffer[10];
std::string hour_string;
std::string day;
int hour;

int timer;

extern "C" void app_main(void)
{
    //Display Initialization
    initArduino();      // TEST: Arduino core is needed by the display library
    displayDemo();      // TEST: demo screens, ends showing "CONNECTING"

    //Modem Code
    if(!modemSetup()) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        esp_restart();
    } 

    time_t now;
    time(&now);
    struct tm * timeinfo;
    timeinfo = localtime(&now);

    //Running Logic
    while(true) {
        getData(array);
        for (int i = 0; i < array.size(); i++) {
            ESP_LOGI("Result", "Route: %s, ETA: %d", array.getRoute(i).c_str(), array.getETA(i));
        }

        //Sort entries
        array.sort();

        //Implement Display
        {   // TEST
            DisplayBoard board;
            if (boardFromBuses(array, board)) {
                displayBoard(board);
            }
            if (!displayIsHealthy()) {
                ESP_LOGE("display", "panel stuck, rebooting");
                esp_restart();
            }
        }
   

        // Dynamic Timer
        strftime(hour_buffer, sizeof(hour_buffer), "%H", timeinfo);
        hour_string = hour_buffer;
        hour = stoi(hour_string);
        strftime(day_buffer, sizeof(day_buffer), "%A", timeinfo);
        day = day_buffer;
        if (day == "Sunday") {
                                // Temporary Solution for run time on Sunday
            timer = 86400000;   // 24 Hours
        } else if (hour < 4 || hour > 22) {
                                // Temporary Solution for run time outside of bus transit operation
            timer = 21600000;   // 6 Hours
        } else if (array.getETA(0) >= 15) {
            timer = 600000;     // 10 Minutes
        } else if (array.getETA(0) >= 10) {
            timer = 180000;     // 3 Minutes
        } else if (array.getETA(0) >= 0) {
            timer = 120000;     // 2 Minutes
        } else {  
            esp_restart();
        }
        ESP_LOGI("Result", "Timer = %d", timer);
        vTaskDelay(pdMS_TO_TICKS(TEST_FETCH_MS));   // TEST: was vTaskDelay(pdMS_TO_TICKS(timer));
    }
    esp_restart();
}
