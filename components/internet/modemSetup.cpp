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

// The visible text of the page element that starts at `tagStart` (a '<'): what
// lies between its '>' and the next '<', with surrounding white space removed.
// Empty if the page is cut short. Does not depend on the page's line endings.
static std::string elementText(const std::string& data, size_t tagStart) {
  size_t open = data.find('>', tagStart);
  if (open == std::string::npos) return "";
  size_t close = data.find('<', open + 1);
  if (close == std::string::npos) return "";
  size_t a = open + 1;
  size_t b = close;
  while (a < b && isspace((unsigned char)data[a])) a++;
  while (b > a && isspace((unsigned char)data[b - 1])) b--;
  return data.substr(a, b - a);
}

// Minutes since midnight for a clock time like "5:25 PM" or "12:05 AM", or -1
// if the text is not a valid time. 12 AM is hour 0 and 12 PM is hour 12.
static int clockMinutes(const std::string& t) {
  size_t colon = t.find(':');
  if (colon == std::string::npos || colon == 0 || colon > 2) return -1;
  int hour = 0;
  for (size_t i = 0; i < colon; i++) {
    if (!isdigit((unsigned char)t[i])) return -1;
    hour = hour * 10 + (t[i] - '0');
  }
  if (t.size() < colon + 6) return -1;                      // "mm xM" after the colon
  if (!isdigit((unsigned char)t[colon + 1]) || !isdigit((unsigned char)t[colon + 2])) return -1;
  int minute = (t[colon + 1] - '0') * 10 + (t[colon + 2] - '0');
  char half = t[t.size() - 2];
  if (t[t.size() - 1] != 'M' || (half != 'A' && half != 'P')) return -1;
  if (hour < 1 || hour > 12 || minute > 59) return -1;
  hour %= 12;                                               // 12 AM -> 0, 12 PM -> 12 (below)
  if (half == 'P') hour += 12;
  return hour * 60 + minute;
}

