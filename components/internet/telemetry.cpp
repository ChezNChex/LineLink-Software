#include "telemetry.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

#include <esp_log.h>
#include <esp_timer.h>
#include <sdkconfig.h>

#include "miniJson.h"
#include "modemSetup.h"

[[maybe_unused]] static constexpr const char* TAG = "telemetry";

#if CONFIG_LINELINK_GATEWAY_ENABLE

/* The gateway accepts device ids of 1 to 32 characters. */
static_assert(sizeof(CONFIG_LINELINK_DEVICE_ID) >= 2 && sizeof(CONFIG_LINELINK_DEVICE_ID) <= 33,
              "LINELINK_DEVICE_ID must be 1 to 32 characters long");

static constexpr const char* TELEMETRY_PATH = "/api/v1/telemetry";
static constexpr const char* LOG_PATH = "/api/v1/log";

/** Kept well below the modem's AT buffer and the gateway's request limit. */
static constexpr size_t BODY_MAX = 1400;

/** Log bytes per upload request; escaping can double their size. */
static constexpr size_t LOG_CHUNK = 600;

static char s_body[BODY_MAX];

namespace {

/** Appends to a fixed buffer and remembers whether everything fitted. */
struct JsonWriter {
    char* buf;
    size_t cap;
    size_t len = 0;
    bool ok = true;

    JsonWriter(char* buffer, size_t capacity) : buf(buffer), cap(capacity) { buf[0] = '\0'; }

    void raw(const char* fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (!ok) {
            return;
        }
        va_list args;
        va_start(args, fmt);
        int n = vsnprintf(buf + len, cap - len, fmt, args);
        va_end(args);
        if (n < 0 || static_cast<size_t>(n) >= cap - len) {
            ok = false;
            buf[len] = '\0';
            return;
        }
        len += static_cast<size_t>(n);
    }

    /**
     * `"key":"escaped value",` The value is cut short if space runs out.
     *
     * @param reserve Bytes to keep free for whatever is written afterwards.
     */
    void str(const char* key, const char* value, size_t reserve = 0)
    {
        raw("\"%s\":\"", key);
        if (!ok) {
            return;
        }
        /* Room for the closing quote, the comma and the terminator. */
        size_t needed = reserve + 3;
        if (cap - len < needed) {
            ok = false;
            return;
        }
        jsonAppendEscaped(buf, cap - needed + 1, len, value != nullptr ? value : "");
        raw("\",");
    }

    void num(const char* key, long value) { raw("\"%s\":%ld,", key, value); }
};

/** The fields every request starts with. */
void writeIdentity(JsonWriter& json)
{
    json.raw("{");
    json.str("id", CONFIG_LINELINK_DEVICE_ID);
    json.str("tok", CONFIG_LINELINK_DEVICE_TOKEN);
}

bool post(const char* path, const JsonWriter& json, HttpResponse& response)
{
    if (!modemGatewayReady()) {
        return false;
    }
    if (!modemHttpPost(GATEWAY_HTTP_PROFILE, path, json.buf, json.len,
                       CONFIG_LINELINK_HTTP_TIMEOUT_S * 1000, response)) {
        ESP_LOGW(TAG, "No answer from the gateway (%s)", path);
        return false;
    }
    if (response.status != 200) {
        ESP_LOGW(TAG, "Gateway answered HTTP %d (%s)", response.status, path);
        return false;
    }
    return true;
}

} // namespace

