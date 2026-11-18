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
    char hour_buffer[4];
    char day_buffer[10];
    std::string hour_string;

    strftime(hour_buffer, sizeof(hour_buffer), "%H", timeinfo);
    hour_string = hour_buffer;
    hour = stoi(hour_string);
    strftime(day_buffer, sizeof(day_buffer), "%A", timeinfo);
    day = day_buffer;
}

void nextMinute(int& secTil, tm* timeinfo){
    char sec_buffer[10];
    std::string sec_string;

    strftime(sec_buffer, sizeof(sec_buffer), "%S", timeinfo);
    sec_string = sec_buffer;
    secTil = stoi(sec_string);
}

void getTimeStamp(std::string& timeStamp, tm* timeinfo){
    char buffer[100];
    strftime(buffer, sizeof(buffer), "%c", timeinfo);
    timeStamp = buffer;
}

void lightSleep(int second, tm* timeinfo){
    nextMinute(second, timeinfo);
    modemLightSleep(second, true);                              // Set modem to light sleep
    esp_sleep_enable_timer_wakeup((61 - second) * 1000000);     // Sleep timer til next minute + 1 second buffer
    esp_light_sleep_start();                                    // Start light sleep and wake after timer ends
}

extern "C" void app_main(void)
{
    //Display Initialization
    initArduino();      // TEST: Arduino core is needed by the display library
    displayDemo();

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
            counter = 0;
        } else {
            array.update();
            updateDisplay();
        }
        if (displayWaitIdle(60000)){
            lightSleep(second, timeinfo);            // Set ESP32 to light sleep
        } else {
            if (!displayIsHealthy()) {
                ESP_LOGE("display", "panel stuck, rebooting");
                SDClose();
                displayPowerOff();
                esp_restart();
            }
        }
        counter += 1;
    }
    SDClose();
    displayPowerOff();
    esp_restart();
}
