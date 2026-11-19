#include <driver/uart.h>
#include <esp_mac.h>
#include <esp_log.h>
#include <WalterModem.h>
#include <string>
#include <cstring>
#include <vector>
#include <ctime>
#include "busEntry.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define HTTP_PORT 80
#define HTTP_HOST "bus.wichitatransit.org"
#define HTTP_GET_ENDPOINT "/InfoPoint/Stops/Stop/411"
#define HTTP_POST_ENDPOINT "/InfoPoint/Stops/Detail"
#define MODEM_HTTP_PROFILE 1

#define MAX_BUFFER_SIZE 20000

bool modemSetup();
void getData(busArray& array);
void espPrint(char chr);
int receiveDataUsage();
void modemLightSleep(int sec, bool sleep);
void syncTime();