bool telemetrySend(const TelemetryReport& report, SignConfig& cfg, TelemetryReply& reply)
{
    reply = TelemetryReply {};

    JsonWriter json(s_body, sizeof(s_body));
    writeIdentity(json);
    json.str("fw", CONFIG_LINELINK_FW_VERSION);
    json.num("ts", static_cast<long>(time(nullptr)));
    json.num("boot", static_cast<long>(report.bootCount));
    json.num("wake", static_cast<long>(report.wakeCount));
    json.str("rst", report.resetReason);
    json.num("awake_ms", static_cast<long>(report.awakeMs));
    json.num("last_awake_ms", static_cast<long>(report.lastAwakeMs));
    json.num("sleep_s", static_cast<long>(report.sleepS));
    json.str("sleep_why", report.sleepReason);
    json.num("radio_off", report.radioOff ? 1 : 0);
    json.num("in_service", report.inService ? 1 : 0);
    json.num("fetch_ok", report.fetchOk ? 1 : 0);
    json.num("http", report.httpStatus);
    json.num("fetch_ms", static_cast<long>(report.fetchMs));
    json.num("reg_ms", static_cast<long>(report.registerMs));
    json.num("n", report.departures);
    json.str("route", report.nextRoute);
    json.num("eta", report.nextEta);
    json.num("fails", static_cast<long>(report.failStreak));
    json.num("wdt", static_cast<long>(report.watchdogTrips));
    json.num("missed", static_cast<long>(report.missedReports));
    if (report.signalValid) {
        json.num("rsrp", report.rsrpDbm);
        json.num("rsrq10", report.rsrqTenthDb);
    }
    if (report.supplyMv >= 0) {
        json.num("mv", report.supplyMv);
    }
    json.num("psm", report.psmGranted);
    if (report.sdOk >= 0) {
        json.num("sd_ok", report.sdOk);
    }
    if (report.chgPresent >= 0) {
        json.num("chg", report.chgPresent);
    }
    if (report.chgPresent > 0) {
        json.num("chg_ma", report.chgSetMa);
        json.num("chg_alarm", report.chgAlarm);
        json.num("chg_hold", report.chgHold);
        json.num("chg_rst", static_cast<long>(report.chgResets));
        if (report.chgMeasValid) {
            json.num("vbat", report.vbatMv);
            json.num("ibat", report.ibatMa);
            json.num("vin", report.vinMv);
            json.num("iin", report.iinMa);
            json.num("vsys", report.vsysMv);
            json.num("tdie", report.dieC);
            json.num("chg_st", report.chgState);
            if (report.battTempValid) {
                json.num("tbat", report.battDeciC);
            }
        }
    }
    if (report.gpsValid) {
        json.num("lat", report.gpsLatE6);
        json.num("lon", report.gpsLonE6);
        json.num("gps_acc", static_cast<long>(report.gpsAccuracyM));
        json.num("gps_ts", static_cast<long>(report.gpsFixTime));
        json.num("gps_ttf", static_cast<long>(report.gpsTtfS));
        json.num("gps_sats", report.gpsSats);
    }
    json.num("report_every", static_cast<long>(report.reportEvery));
    json.num("log_drop", static_cast<long>(report.logDropped));
    json.num("heap", static_cast<long>(report.heapMinFree));
    json.num("cfg_v", static_cast<long>(cfg.version));
    json.num("ack", static_cast<long>(report.lastCommandId));
    /* Last and allowed to be cut short, everything above must fit. */
    json.str("ev", report.events, 16);
    json.raw("\"end\":1}");

    if (!json.ok) {
        ESP_LOGE(TAG, "Telemetry report does not fit");
        return false;
    }

    HttpResponse response;
    if (!post(TELEMETRY_PATH, json, response)) {
        return false;
    }

    std::string_view answer(response.body, response.len);

    /* Only act on a complete answer: a cut-off one could carry half a number. */
    size_t last = answer.find_last_not_of(" \r\n\t");
    if (last == std::string_view::npos || answer[last] != '}') {
        ESP_LOGW(TAG, "Gateway answer is incomplete, ignored");
        return true;
    }

    long version = 0;
    if (jsonGetInt(answer, "cfg_v", version) && version >= 0 &&
        static_cast<uint32_t>(version) != cfg.version &&
        answer.find("\"cfg\"") != std::string_view::npos) {
        /* The gateway only includes "cfg" when the versions differ. */
        applyConfigJson(cfg, answer);
        cfg.version = static_cast<uint32_t>(version);
        reply.configChanged = true;
        ESP_LOGI(TAG, "Configuration version %ld applied", version);
    }

    long commandId = 0;
    char command[sizeof(reply.command)];
    if (jsonGetInt(answer, "cmd_id", commandId) && commandId > 0 &&
        static_cast<uint32_t>(commandId) != report.lastCommandId &&
        jsonGetString(answer, "cmd", command, sizeof(command)) && command[0] != '\0') {
        strlcpy(reply.command, command, sizeof(reply.command));
        reply.commandId = static_cast<uint32_t>(commandId);
        ESP_LOGI(TAG, "Command %ld received: %s", commandId, reply.command);
    }

    return true;
}

size_t telemetryUploadLog(const char* text, size_t len, uint32_t commandId, uint32_t maxMs)
{
    size_t sent = 0;
    int64_t start = esp_timer_get_time();

    while (sent < len && (esp_timer_get_time() - start) / 1000 < static_cast<int64_t>(maxMs)) {
        size_t chunk = len - sent;
        if (chunk > LOG_CHUNK) {
            chunk = LOG_CHUNK;
        }

        JsonWriter json(s_body, sizeof(s_body));
        writeIdentity(json);
        json.num("cmd_id", static_cast<long>(commandId));
        json.num("off", static_cast<long>(sent));
        json.raw("\"text\":\"");
        if (!json.ok) {
            break;
        }
        /* Leave room for the closing `"}`. */
        size_t used = jsonAppendEscaped(s_body, sizeof(s_body) - 2, json.len,
                                        std::string_view(text + sent, chunk));
        json.raw("\"}");
        if (!json.ok || used == 0) {
            break;
        }

        HttpResponse response;
        if (!post(LOG_PATH, json, response)) {
            break;
        }
        sent += used;
    }

    ESP_LOGI(TAG, "Uploaded %u of %u log bytes", (unsigned) sent, (unsigned) len);
    return sent;
}

#else /* !CONFIG_LINELINK_GATEWAY_ENABLE */

bool telemetrySend(const TelemetryReport& report, SignConfig& cfg, TelemetryReply& reply)
{
    (void) report;
    (void) cfg;
    reply = TelemetryReply {};
    return false;
}

size_t telemetryUploadLog(const char* text, size_t len, uint32_t commandId, uint32_t maxMs)
{
    (void) text;
    (void) len;
    (void) commandId;
    (void) maxMs;
    return 0;
}

#endif
