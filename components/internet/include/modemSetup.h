#pragma once
#include <driver/uart.h>
#include <esp_mac.h>
#include <esp_log.h>
#include <WalterModem.h>
#include <string>
#include <cstring>
#include <vector>
#include <ctime>
#include <cstdint>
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
// `hook` is called about once a second inside every long wait (network
// registration, clock, HTTP answer), so the caller can feed its watchdogs.
void modemSetIdleHook(void (*hook)());
// Operator name and signal of the serving cell, as text. False if not available.
bool modemSignal(char* text, size_t size);
// Radio off (lowest power while awake). False if the modem refused or was never started.
bool modemRadioOff();
// Moves the notes collected since the last call into `out`, one per line
// (network registration, clock corrections, why a fetch failed). Returns false
// if there are none. For the SD log.
bool modemTakeEvents(std::string& out);
// Fetches the stop page and fills `array` with the buses still to come.
// Returns false, leaving `array` as it was, if the request failed, no answer
// arrived, or the answer was not the stop page.
bool getData(busArray& array);
int receiveDataUsage();
void modemLightSleep(int sec, bool sleep);
// Starts the modem if it has not been started, then switches its radio off.
// Talks to the modem, so it can block if the modem has stopped answering.
bool modemLowPower();
// Deep sleep for `seconds`, with the modem library's state saved if the modem
// was started. Sends nothing to the modem. Does not return: the firmware
// restarts from app_main() when the time is up.
[[noreturn]] void modemSleepNow(uint32_t seconds);
// Blocking. Waits for network time from the modem, then sets the system clock
// at the start of a second. Returns false if no valid time arrives.
bool syncTime();

enum class ClockSync {
    Reached,    // modem clock is at or past the target; system clock set from it
    Behind,     // modem answered but has not reached the target yet (system clock pulled back to it)
    NoAnswer,   // no valid answer from the modem; system clock untouched
};
// Polls the modem clock until it reads `target` (Unix seconds) or later, for at
// most timeoutMs, and sets the system clock from it.
ClockSync syncTimeAt(int64_t target, uint32_t timeoutMs);