// stale = the page is not from a fresh download (the fetch failed and this is
// the previous page again): its times are no longer live, so every bus is
// marked timetable-only (GPS-lost icon).
void parseData(std::string data, busArray& array, bool stale) {
  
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

  size_t pos = 0;

  std::string route;
  std::string eta;

  array.clear();
  while (pos != -1) {
    // Find all Route cells
    pos = data.find("<div class=\"route-abbr", pos);
    if (pos == -1) break;
    size_t rowStart = pos;

    // Extract the route
    route = elementText(data, pos);

    // Find all EDT cells
    pos = data.find("<div class=\"edt-cell", pos);
    if (pos == -1) break;

    // GPS-lost icon: the row's bus cell shows a bus number only when the time
    // is live (GPS-tracked). An empty cell means the time is from the
    // timetable. Only the visible text counts: the cell's link holds digits
    // (a vehicle ID) even when it is empty. If the cell can't be found, no icon.
    bool timetableOnly = stale;
    size_t busCell = data.find("<div class=\"bus-cell", rowStart);
    if (busCell != std::string::npos && busCell < pos) {
      size_t cellOpen = data.find(">", busCell);
      size_t cellClose = data.find("</div>", busCell);
      if (cellOpen != std::string::npos && cellClose != std::string::npos && cellClose < pos) {
        timetableOnly = true;
        bool inTag = false;
        bool busNumber = false;
        for (size_t i = cellOpen + 1; i < cellClose; i++) {
          char c = data[i];
          if (c == '<') inTag = true;
          else if (c == '>') inTag = false;
          else if (!inTag && isdigit((unsigned char)c)) { busNumber = true; break; }
        }
        timetableOnly = stale || !busNumber;
      }
    }

    // Extract the time. A row whose route or time can't be read is skipped (and
    // logged), never guessed at, and never allowed to crash the sign.
    eta = elementText(data, pos);
    int minutes = clockMinutes(eta);
    pos += 1;                                  // continue the search after this row's time cell
    if (route.empty() || minutes < 0) {
      ESP_LOGW(PROCESS, "Skipped a row that could not be read (route \"%.8s\", time \"%.12s\")",
               route.c_str(), eta.c_str());
      continue;
    }
    ESP_LOGI(PROCESS, "Route: %s, ETA: %d Minutes Away%s", route.c_str(), (minutes - current),
             timetableOnly ? " (timetable, no GPS)" : "");
    if ((minutes - current) >= 0){
      array.setEntry(route, (minutes - current), timetableOnly);
    }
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

// --- Internet time (NTP) ------------------------------------------------------
// The modem only gets network time when it registers, then keeps its own clock,
// which drifts. AT+SQNNTP (Sequans AT manual, "Time synchronisation with NTP")
// makes the modem fetch the time from an NTP server and set its clock, to about
// a second. Mode 2 = on demand, in the background; the final 1 = set the clock.
static const char NTP_COMMAND[] = "AT+SQNNTP=2,\"pool.ntp.org\",1";
static const int  NTP_MAX_REFUSALS = 3;        // refused this often in a row: stop asking until reboot

static volatile int  ntpResult = 0;            // 1 accepted, -1 refused, 0 nothing new
static volatile int  ntpRefusals = 0;
static volatile bool ntpPending = false;

static void ntpCallback(const WalterModemRsp* rsp, void* args)
{
    if (rsp->result == WALTER_MODEM_STATE_OK) {
        ntpRefusals = 0;
        ntpResult = 1;
        ESP_LOGI(CLOCK, "NTP time sync accepted by the modem");
    } else {
        ntpRefusals = ntpRefusals + 1;
        ntpResult = -1;
        ESP_LOGW(CLOCK, "NTP time sync refused by the modem (%d in a row)", (int) ntpRefusals);
    }
    ntpPending = false;
}

bool requestNtpSync()
{
    static WalterModemRsp ntpRsp;
    if (ntpRefusals >= NTP_MAX_REFUSALS || ntpPending) {
        return false;    // switched off after repeated refusals, or one is still in progress
    }
    ntpPending = true;
    ntpRsp = {};
    if (!modem.sendCmd(NTP_COMMAND, "OK", &ntpRsp, ntpCallback, nullptr)) {
        ntpPending = false;
        return false;
    }
    return true;
}

int takeNtpResult()
{
    int result = ntpResult;
    ntpResult = 0;
    return result;
}

bool getData(busArray& array, int missesBeforeStale) {
    //if(!httpGet(HTTP_GET_ENDPOINT)) {
    //  ESP_LOGE(TAG, "HTTP GET failed");
    //}
    const char jsonBody[] = "{\"stop\":{\"StopId\":411}}";
    http_response_received = false;
    http_request_failed = false;
    if(!httpPost(HTTP_POST_ENDPOINT, (const uint8_t*) jsonBody, strlen(jsonBody),
                 "application/json")) {
                  ESP_LOGE(TAG, "HTTP POST failed");
    }
    vTaskDelay(pdMS_TO_TICKS(10000));
    // A slow connection: give the page up to 20 s more before calling it missing,
    // so a late page is not mistaken for a failed fetch.
    for (int waited = 0; waited < 20000 && !http_response_received && !http_request_failed; waited += 100) {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    // No fresh page (the request failed or nothing arrived): the old page is read
    // again. After `missesBeforeStale` misses in a row its times are no longer
    // treated as live, and every bus is marked timetable-only.
    static int missedFetches = 0;
    bool fresh = http_response_received && !http_request_failed;
    missedFetches = fresh ? 0 : missedFetches + 1;
    bool stale = missedFetches >= missesBeforeStale;
    if (!fresh) {
      ESP_LOGW(TAG, "No fresh bus data (%d in a row): showing the previous page%s", missedFetches,
               stale ? " as timetable times" : "");
    }
    std::string data ((char*)in_buf);
    parseData(data, array, stale);
    return fresh;
}

int receiveDataUsage(){
  int out = bytesUsed;
  bytesUsed = 0;
  return out;
}

void modemLightSleep(int sec, bool sleep){
  modem.sleep(sec, sleep);
}