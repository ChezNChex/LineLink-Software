#include "modemSetup.h"
#include <string>
#include <cstring>
#include <vector>
#include <ctime>
#include <cctype>
#include <sys/time.h>
#include "esp_timer.h"

static constexpr const char* INITIALIZE = "Initialization";
static constexpr const char* PROCESS = "Process";
static constexpr const char* RESULT = "Result";
static constexpr const char* TAG = "ERROR";
static constexpr const char* CLOCK = "CLOCK";

static volatile bool http_response_received = false;
static volatile bool http_request_failed = false;

WalterModem modem;
WalterModemRsp rsp = {};
static char in_buf[MAX_BUFFER_SIZE];
size_t bytesUsed = 0;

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
  while(regState != WALTER_MODEM_NETWORK_REG_NOT_SEARCHING) {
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
      break;

    case WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING:
      ESP_LOGI(RESULT, "Network registration: Registered (roaming)");
      break;

    case WALTER_MODEM_NETWORK_REG_NOT_SEARCHING:
      ESP_LOGI(RESULT, "Network registration: Not searching");
      break;

    case WALTER_MODEM_NETWORK_REG_SEARCHING:
      ESP_LOGI(RESULT, "Network registration: Searching");
      break;

    case WALTER_MODEM_NETWORK_REG_DENIED:
      ESP_LOGI(TAG, "Network registration: Denied");
      break;

    case WALTER_MODEM_NETWORK_REG_UNKNOWN:
      ESP_LOGI(TAG, "Network registration: Unknown");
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

    /* Keep room for the terminator, the message is printed as a string */
    if(data->data_len >= sizeof(in_buf)) {
      ESP_LOGI(TAG, "Could not receive HTTP message for profile %d (%u bytes do not fit)",
               data->profile_id, data->data_len);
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

void parseData(std::string data, busArray& array) {
  
  setenv("TZ", "CST6CDT", 1);
  tzset();
  time_t now;
  time(&now);
  struct tm * timeinfo;
  timeinfo = localtime(&now);
  char currHour[64];
  strftime(currHour, sizeof(currHour), "%H", timeinfo);
  char currMin[64];
  strftime(currMin, sizeof(currMin), "%M", timeinfo);
  std::string hou = currHour;
  std::string min = currMin;
  int current = (stoi(hou) * 60) + stoi(min);

  int count = 0;
  size_t pos = 0;
  size_t start = -1;
  size_t end = -1;

  std::string route;
  std::string eta;

  array.clear();
  while (pos != -1) {
    // Find all Route cells
    pos = data.find("<div class=\"route-abbr", pos);
    if (pos == -1) break;
    size_t rowStart = pos;

    // Extract the route
    start = data.find(">", pos) + 8;
    end = data.find("<", start) - 6;
    route = data.substr(start, end - start);

    // Find all EDT cells
    pos = data.find("<div class=\"edt-cell", pos);
    if (pos == -1) break;

    // GPS-lost icon: the row's bus cell shows a bus number only when the time
    // is live (GPS-tracked). An empty cell means the time is from the
    // timetable. Only the visible text counts: the cell's link holds digits
    // (a vehicle ID) even when it is empty. If the cell can't be found, no icon.
    bool timetableOnly = false;
    size_t busCell = data.find("<div class=\"bus-cell", rowStart);
    if (busCell != std::string::npos && busCell < pos) {
      size_t cellOpen = data.find(">", busCell);
      size_t cellClose = data.find("</div>", busCell);
      if (cellOpen != std::string::npos && cellClose != std::string::npos && cellClose < pos) {
        timetableOnly = true;
        bool inTag = false;
        for (size_t i = cellOpen + 1; i < cellClose; i++) {
          char c = data[i];
          if (c == '<') inTag = true;
          else if (c == '>') inTag = false;
          else if (!inTag && isdigit((unsigned char)c)) { timetableOnly = false; break; }
        }
      }
    }

    // Extract the time
    start = data.find(">", pos) + 3;
    end = data.find("M", start) + 1;
    if (end == -1 || end - start >= 12) break;
    eta = data.substr(start, end - start);
 
    
    int hours = 0;
    int minutes = 0;
    std::string M = eta.substr(eta.size() - 2, 1);
    if (M == "P") {
    hours += 12;
    }
    size_t ptr = eta.find(":");
    if (ptr == -1) break;
    hours += stoi(eta.substr(0, ptr));
    minutes = stoi(eta.substr(ptr + 1, 2)) + (hours * 60);
    ESP_LOGI(PROCESS, "Route: %s, ETA: %d Minutes Away%s", route.c_str(), (minutes - current),
             timetableOnly ? " (timetable, no GPS)" : "");
    if ((minutes - current) >= 0){
      array.setEntry(route, (minutes - current), timetableOnly);
    }
    pos = end;
    count++;
  }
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
        epoch = readModemClock();
        if (epoch >= 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (epoch < 0) {
        ESP_LOGE(CLOCK, "No network time from the modem after %d s", CLOCK_BOOT_TIMEOUT_S);
        return false;
    }
    if (syncTimeAt(epoch + 1, CLOCK_BOOT_TICK_MS) != ClockSync::Reached) {
        ESP_LOGE(CLOCK, "Modem clock did not tick; not trusting it");
        return false;
    }
    ESP_LOGI(CLOCK, "System clock synchronized to the modem");
    return true;
}

bool modemSetup(){
    if (modem.begin(UART_NUM_1)) {
        ESP_LOGI(RESULT, "Modem initiated.");
    } else {
        ESP_LOGI(TAG, "Error: Modem initiation failed.");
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
    return false;
    }

    if(!lteConnected() && !lteConnect()) {
      ESP_LOGE(TAG, "Failed to register to network");
      return false;
    }
    // Nothing with a time on it may be drawn until this succeeds.
    if (!syncTime()) {
      return false;
    }
    return true;
}

void getData(busArray& array) {
    //if(!httpGet(HTTP_GET_ENDPOINT)) {
    //  ESP_LOGE(TAG, "HTTP GET failed");
    //}
    const char jsonBody[] = "{\"stop\":{\"StopId\":411}}";
    if(!httpPost(HTTP_POST_ENDPOINT, (const uint8_t*) jsonBody, strlen(jsonBody),
                 "application/json")) {
                  ESP_LOGE(TAG, "HTTP POST failed");
    }
    vTaskDelay(pdMS_TO_TICKS(10000));
    std::string data ((char*)in_buf);
    parseData(data, array);
}

int receiveDataUsage(){
  int out = bytesUsed;
  bytesUsed = 0;
  return out;
}

void modemLightSleep(int sec, bool sleep){
  modem.sleep(sec, sleep);
}