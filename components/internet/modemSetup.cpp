#include "modemSetup.h"
#include <string>
#include <cstring>
#include <vector>
#include <ctime>
#include <sys/time.h>
#include "esp_timer.h"
#include "esp_sleep.h"
#include <cstdarg>
#include <cstdio>
#include "arrivals.h"

static constexpr const char* INITIALIZE = "Initialization";
static constexpr const char* PROCESS = "Process";
static constexpr const char* RESULT = "Result";
static constexpr const char* TAG = "ERROR";
static constexpr const char* CLOCK = "CLOCK";

static volatile bool http_response_received = false;
static volatile bool http_request_failed = false;
static volatile int http_status = 0;
static bool modemBegun = false;

// Called about once a second (or more often) inside every long wait, so the
// caller can feed its watchdogs.
static void (*idleHook)() = nullptr;
static inline void idle() { if (idleHook) idleHook(); }
void modemSetIdleHook(void (*hook)()) { idleHook = hook; }

WalterModem modem;
WalterModemRsp rsp = {};
static char in_buf[MAX_BUFFER_SIZE];
size_t bytesUsed = 0;

// --- Event notes ---------------------------------------------------------------
// Short lines about what the modem did (registration, clock corrections, why a
// fetch failed). They are collected here, because some come from the modem
// library's own task, and main writes them to the SD card once a minute.
static SemaphoreHandle_t eventLock = nullptr;
static std::string eventText;
static const size_t EVENT_TEXT_MAX = 1500;      // per collection; more than this is dropped

