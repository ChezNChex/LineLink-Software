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
// Fetches the stop's page and fills `array`. When this many fetches in a row
// bring no fresh page, the old page's times stop being shown as live (every bus
// is marked timetable-only) until a fresh page arrives. Returns true if this
// fetch brought a fresh page.
bool getData(busArray& array, int missesBeforeStale = 2);

// Asks the modem to set its clock from an internet time server (NTP). Returns
// at once: the modem does it in the background, and the once-a-minute clock
// check then follows the corrected modem clock. Does nothing if earlier
// requests kept being refused. Returns false if no request was sent.
bool requestNtpSync();
// Result of the latest request, read once: 1 = accepted by the modem,
// -1 = refused, 0 = nothing new.
int takeNtpResult();
void espPrint(char chr);
int receiveDataUsage();
void modemLightSleep(int sec, bool sleep);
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