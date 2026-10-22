#include "modemSetup.h"
#include <string>
#include <cstring>
#include <vector>


static constexpr const char* INITIALIZE = "Initialization";
static constexpr const char* PROCESS = "Process";
static constexpr const char* RESULT = "Result";
static constexpr const char* TAG = "ERROR";

static volatile bool http_response_received = false;
static volatile bool http_request_failed = false;

WalterModem modem;
WalterModemRsp rsp = {};
static char in_buf[MAX_BUFFER_SIZE];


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

void parseData(std::string data, std::vector<std::string>& routes, std::vector<std::string>& etas) {
  int count = 0;
  size_t pos = 0;
  size_t start = -1;
  size_t end = -1;

  std::string route;
  std::string eta;

  routes.clear();
  etas.clear();
  while (count < 9) {
    // Find all Route cells
    pos = data.find("<div class=\"route-abbr", pos);
    if (pos == -1) break;

    // Extract the route
    start = data.find(">", pos) + 8;
    end = data.find("<", start) - 6;
    route = data.substr(start, end - start);

    // Find all EDT cells
    pos = data.find("<div class=\"edt-cell", pos);
    if (pos == -1) break;

    // Extract the time
    start = data.find(">", pos) + 3;
    end = data.find("M", start) + 1;
    eta = data.substr(start, end - start);
 
    ESP_LOGI(PROCESS, "Route: %s, ETA: %s", route.c_str(), eta.c_str());
    routes.push_back(route);
    etas.push_back(eta);

    pos = end;
    count++;
  }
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
    return true;
}

void getData(std::vector<std::string>& routes, std::vector<std::string>& etas) {
    //if(!httpGet(HTTP_GET_ENDPOINT)) {
    //  ESP_LOGE(TAG, "HTTP GET failed");
    //}
    //const char jsonBody[] = "{\"stop\":{\"StopId\":411},\"selectedRoutes\":[{\"RouteId\":21},{\"RouteId\":2021},{\"RouteId\":2022}]}";
    const char jsonBody[] = "{\"stop\":{\"StopId\":411}}";
    if(!httpPost(HTTP_POST_ENDPOINT, (const uint8_t*) jsonBody, strlen(jsonBody),
                 "application/json")) {
                  ESP_LOGE(TAG, "HTTP POST failed");
    }
    vTaskDelay(pdMS_TO_TICKS(10000));
    std::string data ((char*)in_buf);
    vTaskDelay(pdMS_TO_TICKS(3000));
    parseData(data, routes, etas);


    //vTaskDelay(pdMS_TO_TICKS(10000));
    for (std::vector<std::string>::iterator it = routes.begin(); it != routes.end(); ++it) {
      ESP_LOGI(RESULT, "Route: %s", (*it).c_str());
    }
    for (std::vector<std::string>::iterator it = etas.begin(); it != etas.end(); ++it) {
      ESP_LOGI(RESULT, "ETA: %s", (*it).c_str());
    }
}