static void noteEvent(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void noteEvent(const char* fmt, ...)
{
  if(eventLock == nullptr) {
    return;
  }
  char line[120];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  xSemaphoreTake(eventLock, portMAX_DELAY);
  if(eventText.size() + strlen(line) < EVENT_TEXT_MAX) {
    eventText += line;
    eventText += '\n';
  }
  xSemaphoreGive(eventLock);
}

bool modemTakeEvents(std::string& out)
{
  out.clear();
  if(eventLock == nullptr) {
    return false;
  }
  xSemaphoreTake(eventLock, portMAX_DELAY);
  out.swap(eventText);
  xSemaphoreGive(eventLock);
  return !out.empty();
}

bool lteConnected()
{
  WalterModemNetworkRegState regState = modem.getNetworkRegState();
  return (regState == WALTER_MODEM_NETWORK_REG_REGISTERED_HOME ||
          regState == WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING);
}

bool waitForNetwork(int timeout_sec = 300)
{
  ESP_LOGI(PROCESS, "Connecting to the network...");
  int time = 0;
  while(!lteConnected()) {
    printf(".");
    idle();
    vTaskDelay(pdMS_TO_TICKS(1000));
    time++;
    if(time > timeout_sec)
      return false;
  }
  printf("\r\n");
  ESP_LOGI(RESULT, "Connected to the network");
  return true;
}

bool lteDisconnect()
{
  /* Set the operational state to minimum */
  if(modem.setOpState(WALTER_MODEM_OPSTATE_MINIMUM)) {
    ESP_LOGI(RESULT, "Successfully set operational state to MINIMUM");
  } else {
    ESP_LOGE(TAG, "Could not set operational state to MINIMUM");
    return false;
  }

  /* Wait for the network to become available */
  WalterModemNetworkRegState regState = modem.getNetworkRegState();
  for(int i = 0; i < 100 && regState != WALTER_MODEM_NETWORK_REG_NOT_SEARCHING; i++) {
    vTaskDelay(pdMS_TO_TICKS(100));
    regState = modem.getNetworkRegState();
  }

  ESP_LOGI(TAG, "Disconnected from the network");
  return true;
}

bool lteConnect()
{
  /* Set the operational state to NO RF */
  if(modem.setOpState(WALTER_MODEM_OPSTATE_NO_RF)) {
    ESP_LOGI(TAG, "Successfully set operational state to NO RF");
  } else {
    ESP_LOGE(TAG, "Could not set operational state to NO RF");
    return false;
  }

  /* Create PDP context */
  if(modem.definePDPContext()) {
    ESP_LOGI(TAG, "Created PDP context");
  } else {
    ESP_LOGE(TAG, "Could not create PDP context");
    return false;
  }

  /* Set the operational state to full */
  if(modem.setOpState(WALTER_MODEM_OPSTATE_FULL)) {
    ESP_LOGI(TAG, "Successfully set operational state to FULL");
  } else {
    ESP_LOGE(TAG, "Could not set operational state to FULL");
    return false;
  }

  /* Set the network operator selection to automatic */
  if(modem.setNetworkSelectionMode(WALTER_MODEM_NETWORK_SEL_MODE_AUTOMATIC)) {
    ESP_LOGI(TAG, "Network selection mode was set to automatic");
  } else {
    ESP_LOGE(TAG, "Could not set the network selection mode to automatic");
    return false;
  }

  return waitForNetwork();
}

static void myNetworkEventHandler(WMNetworkEventType event, const WMNetworkEventData* data,
                                  void* args)
{
  if(event == WALTER_MODEM_NETWORK_EVENT_REG_STATE_CHANGE) {
    switch(data->cereg.state) {
    case WALTER_MODEM_NETWORK_REG_REGISTERED_HOME:
      ESP_LOGI(RESULT, "Network registration: Registered (home)");
      noteEvent("network: registered (home)");
      break;

    case WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING:
      ESP_LOGI(RESULT, "Network registration: Registered (roaming)");
      noteEvent("network: registered (roaming)");
      break;

    case WALTER_MODEM_NETWORK_REG_NOT_SEARCHING:
      ESP_LOGI(RESULT, "Network registration: Not searching");
      noteEvent("network: not searching");
      break;

    case WALTER_MODEM_NETWORK_REG_SEARCHING:
      ESP_LOGI(RESULT, "Network registration: Searching");
      noteEvent("network: searching");
      break;

    case WALTER_MODEM_NETWORK_REG_DENIED:
      ESP_LOGI(TAG, "Network registration: Denied");
      noteEvent("network: registration denied");
      break;

    case WALTER_MODEM_NETWORK_REG_UNKNOWN:
      ESP_LOGI(TAG, "Network registration: Unknown");
      noteEvent("network: registration unknown");
      break;

    default:
      break;
    }
  }
}

static void myHTTPEventHandler(WMHTTPEventType event, const WMHTTPEventData* data, void* args)
{
  switch(event) {
  case WALTER_MODEM_HTTP_EVENT_CONNECTED:
    if(data->rc != 0) {
      ESP_LOGI(TAG, "HTTP: Connection (profile %d) could not be established. (CURL: %d)",
               data->profile_id, data->rc);
      noteEvent("fetch: could not connect to the server (code %d)", data->rc);
      http_request_failed = true;
    } else {
      ESP_LOGI(RESULT, "HTTP: Connected successfully (profile %d)", data->profile_id);
    }
    break;

  case WALTER_MODEM_HTTP_EVENT_DISCONNECTED:
    ESP_LOGI(TAG, "HTTP: Disconnected successfully (profile %d)", data->profile_id);
    break;

  case WALTER_MODEM_HTTP_EVENT_CONNECTION_CLOSED:
    ESP_LOGI(TAG, "HTTP: Connection (profile %d) was interrupted (CURL: %d)", data->profile_id,
             data->rc);
    break;

  case WALTER_MODEM_HTTP_EVENT_RING:
    ESP_LOGI(RESULT,
             "HTTP: Message received on profile %d. (status: %d | content-type: %s | size: %u)",
             data->profile_id, data->status, data->content_type, data->data_len);

    http_status = data->status;

    /* Keep room for the terminator, the message is printed as a string */
    if(data->data_len >= sizeof(in_buf)) {
      ESP_LOGI(TAG, "Could not receive HTTP message for profile %d (%u bytes do not fit)",
               data->profile_id, data->data_len);
      noteEvent("fetch: answer of %u bytes is too large", (unsigned) data->data_len);
      http_request_failed = true;
      break;
    }

    /* Receive the HTTP message from the modem buffer, exactly the size reported by the ring */
    memset(in_buf, 0, sizeof(in_buf));
    if(modem.httpReceive(data->profile_id, reinterpret_cast<uint8_t *>(in_buf), data->data_len)) {
      in_buf[data->data_len] = '\0';
      http_response_received = true;
      ESP_LOGI(RESULT, "Received message for profile %d (%u bytes): %s", data->profile_id,
               data->data_len, in_buf);
      bytesUsed += data->data_len;
    } else {
      ESP_LOGI(TAG, "Could not receive HTTP message for profile %d", data->profile_id);
      noteEvent("fetch: answer could not be read from the modem");
      http_request_failed = true;
    }
    break;
  }
}

bool httpGet(const char* path)
{
  char ctBuf[64] = { 0 };

  http_response_received = false;
  http_request_failed = false;

  ESP_LOGI(PROCESS, "Sending HTTP GET to %s%s", HTTP_HOST, path);
  if(!modem.httpQuery(MODEM_HTTP_PROFILE, path, WALTER_MODEM_HTTP_QUERY_CMD_GET, ctBuf,
                      sizeof(ctBuf))) {
    ESP_LOGE(TAG, "HTTP GET query failed");
    return false;
  }
  ESP_LOGI(RESULT, "HTTP GET successfully sent");
  //return true;
  const int timeout_ms = 30000;
  const int poll_ms = 100;
  for (int elapsed = 0; elapsed < timeout_ms; elapsed += poll_ms) {
        if (http_response_received) {
            return true;
        }
        if (http_request_failed) {
            return false;
        }

        vTaskDelay(pdMS_TO_TICKS(poll_ms));
    }

    ESP_LOGE(TAG, "Timed out waiting for HTTP response");

    return false;
}

bool httpPost(const char* path, const uint8_t* body, size_t bodyLen,
              const char* mimeType = "application/json")
{
  char ctBuf[32] = { 0 };

  ESP_LOGI(TAG, "Sending HTTP POST to %s%s (content-type: %s | size: %d)", HTTP_HOST, path,
           mimeType, (int) bodyLen);
  if(!modem.httpSend(MODEM_HTTP_PROFILE, path, (uint8_t*) body, (uint16_t) bodyLen,
                     WALTER_MODEM_HTTP_SEND_CMD_POST, WALTER_MODEM_HTTP_POST_PARAM_JSON, ctBuf,
                     sizeof(ctBuf))) {
    ESP_LOGE(TAG, "HTTP POST failed");
    return false;
  }
  ESP_LOGI(TAG, "HTTP POST successfully sent");
  return true;
}

// --- Clock -------------------------------------------------------------------
// The modem's network clock (AT+CCLK?) is the reference for the time on the
// display. It only reports whole seconds, so to know where a second starts we
// poll it until the seconds value changes and set the ESP clock at that moment.
// This leaves the ESP clock at most one poll behind real time, never ahead, so
// a new minute is never shown early.

static const int64_t  MIN_VALID_EPOCH = 1700000000;   // Nov 2023: anything earlier is not network time
static const uint32_t CLOCK_POLL_MS = 20;             // gap between modem clock reads while watching for a tick
static const int      CLOCK_BOOT_TIMEOUT_S = 120;     // how long to wait for network time after boot
static const uint32_t CLOCK_BOOT_TICK_MS = 3000;      // a valid clock must tick within this

// One blocking read of the modem clock. Returns Unix time in whole seconds, or
// -1 if the modem did not answer or does not have network time yet.
static int64_t readModemClock()
{
    static WalterModemRsp clockRsp;
    clockRsp = {};
    if (!modem.getClock(&clockRsp)) {
        return -1;
    }
    if (clockRsp.type != WALTER_MODEM_RSP_DATA_TYPE_CLOCK) {
        return -1;
    }
    int64_t epoch = clockRsp.data.clock.epochTime;
    if (epoch < MIN_VALID_EPOCH) {
        return -1;   // includes the library's -1 for "no network time"
    }
    return epoch;
}

// atTick = the modem's seconds changed to `epoch` just now, so this moment is
// the start of that second. Otherwise only whole seconds are known: the ESP
// clock is left alone if it already agrees, so its finer phase is kept.
static void setSystemClock(int64_t epoch, bool atTick)
{
    timeval now{};
    gettimeofday(&now, nullptr);
    if (!atTick && now.tv_sec == static_cast<time_t>(epoch)) {
        return;
    }

    timeval tv{};
    tv.tv_sec = static_cast<time_t>(epoch);
    tv.tv_usec = 0;
    if (settimeofday(&tv, nullptr) != 0) {
        ESP_LOGE(CLOCK, "Failed to set system clock");
        return;
    }

    int64_t stepMs = (static_cast<int64_t>(epoch) - now.tv_sec) * 1000 - now.tv_usec / 1000;
    if (stepMs > 1000 || stepMs < -1000) {
        time_t t = static_cast<time_t>(epoch);
        struct tm utc;
        gmtime_r(&t, &utc);
        char buffer[32];
        strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &utc);
        ESP_LOGI(CLOCK, "System clock set to %s UTC (step %lld ms)", buffer, (long long) stepMs);
        noteEvent("clock: set to %s UTC (step %lld ms)", buffer, (long long) stepMs);
    }
}

