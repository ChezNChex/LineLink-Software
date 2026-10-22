#include <cstdio>
#include <string>
#include <vector>
#include "modemSetup.h"
//#include "SD_MMC.h"

std::vector<std::string> etas;
std::vector<std::string> routes;

extern "C" void app_main(void)
{
    //SD Card test

    //Time Sync

    //Display Initialization

    //Modem Code
    if(!modemSetup()) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        esp_restart();
    } 
    //Running Logic [Planned to be dynamic timing]
    while(true) {
        getData(routes, etas);

        //Implement Display

        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}
