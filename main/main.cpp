#include <cstdio>
#include <string>
#include <vector>
#include <ctime>
#include <algorithm>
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
int second;
int currentMin = -1;
std::string timeStamp;

int counter = 0;
int dataCounter = 0;

static void displayDemo()
{
    displayInit();
    displayTestForceSlow(false);        // Temporary until temperature sensor reading code is implemented
    //displaySetTemperature(temp);
    displayMessage("CONNECTING");
}

static void updateDisplay(){
    DisplayBoard board;
    if (boardFromBuses(array, board)) {
        displayBoard(board);
    }
    if (!displayIsHealthy()) {
        ESP_LOGE("display", "panel stuck, rebooting");
        SDClose();
        esp_restart();
    }
}

void getTime(int& hour, std::string& day, tm* timeinfo){
    char day_buffer[10];
    strftime(day_buffer, sizeof(day_buffer), "%A", timeinfo);
    day = day_buffer;
    hour = timeinfo->tm_hour + timeinfo->tm_isdst;
}
int nextMinute(tm* timeinfo){
    time_t now;
    time(&now);
    localtime_r(&now, timeinfo);
    return 60 - timeinfo->tm_sec;
}

void getTimeStamp(std::string& timeStamp, tm* timeinfo){
    char buffer[100];
    strftime(buffer, sizeof(buffer), "%c", timeinfo);
    timeStamp = buffer;
}

void lightSleep(tm* timeinfo){

    time_t now;
    time(&now);
    localtime_r(&now, timeinfo);

    int second = timeinfo->tm_sec;
    int next = 59 - second;

    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(next) * 1000000UL));
    getTimeStamp(timeStamp, timeinfo);
    ESP_LOGI("MAIN", "Time Stamp: %s", timeStamp.c_str());
    ESP_LOGI("SLEEP", "sleep time: %d seconds", 61 - second);
    //modemLightSleep(next, true);                              // Set modem to light sleep (might need modem for time)
    esp_light_sleep_start();                                    // Start light sleep and wake after timer ends
    
    syncTime();
    time(&now);
    localtime_r(&now, timeinfo);
    second = timeinfo->tm_sec;
    ESP_LOGI("SLEEP", "Woke up at %02d:%02d:%02d", timeinfo->tm_hour, timeinfo->tm_min, timeinfo->tm_sec);

    uint32_t cause = esp_sleep_get_wakeup_causes();
    if (cause == ESP_SLEEP_WAKEUP_TIMER) {
        ESP_LOGI("SLEEP", "Woke up from timer");
    }
    //vTaskDelay(pdMS_TO_TICKS(next * 1000));
}

extern "C" void app_main(void)
{
    //Display Initialization
    initArduino();      // TEST: Arduino core is needed by the display library
    displayDemo();
    powerSetup();

    //Modem Code
    if(!modemSetup()) {
        displayMessage("CONNECTION FAILED. RESTARTING");
        displayPowerOff();
        esp_restart();
    } 

    SDInitialize();

    time_t now;
    time(&now);
    struct tm * timeinfo;
    timeinfo = localtime(&now);

    //Running Logic
    while(true) {
        if (counter >= dataCounter){
            getData(array);
            array.sort();
            for (int i = 0; i < array.size(); i++){
                ESP_LOGI("RESULT", "Route: %s, ETA: %d Min", array.getRoute(i).c_str(), array.getETA(i));
            }
            getTime(hour, day, timeinfo);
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
            getTimeStamp(timeStamp, timeinfo);
            fileWrite(timeStamp);
            fileWrite(array);
            fileWrite(receiveDataUsage());
            fileRead();
            counter = 0;
        } else {
            array.update();
            for (int i = 0; i < array.size(); i++){
                ESP_LOGI("RESULT", "Route: %s, ETA: %d Min", array.getRoute(i).c_str(), array.getETA(i));
            }
            updateDisplay();
        }

        if (displayWaitIdle(nextMinute(timeinfo) * 10000)){
            lightSleep(timeinfo);            // Set ESP32 to light sleep
        } else {
            if (!displayIsHealthy()) {
                ESP_LOGE("display", "panel stuck, rebooting");
                SDClose();
                displayPowerOff();
                esp_restart();
            }
        }
        //lightSleep(timeinfo);            // Set ESP32 to light sleep
        ESP_LOGI("MAIN", "Counter: %d, Data Counter: %d", counter, dataCounter);
        getTimeStamp(timeStamp, timeinfo);
        ESP_LOGI("MAIN", "Time Stamp: %s", timeStamp.c_str());
        counter += 1;
    }
    SDClose();
    displayPowerOff();
    esp_restart();
}
