#include "modemSetup.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/time.h>

#include <WalterModem.h>
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sdkconfig.h>

#include "departureParser.h"

static constexpr const char* TAG = "modem";

/** Any time before 2024-01-01 means the clock was never set. */
static constexpr time_t MIN_VALID_EPOCH = 1704067200;

static constexpr EventBits_t EVT_DONE = (1 << 0);
static constexpr EventBits_t EVT_FAIL = (1 << 1);
static constexpr EventBits_t EVT_ALL = EVT_DONE | EVT_FAIL;

static constexpr int NO_REQUEST = -1;

/** Longest wait for a response body that is already being read from the modem. */
static constexpr uint32_t RECEIVE_GRACE_MS = 35000; /* Just above the library's command timeout. */

/* Defined by the modem library's Kconfig; 45 is the Walter board's pin. */
#ifndef CONFIG_WALTER_MODEM_PIN_RESET
#define CONFIG_WALTER_MODEM_PIN_RESET 45
#endif

static WalterModem modem;

/**
 * Response struct for blocking commands. Static because the union inside is
 * large; only the main task uses it.
 */
static WalterModemRsp s_rsp = {};

static char s_rxBuf[MAX_BUFFER_SIZE];

/** State of the single in-flight HTTP request, guarded by s_rxLock. */
static struct {
    int profile = NO_REQUEST;
    int status = 0;
    size_t len = 0;
} s_req;

static SemaphoreHandle_t s_rxLock = nullptr;
static EventGroupHandle_t s_events = nullptr;
static bool s_gatewayReady = false;

/** Set when a response could not be read out of the modem, see modemNeedsReset(). */
static volatile bool s_needsReset = false;

/** Survives deep sleep: the network only reports PSM timers when they change. */
static RTC_DATA_ATTR int8_t s_psmGranted = -1;

static uint32_t elapsedMsSince(int64_t startUs)
{
    return static_cast<uint32_t>((esp_timer_get_time() - startUs) / 1000);
}