ClockSync syncTimeAt(int64_t target, uint32_t timeoutMs)
{
    const int64_t start = esp_timer_get_time();
    int64_t prev = -1;
    int64_t lastValid = -1;
    while (true) {
        int64_t epoch = readModemClock();
        if (epoch >= 0) {
            if (epoch >= target) {
                setSystemClock(epoch, prev >= 0 && prev < epoch);
                return ClockSync::Reached;
            }
            lastValid = epoch;
        }
        prev = epoch;
        if (esp_timer_get_time() - start >= static_cast<int64_t>(timeoutMs) * 1000) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(CLOCK_POLL_MS));
    }
    if (lastValid >= 0) {
        // The modem is answering but has not reached `target`: the ESP clock is
        // running ahead. Pull it back so the caller's next wait is right.
        setSystemClock(lastValid, false);
        return ClockSync::Behind;
    }
    return ClockSync::NoAnswer;
}

bool syncTime()
{
    int64_t epoch = -1;
    for (int i = 0; i < CLOCK_BOOT_TIMEOUT_S; i++) {
        idle();
        epoch = readModemClock();
        if (epoch >= 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (epoch < 0) {
        ESP_LOGE(CLOCK, "No network time from the modem after %d s", CLOCK_BOOT_TIMEOUT_S);
        noteEvent("clock: no network time after %d s", CLOCK_BOOT_TIMEOUT_S);
        return false;
    }
    if (syncTimeAt(epoch + 1, CLOCK_BOOT_TICK_MS) != ClockSync::Reached) {
        ESP_LOGE(CLOCK, "Modem clock did not tick; not trusting it");
        noteEvent("clock: modem clock did not tick");
        return false;
    }
    ESP_LOGI(CLOCK, "System clock synchronized to the modem");
    return true;
}

bool modemSetup(){
    if (eventLock == nullptr) {
        eventLock = xSemaphoreCreateMutex();
    }
    if (modemBegun || modem.begin(UART_NUM_1)) {
        modemBegun = true;
        ESP_LOGI(RESULT, "Modem initiated.");
    } else {
        ESP_LOGI(TAG, "Error: Modem initiation failed.");
        noteEvent("modem: did not start");
        return false;
    }

    /* Set the network event handler (optional) */
    modem.setNetworkEventHandler(myNetworkEventHandler, NULL);

    /* Set the HTTP event handler */
    modem.setHTTPEventHandler(myHTTPEventHandler, NULL);

    if(modem.httpConfigProfile(MODEM_HTTP_PROFILE, HTTP_HOST, HTTP_PORT)) {
    ESP_LOGI(RESULT, "Successfully configured the HTTP profile");
    } else {
    ESP_LOGE(TAG, "Error: Failed to configure HTTP profile");
    noteEvent("modem: HTTP profile not accepted");
    return false;
    }

    if(!lteConnected() && !lteConnect()) {
      ESP_LOGE(TAG, "Failed to register to network");
      noteEvent("network: not registered, gave up");
      return false;
    }
    // Nothing with a time on it may be drawn until this succeeds.
    if (!syncTime()) {
      return false;
    }
    return true;
}

// Minutes after local midnight, for turning the page's clock times into ETAs.
static int minuteOfDay()
{
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    return local.tm_hour * 60 + local.tm_min;
}

bool getData(busArray& array) {
    static const int RESPONSE_TIMEOUT_MS = 30000;
    static const int POLL_MS = 100;

    http_response_received = false;
    http_request_failed = false;
    http_status = 0;

    const char jsonBody[] = "{\"stop\":{\"StopId\":411}}";
    if(!httpPost(HTTP_POST_ENDPOINT, (const uint8_t*) jsonBody, strlen(jsonBody),
                 "application/json")) {
        ESP_LOGE(TAG, "HTTP POST failed");
        noteEvent("fetch: request not accepted by the modem");
        return false;
    }

    // The answer arrives in myHTTPEventHandler. Wait for it instead of a fixed
    // time: this returns as soon as it is in, and a missing answer is noticed.
    for (int waited = 0; !http_response_received && !http_request_failed; waited += POLL_MS) {
        if (waited >= RESPONSE_TIMEOUT_MS) {
            ESP_LOGE(TAG, "No HTTP response within %d s", RESPONSE_TIMEOUT_MS / 1000);
            noteEvent("fetch: no answer within %d s", RESPONSE_TIMEOUT_MS / 1000);
            return false;
        }
        if (waited % 1000 == 0) {
            idle();
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    if (!http_response_received) {
        ESP_LOGE(TAG, "HTTP response could not be received");
        return false;
    }
    if (http_status >= 400) {
        ESP_LOGE(TAG, "Server answered with HTTP status %d", http_status);
        noteEvent("fetch: server answered with HTTP status %d", (int) http_status);
        return false;
    }

    // Parsed into a separate list, so a bad answer never wipes the buses already known.
    busArray fresh;
    int rows = parseArrivals(in_buf, minuteOfDay(), fresh);
    if (rows < 0) {
        ESP_LOGE(TAG, "Answer is not the stop page; keeping the previous bus times");
        noteEvent("fetch: answer was not the stop page");
        return false;
    }
    ESP_LOGI(RESULT, "%d arrivals on the page, %d still to come", rows, fresh.size());
    array = fresh;
    return true;
}

int receiveDataUsage(){
  int out = bytesUsed;
  bytesUsed = 0;
  return out;
}

void modemLightSleep(int sec, bool sleep){
  modem.sleep(sec, sleep);
}

bool modemSignal(char* text, size_t size){
  static WalterModemRsp info;
  info = {};
  if (!modemBegun || !modem.getCellInformation(WALTER_MODEM_SQNMONI_REPORTS_SERVING_CELL, &info)) {
    return false;
  }
  const WalterModemCellInformation& cell = info.data.cellInformation;
  snprintf(text, size, "operator \"%s\" (%u-%02u), RSRP %.1f dBm, RSRQ %.1f dB", cell.netName,
           (unsigned) cell.cc, (unsigned) cell.nc, (double) cell.rsrp, (double) cell.rsrq);
  return true;
}

bool modemRadioOff(){
  return modemBegun && modem.setOpState(WALTER_MODEM_OPSTATE_MINIMUM);
}

void modemDeepSleep(uint32_t seconds){
  if (seconds == 0) {
    seconds = 1;
  }
  // The modem powers up on its own, so it has to be started once before it can
  // be told to go to its lowest power state.
  if (!modemBegun && modem.begin(UART_NUM_1)) {
    modemBegun = true;
  }
  if (modemBegun) {
    // Radio off first, or the modem keeps searching and draining the battery
    // while the ESP32 sleeps. Failure is ignored: we are going to sleep anyway.
    if (!modem.setOpState(WALTER_MODEM_OPSTATE_MINIMUM)) {
      ESP_LOGW(TAG, "Could not switch the modem radio off before sleeping");
    }
    modem.sleep(seconds, false);    // does not return: wakes up as a restart
  }
  esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(seconds) * 1000000ULL);
  esp_deep_sleep_start();
}
