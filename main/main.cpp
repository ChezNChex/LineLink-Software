#include <cstdio>
#include <string>
#include <vector>
#include <ctime>
#include <algorithm>
#include "modemSetup.h"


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

        //Sort entries
        array.sort();
        for (int i = 0; i < array.size(); i++){
            ESP_LOGI("RESULT", "Route: %s, ETA: %d Min", array.getRoute(i).c_str(), array.getETA(i));
        }
        //Implement Display
   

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
        } else if (array.getETA(0) >= 5) {
            timer = 120000;     // 2 Minutes
        } else if (array.getETA(0) >= 0) {
            timer = 60000;      // 1 Minute
        } else {  
            esp_restart();
        }
        ESP_LOGI("Result", "Timer = %d", timer);
        vTaskDelay(pdMS_TO_TICKS(timer));
    }
    esp_restart();
}