static bool waitForNetwork(int timeoutSec)
{
    ESP_LOGI(TAG, "Connecting to the network...");
    int denied = 0;
    for (int waited = 0; waited < timeoutSec; ++waited) {
        WalterModemNetworkRegState state = modem.getNetworkRegState();
        if (state == WALTER_MODEM_NETWORK_REG_REGISTERED_HOME ||
            state == WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING) {
            ESP_LOGI(TAG, "Connected to the network after %d s", waited);
            return true;
        }
        /* A network that keeps refusing the SIM will not change its mind in
         * the next minutes, stop burning power on it. */
        denied = (state == WALTER_MODEM_NETWORK_REG_DENIED) ? denied + 1 : 0;
        if (denied >= 20) {
            ESP_LOGE(TAG, "Registration denied by the network");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGE(TAG, "Not registered after %d s", timeoutSec);
    return false;
}

static bool lteConnect()
{
    /* Power saving has to be requested before attaching, the network answers
     * with the timers it grants in the registration result. Not fatal: the
     * sign still works without, it only uses more power. */
#if CONFIG_LINELINK_PSM_ENABLE
    if (modem.configPSM(WALTER_MODEM_PSM_ENABLE, CONFIG_LINELINK_PSM_TAU,
                        CONFIG_LINELINK_PSM_ACTIVE)) {
        ESP_LOGI(TAG, "Requested PSM (TAU %s, active %s)", CONFIG_LINELINK_PSM_TAU,
                 CONFIG_LINELINK_PSM_ACTIVE);
    } else {
        ESP_LOGW(TAG, "Could not request PSM");
    }
#else
    if (!modem.configPSM(WALTER_MODEM_PSM_DISABLE)) {
        ESP_LOGW(TAG, "Could not disable PSM");
    }
#endif

#if CONFIG_LINELINK_EDRX_ENABLE
    if (modem.configEDRX(WALTER_MODEM_EDRX_ENABLE_WITH_RESULT, CONFIG_LINELINK_EDRX_VALUE,
                         CONFIG_LINELINK_EDRX_PTW)) {
        ESP_LOGI(TAG, "Requested eDRX (%s, PTW %s)", CONFIG_LINELINK_EDRX_VALUE,
                 CONFIG_LINELINK_EDRX_PTW);
    } else {
        ESP_LOGW(TAG, "Could not request eDRX");
    }
#endif

    if (!modem.setOpState(WALTER_MODEM_OPSTATE_NO_RF)) {
        ESP_LOGE(TAG, "Could not set operational state to NO RF");
        return false;
    }

    if (!modem.definePDPContext()) {
        ESP_LOGE(TAG, "Could not create PDP context");
        return false;
    }

    if (!modem.setOpState(WALTER_MODEM_OPSTATE_FULL)) {
        ESP_LOGE(TAG, "Could not set operational state to FULL");
        return false;
    }

    if (!modem.setNetworkSelectionMode(WALTER_MODEM_NETWORK_SEL_MODE_AUTOMATIC)) {
        ESP_LOGE(TAG, "Could not set the network selection mode to automatic");
        return false;
    }

    return waitForNetwork(CONFIG_LINELINK_NETWORK_TIMEOUT_S);
}

static void networkEventHandler(WMNetworkEventType event, const WMNetworkEventData* data,
                                void* args)
{
    if (event != WALTER_MODEM_NETWORK_EVENT_REG_STATE_CHANGE) {
        return;
    }

    switch (data->cereg.state) {
    case WALTER_MODEM_NETWORK_REG_REGISTERED_HOME:
        ESP_LOGI(TAG, "Network registration: registered (home)");
        break;
    case WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING:
        ESP_LOGI(TAG, "Network registration: registered (roaming)");
        break;
    case WALTER_MODEM_NETWORK_REG_NOT_SEARCHING:
        ESP_LOGI(TAG, "Network registration: not searching");
        break;
    case WALTER_MODEM_NETWORK_REG_SEARCHING:
        ESP_LOGI(TAG, "Network registration: searching");
        break;
    case WALTER_MODEM_NETWORK_REG_DENIED:
        ESP_LOGW(TAG, "Network registration: denied");
        break;
    case WALTER_MODEM_NETWORK_REG_UNKNOWN:
        ESP_LOGW(TAG, "Network registration: unknown");
        break;
    default:
        break;
    }

    bool registered = data->cereg.state == WALTER_MODEM_NETWORK_REG_REGISTERED_HOME ||
                      data->cereg.state == WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING;
    if (registered) {
        /* An active time starting with "111" means the timer is deactivated. */
        bool granted = data->cereg.hasPsmInfo && data->cereg.activeTime[0] != '\0' &&
                       strncmp(data->cereg.activeTime, "111", 3) != 0;
        s_psmGranted = granted ? 1 : 0;
        if (granted) {
            ESP_LOGI(TAG, "PSM granted (active %s, TAU %s)", data->cereg.activeTime,
                     data->cereg.periodicTau);
        } else {
            ESP_LOGW(TAG, "PSM not granted by the network");
        }
    }
}

/**
 * Read a response nobody wants out of the modem so it cannot be mistaken for
 * the answer to a later request.
 *
 * The library reads exactly the number of bytes it is told to; a buffer of
 * any other size leaves body bytes in the AT stream. If the body cannot be
 * read in full the modem has to be reset before it is used again.
 */
static void drainResponse(int profile, size_t len)
{
    if (len == 0) {
        return;
    }
    uint8_t* scratch = static_cast<uint8_t*>(malloc(len));
    if (scratch == nullptr) {
        ESP_LOGE(TAG, "HTTP: cannot discard %u byte response, modem needs a reset",
                 (unsigned) len);
        s_needsReset = true;
        return;
    }
    if (!modem.httpReceive(profile, scratch, len)) {
        ESP_LOGE(TAG, "HTTP: discarding the response failed, modem needs a reset");
        s_needsReset = true;
    }
    free(scratch);
}

/**
 * Runs on the modem library's event task. Receiving the body here mirrors the
 * library's HTTP example; s_rxLock keeps the buffer consistent with the main
 * task.
 */
static void httpEventHandler(WMHTTPEventType event, const WMHTTPEventData* data, void* args)
{
    switch (event) {
    case WALTER_MODEM_HTTP_EVENT_CONNECTED:
        if (data->rc != 0) {
            ESP_LOGW(TAG, "HTTP: connection (profile %d) could not be established (CURL: %d)",
                     data->profile_id, data->rc);
            xSemaphoreTake(s_rxLock, portMAX_DELAY);
            if (s_req.profile == data->profile_id) {
                xEventGroupSetBits(s_events, EVT_FAIL);
            }
            xSemaphoreGive(s_rxLock);
        }
        break;

    case WALTER_MODEM_HTTP_EVENT_DISCONNECTED:
        break;

    case WALTER_MODEM_HTTP_EVENT_CONNECTION_CLOSED:
        ESP_LOGD(TAG, "HTTP: connection (profile %d) closed (CURL: %d)", data->profile_id,
                 data->rc);
        /* Not used to end a request: the notification of the previous
         * request can arrive after the next one was sent. */
        break;

    case WALTER_MODEM_HTTP_EVENT_RING: {
        ESP_LOGI(TAG, "HTTP: response on profile %d (status %d, %u bytes)", data->profile_id,
                 data->status, data->data_len);

        xSemaphoreTake(s_rxLock, portMAX_DELAY);

        if (s_req.profile != data->profile_id) {
            /* Late answer to a request that already timed out. Read it into a
             * scratch buffer so it cannot be mistaken for the next response. */
            ESP_LOGW(TAG, "HTTP: discarding unexpected response on profile %d",
                     data->profile_id);
            drainResponse(data->profile_id, data->data_len);
            xSemaphoreGive(s_rxLock);
            break;
        }

        bool ok = false;
        size_t len = data->data_len;
        if (len == 0) {
            /* Seen when the server sends no Content-Length. */
            ESP_LOGW(TAG, "HTTP: response without a body length");
            s_rxBuf[0] = '\0';
            ok = true;
        } else if (len >= sizeof(s_rxBuf)) {
            ESP_LOGE(TAG, "HTTP: response of %u bytes does not fit", (unsigned) len);
            drainResponse(data->profile_id, len);
        } else if (modem.httpReceive(data->profile_id, reinterpret_cast<uint8_t*>(s_rxBuf),
                                     len)) {
            s_rxBuf[len] = '\0';
            ok = true;
        } else {
            ESP_LOGE(TAG, "HTTP: could not receive response on profile %d", data->profile_id);
        }

        if (ok) {
            s_req.status = data->status;
            s_req.len = len;
        }
        /* The request is finished either way, later rings are strays. */
        s_req.profile = NO_REQUEST;
        xEventGroupSetBits(s_events, ok ? EVT_DONE : EVT_FAIL);
        xSemaphoreGive(s_rxLock);
        break;
    }
    }
}

bool modemNeedsReset()
{
    return s_needsReset;
}

#if CONFIG_LINELINK_GPS_ENABLE

/** A fix worse than this is retried while there is time left. */
static constexpr double GNSS_GOOD_ACCURACY_M = 100.0;
/** A fix worse than this is not reported at all. */
static constexpr double GNSS_USABLE_ACCURACY_M = 1000.0;
static constexpr uint32_t GNSS_ASSIST_WAIT_MS = 30000;

static volatile bool s_gnssFixReady = false;
static volatile bool s_gnssAssistReady = false;
static WMGNSSFixEvent s_gnssFix = {};

/** Runs on the modem library's task. */
static void gnssEventHandler(WMGNSSEventType event, const WMGNSSEventData* data, void* args)
{
    (void) args;
    if (event == WALTER_MODEM_GNSS_EVENT_FIX) {
        memcpy(&s_gnssFix, &data->gnssfix, sizeof(s_gnssFix));
        s_gnssFixReady = true;
    } else if (event == WALTER_MODEM_GNSS_EVENT_ASSISTANCE) {
        s_gnssAssistReady = true;
    }
}

static bool waitFlag(volatile bool& flag, int64_t deadlineUs)
{
    while (!flag) {
        if (esp_timer_get_time() >= deadlineUs) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    return true;
}

/** Download almanac and ephemeris when the modem says they are missing or old. */
static void gnssRefreshAssistance()
{
    s_rsp = {};
    if (!modem.gnssGetAssistanceStatus(&s_rsp) ||
        s_rsp.type != WALTER_MODEM_RSP_DATA_TYPE_GNSS_ASSISTANCE_DATA) {
        ESP_LOGW(TAG, "GPS: could not read the assistance status");
        return;
    }
    static const WMGNSSAssistanceType TYPES[] = {
        WALTER_MODEM_GNSS_ASSISTANCE_TYPE_ALMANAC,
        WALTER_MODEM_GNSS_ASSISTANCE_TYPE_REALTIME_EPHEMERIS,
    };
    bool need[2];
    for (int i = 0; i < 2; ++i) {
        const WMGNSSAssistance& a = s_rsp.data.gnssAssistance[TYPES[i]];
        need[i] = !a.available || a.timeToUpdate <= 0;
    }
    for (int i = 0; i < 2; ++i) {
        if (!need[i]) {
            continue;
        }
        s_gnssAssistReady = false;
        if (!modem.gnssUpdateAssistance(TYPES[i]) ||
            !waitFlag(s_gnssAssistReady,
                      esp_timer_get_time() + static_cast<int64_t>(GNSS_ASSIST_WAIT_MS) * 1000)) {
            ESP_LOGW(TAG, "GPS: assistance update %d failed, trying without", i);
        }
    }
}

bool modemGnssFix(uint32_t timeoutS, GnssFix& fix)
{
    fix = GnssFix {};

    if (!modem.gnssConfig()) {
        fix.error = "config";
        return false;
    }
    s_rsp = {};
    modem.gnssGetUTCTime(&s_rsp);
    if (s_rsp.data.clock.epochTime <= 4) {
        fix.error = "no-time";
        return false;
    }

    gnssRefreshAssistance();

    /* LTE and GNSS share the radio: detach first. */
    modemCloseConnections();
    if (!modemRadioOff()) {
        fix.error = "radio";
        return false;
    }
    fix.radioOff = true;

    int64_t deadlineUs = esp_timer_get_time() + static_cast<int64_t>(timeoutS) * 1000000LL;
    bool have = false;
    WMGNSSFixEvent best = {};
    uint32_t totalMs = 0;
    fix.error = "timeout";
    while (esp_timer_get_time() < deadlineUs) {
        s_gnssFixReady = false;
        if (!modem.gnssPerformAction(WALTER_MODEM_GNSS_ACTION_GET_SINGLE_FIX)) {
            fix.error = "start";
            break;
        }
        if (!waitFlag(s_gnssFixReady, deadlineUs)) {
            modem.gnssPerformAction(WALTER_MODEM_GNSS_ACTION_CANCEL);
            break;
        }
        if (s_gnssFix.status != WALTER_MODEM_GNSS_FIX_STATUS_READY) {
            fix.error = "status";
            break;
        }
        totalMs += s_gnssFix.timeToFix;
        if (!have || s_gnssFix.estimatedConfidence < best.estimatedConfidence) {
            best = s_gnssFix;
            have = true;
        }
        if (best.estimatedConfidence <= GNSS_GOOD_ACCURACY_M) {
            break;
        }
        fix.error = "inaccurate";
    }

    if (!have || best.estimatedConfidence > GNSS_USABLE_ACCURACY_M ||
        best.latitude < -90.0 || best.latitude > 90.0 || best.longitude < -180.0 ||
        best.longitude > 180.0) {
        ESP_LOGW(TAG, "GPS: no usable fix (%s)", fix.error);
        return false;
    }

    fix.valid = true;
    fix.error = "";
    fix.latE6 = static_cast<int32_t>(best.latitude * 1e6 + (best.latitude < 0 ? -0.5 : 0.5));
    fix.lonE6 = static_cast<int32_t>(best.longitude * 1e6 + (best.longitude < 0 ? -0.5 : 0.5));
    fix.accuracyM = static_cast<uint32_t>(best.estimatedConfidence + 0.5);
    fix.ttfS = totalMs / 1000;
    fix.sats = best.satCount;
    fix.timestamp = best.timestamp;
    return true;
}

#else /* !CONFIG_LINELINK_GPS_ENABLE */

bool modemGnssFix(uint32_t timeoutS, GnssFix& fix)
{
    (void) timeoutS;
    fix = GnssFix {};
    fix.error = "not-built";
    return false;
}

#endif

bool modemSetup(bool coldBoot)
{
    if (s_rxLock == nullptr) {
        s_rxLock = xSemaphoreCreateMutex();
    }
    if (s_events == nullptr) {
        s_events = xEventGroupCreate();
    }
    if (s_rxLock == nullptr || s_events == nullptr) {
        ESP_LOGE(TAG, "Out of memory");
        return false;
    }

    if (!modem.begin(UART_NUM_1)) {
        ESP_LOGE(TAG, "Modem initialization failed");
        return false;
    }
    ESP_LOGI(TAG, "Modem initialized");

    modem.setNetworkEventHandler(networkEventHandler, NULL);
    modem.setHTTPEventHandler(httpEventHandler, NULL);
#if CONFIG_LINELINK_GPS_ENABLE
    modem.setGNSSEventHandler(gnssEventHandler, NULL);
#endif

    /* The modem gives up before the firmware stops waiting, so a response can
     * never arrive after its request was abandoned. */
    const uint16_t maxTimeout = CONFIG_LINELINK_HTTP_TIMEOUT_S - 5;
    const uint16_t connectTimeout = maxTimeout < 30 ? maxTimeout : 30;

    if (!modem.httpConfigProfile(TRANSIT_HTTP_PROFILE, TRANSIT_HTTP_HOST, TRANSIT_HTTP_PORT, 0,
                                 false, "", "", maxTimeout, connectTimeout)) {
        ESP_LOGE(TAG, "Failed to configure the transit HTTP profile");
        if (coldBoot) {
            return false;
        }
        /* After a wake the modem still holds the profile from the last boot. */
    }

    s_gatewayReady = false;
#if CONFIG_LINELINK_GATEWAY_ENABLE
    if (strlen(CONFIG_LINELINK_GATEWAY_HOST) == 0 || strlen(CONFIG_LINELINK_DEVICE_TOKEN) == 0) {
        ESP_LOGW(TAG, "Gateway host or device token not set, telemetry disabled");
    } else if (modem.httpConfigProfile(GATEWAY_HTTP_PROFILE, CONFIG_LINELINK_GATEWAY_HOST,
                                       CONFIG_LINELINK_GATEWAY_PORT,
                                       CONFIG_LINELINK_GATEWAY_TLS_PROFILE, false, "", "",
                                       maxTimeout, connectTimeout)) {
        s_gatewayReady = true;
    } else {
        ESP_LOGW(TAG, "Failed to configure the gateway HTTP profile, telemetry disabled");
    }
#endif

    return true;
}

bool modemGatewayReady()
{
    return s_gatewayReady;
}

bool modemEnsureNetwork(uint32_t* elapsedMs)
{
    int64_t start = esp_timer_get_time();
    /* Right after waking from power saving the modem may briefly report that
     * it is searching; give it a moment before paying for a full attach. With
     * the radio off ("not searching") there is nothing to wait for. */
    bool ok = false;
    for (int i = 0; i < 5 && !ok; ++i) {
        WalterModemNetworkRegState state = modem.getNetworkRegState();
        ok = state == WALTER_MODEM_NETWORK_REG_REGISTERED_HOME ||
             state == WALTER_MODEM_NETWORK_REG_REGISTERED_ROAMING;
        if (ok || state == WALTER_MODEM_NETWORK_REG_NOT_SEARCHING ||
            state == WALTER_MODEM_NETWORK_REG_DENIED) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!ok) {
        ok = lteConnect();
    }
    if (elapsedMs != nullptr) {
        *elapsedMs = elapsedMsSince(start);
    }
    return ok;
}

bool systemTimeValid()
{
    return time(nullptr) >= MIN_VALID_EPOCH;
}

bool modemSyncClock(int attempts)
{
    for (int i = 0; i < attempts; ++i) {
        s_rsp = {};
        if (modem.getClock(&s_rsp) && s_rsp.type == WALTER_MODEM_RSP_DATA_TYPE_CLOCK &&
            s_rsp.data.clock.epochTime >= MIN_VALID_EPOCH) {
            timeval tv = {};
            tv.tv_sec = static_cast<time_t>(s_rsp.data.clock.epochTime);
            if (settimeofday(&tv, nullptr) == 0) {
                return true;
            }
            ESP_LOGE(TAG, "Failed to set the system clock");
            return false;
        }
        if (i + 1 < attempts) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    ESP_LOGW(TAG, "Modem has no valid network time");
    return false;
}

bool modemHttpPost(int profile, const char* path, const char* body, size_t bodyLen,
                   uint32_t timeoutMs, HttpResponse& response)
{
    response = HttpResponse {};

    if (s_rxLock == nullptr || s_events == nullptr || bodyLen > UINT16_MAX || s_needsReset) {
        return false;
    }

    xSemaphoreTake(s_rxLock, portMAX_DELAY);
    xEventGroupClearBits(s_events, EVT_ALL);
    s_req.profile = profile;
    s_req.status = 0;
    s_req.len = 0;
    s_rxBuf[0] = '\0';
    xSemaphoreGive(s_rxLock);

    char contentType[32] = { 0 };
    bool sent = modem.httpSend(profile, path,
                               reinterpret_cast<uint8_t*>(const_cast<char*>(body)),
                               static_cast<uint16_t>(bodyLen), WALTER_MODEM_HTTP_SEND_CMD_POST,
                               WALTER_MODEM_HTTP_POST_PARAM_JSON, contentType,
                               sizeof(contentType));

    EventBits_t bits = 0;
    if (!sent) {
        ESP_LOGE(TAG, "HTTP POST to %s was not accepted by the modem", path);
    } else {
        bits = xEventGroupWaitBits(s_events, EVT_ALL, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeoutMs));
        if ((bits & EVT_ALL) == 0) {
            ESP_LOGE(TAG, "Timed out waiting for the HTTP response from %s", path);
        }
    }

    /* Taking the lock waits for a receive that is in progress, after which
     * the handler treats every further response as a stray. A receive that
     * does not finish means the modem stopped answering. */
    if (xSemaphoreTake(s_rxLock, pdMS_TO_TICKS(RECEIVE_GRACE_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "Modem is stuck receiving a response, it needs a reset");
        s_needsReset = true;
        return false;
    }
    s_req.profile = NO_REQUEST;
    bits = xEventGroupGetBits(s_events);
    bool ok = sent && (bits & EVT_DONE) != 0;
    if (ok) {
        response.status = s_req.status;
        response.body = s_rxBuf;
        response.len = s_req.len;
    }
    xSemaphoreGive(s_rxLock);

    return ok;
}

bool fetchDepartures(const SignConfig& cfg, int nowMinuteOfDay, busArray& array,
                     FetchResult& result)
{
    result = FetchResult {};
    array.clear();

    char body[48];
    int bodyLen = snprintf(body, sizeof(body), "{\"stop\":{\"StopId\":%ld}}",
                           static_cast<long>(cfg.stopId));
    if (bodyLen <= 0 || bodyLen >= static_cast<int>(sizeof(body))) {
        return false;
    }

    int64_t start = esp_timer_get_time();
    HttpResponse response;
    bool received = modemHttpPost(TRANSIT_HTTP_PROFILE, TRANSIT_HTTP_POST_ENDPOINT, body,
                                  static_cast<size_t>(bodyLen),
                                  CONFIG_LINELINK_HTTP_TIMEOUT_S * 1000, response);
    result.ms = elapsedMsSince(start);
    if (!received) {
        return false;
    }

    result.httpStatus = response.status;
    if (response.status != 200) {
        ESP_LOGE(TAG, "Transit site answered HTTP %d", response.status);
        return false;
    }

    std::string_view html(response.body, response.len);
    if (!looksLikeStopPage(html)) {
        ESP_LOGE(TAG, "Transit response (%u bytes) is not a stop page", (unsigned) response.len);
        return false;
    }
    ESP_LOGD(TAG, "Transit response: %s", response.body);

    ParseStats stats = parseDepartures(html, nowMinuteOfDay, array);
    result.rows = stats.rows;
    result.kept = stats.kept;
    ESP_LOGI(TAG, "Stop %ld: %d rows, %d upcoming, %d departed, %d skipped, %d done, "
                  "%d unreadable (%u ms)",
             static_cast<long>(cfg.stopId), stats.rows, stats.kept, stats.departed, stats.skipped,
             stats.done, stats.malformed, (unsigned) result.ms);
    if (stats.rows > 0 && stats.malformed == stats.rows) {
        /* Rows are there but none can be read: the page layout changed.
         * Report a failure rather than an empty sign that looks healthy. */
        ESP_LOGE(TAG, "No departure row could be parsed, the page layout may have changed");
        array.clear();
        return false;
    }
    if (stats.malformed > 0) {
        ESP_LOGW(TAG, "%d of %d departure rows could not be parsed", stats.malformed, stats.rows);
    }
    result.ok = true;
    return true;
}

void modemGetHealth(ModemHealth& health)
{
    health = ModemHealth {};
    health.psmGranted = s_psmGranted;

    s_rsp = {};
    if (modem.getSignalQuality(&s_rsp) &&
        s_rsp.type == WALTER_MODEM_RSP_DATA_TYPE_SIGNAL_QUALITY) {
        int rsrp = s_rsp.data.signalQuality.rsrp;
        int rsrq = s_rsp.data.signalQuality.rsrq;
        /* The modem reports 255 for "not measurable", which the library
         * converts to values above the physical range. */
        if (rsrp <= -44 && rsrq <= -30) {
            health.signalValid = true;
            health.rsrpDbm = rsrp;
            health.rsrqTenthDb = rsrq;
        }
    }

    s_rsp = {};
    if (modem.getVoltage(&s_rsp) && s_rsp.type == WALTER_MODEM_RSP_DATA_TYPE_VOLTAGE) {
        health.supplyMv = s_rsp.data.voltage.voltage;
    }
}

bool modemRadioOff()
{
    if (!modem.setOpState(WALTER_MODEM_OPSTATE_MINIMUM)) {
        ESP_LOGW(TAG, "Could not switch the radio off");
        return false;
    }

    /* Bounded wait for the modem to detach, it is not worth staying awake for. */
    for (int i = 0; i < 20; ++i) {
        if (modem.getNetworkRegState() == WALTER_MODEM_NETWORK_REG_NOT_SEARCHING) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGI(TAG, "Radio off");
    return true;
}

void modemCloseConnections()
{
    /* Without this the modem keeps the TCP connections open until its
     * inactivity timer runs out, which postpones its own sleep. Errors are
     * expected when a connection is already closed. */
    modem.httpClose(TRANSIT_HTTP_PROFILE);
    if (s_gatewayReady) {
        modem.httpClose(GATEWAY_HTTP_PROFILE);
    }
}

void modemForceResetPin()
{
    /* Same sequence as the library's reset(), GPIO only. */
    gpio_num_t pin = static_cast<gpio_num_t>(CONFIG_WALTER_MODEM_PIN_RESET);
    gpio_hold_dis(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 0);
    esp_rom_delay_us(10000);
    gpio_set_level(pin, 1);
    gpio_hold_en(pin);
    /* Needed for the hold to last through deep sleep on this (non-RTC) pin;
     * the library only does this in begin(). */
    gpio_deep_sleep_hold_en();
}

void modemSleep(uint32_t seconds, bool deepSleep)
{
#if CONFIG_LINELINK_FAST_DEEP_SLEEP
    if (deepSleep) {
        esp_deep_sleep(static_cast<uint64_t>(seconds) * 1000000ULL);
    }
#endif
    modem.sleep(seconds, !deepSleep);
}
