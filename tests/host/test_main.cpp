/**
 * Host unit tests for the hardware independent code in components/data.
 * Build and run with tests/host/run.sh, no ESP-IDF needed.
 */
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "busEntry.h"
#include "chargerMath.h"
#include "departureParser.h"
#include "miniJson.h"
#include "schedule.h"
#include "signConfig.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(cond)) {                                                             \
            ++g_failures;                                                          \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
        }                                                                          \
    } while (0)

#define CHECK_EQ(a, b)                                                             \
    do {                                                                           \
        ++g_checks;                                                                \
        long long va = static_cast<long long>(a);                                  \
        long long vb = static_cast<long long>(b);                                  \
        if (va != vb) {                                                            \
            ++g_failures;                                                          \
            std::printf("FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        va, vb);                                                   \
        }                                                                          \
    } while (0)

static std::string readFile(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static LocalTime at(int wday, int hour, int minute, int second = 0)
{
    LocalTime t;
    t.valid = true;
    t.wday = wday;
    t.minuteOfDay = hour * 60 + minute;
    t.second = second;
    return t;
}

static void testClockTime()
{
    int m = -1;
    CHECK(parseClockTime("12:53 PM", m));
    CHECK_EQ(m, 12 * 60 + 53);
    CHECK(parseClockTime("12:05 AM", m));
    CHECK_EQ(m, 5);
    CHECK(parseClockTime("1:21 PM", m));
    CHECK_EQ(m, 13 * 60 + 21);
    CHECK(parseClockTime("\r\n\t 9:07 am \r\n", m));
    CHECK_EQ(m, 9 * 60 + 7);
    CHECK(parseClockTime("11:59 PM", m));
    CHECK_EQ(m, 1439);
    CHECK(parseClockTime("12:51:19 PM", m));
    CHECK_EQ(m, 12 * 60 + 51);

    CHECK(!parseClockTime("", m));
    CHECK(!parseClockTime("Done", m));
    CHECK(!parseClockTime("13:00 PM", m));
    CHECK(!parseClockTime("0:30 AM", m));
    CHECK(!parseClockTime("1:60 PM", m));
    CHECK(!parseClockTime("1:5 PM", m));
    CHECK(!parseClockTime("1:21", m));
    CHECK(!parseClockTime("1:21 XM", m));
    CHECK(!parseClockTime("1:21 PMs", m));
    CHECK(!parseClockTime(":21 PM", m));
}

static void testEta()
{
    CHECK_EQ(etaMinutes(13 * 60, 12 * 60 + 45), 15);
    CHECK_EQ(etaMinutes(12 * 60, 12 * 60), 0);
    CHECK_EQ(etaMinutes(12 * 60, 12 * 60 + 3), -3);
    /* 23:50 now, bus at 00:10 tomorrow. */
    CHECK_EQ(etaMinutes(10, 23 * 60 + 50), 20);
    /* 00:05 now, bus left at 23:58. */
    CHECK_EQ(etaMinutes(23 * 60 + 58, 5), -7);
}

static void testParseFixture(const std::string& dir)
{
    std::string html = readFile(dir + "/stop411.html");
    CHECK(html.size() > 1000);
    CHECK(looksLikeStopPage(html));

    busArray buses;
    /* The fixture was captured at 12:44 PM. */
    ParseStats stats = parseDepartures(html, 12 * 60 + 44, buses);
    CHECK_EQ(stats.rows, 9);
    CHECK_EQ(stats.malformed, 0);
    CHECK_EQ(stats.departed, 0);
    CHECK_EQ(stats.kept, 9);
    CHECK_EQ(buses.size(), 9);
    /* Soonest first: 12:47 PM, then route 21 at 12:53 PM. */
    CHECK_EQ(buses.getETA(0), 3);
    CHECK(buses.getRoute(1) == "21");
    CHECK_EQ(buses.getETA(1), 9);

    buses.sort();
    for (int i = 1; i < buses.size(); ++i) {
        CHECK(buses.getETA(i - 1) <= buses.getETA(i));
    }

    /* At 1:00 PM the 12:53 and 12:47 buses have departed and must be dropped. */
    stats = parseDepartures(html, 13 * 60, buses);
    CHECK_EQ(stats.rows, 9);
    CHECK_EQ(stats.departed, 2);
    CHECK_EQ(buses.size(), 7);
    CHECK_EQ(buses.getETA(0), 10); /* 1:10 PM */

    /* maxEntries is honoured. */
    stats = parseDepartures(html, 12 * 60 + 44, buses, 3);
    CHECK_EQ(buses.size(), 3);
    CHECK_EQ(stats.kept, 3);
    CHECK_EQ(buses.getETA(0), 3); /* The cap keeps the soonest. */
    CHECK_EQ(buses.getETA(2), 26);

    /* A response cut short anywhere is not a complete page. */
    for (size_t cut : { size_t(0), size_t(300), size_t(600), size_t(6000), html.size() - 200 }) {
        CHECK(!looksLikeStopPage(std::string_view(html).substr(0, cut)));
    }
}

static void testParseEdgeCases()
{
    busArray buses;
    buses.setEntry("stale", 1);

    ParseStats stats = parseDepartures("", 0, buses);
    CHECK_EQ(stats.rows, 0);
    CHECK_EQ(buses.size(), 0); /* Stale entries never survive a parse. */
    CHECK(!looksLikeStopPage(""));
    CHECK(!looksLikeStopPage("<html><body>502 Bad Gateway</body></html>"));

    /* Out of range accessors. */
    CHECK(buses.getRoute(0) == "N/A");
    CHECK_EQ(buses.getETA(0), -1);
    CHECK_EQ(buses.getETA(-1), -1);

    /* Truncated in the middle of a row: no crash, row counted as malformed. */
    const char* truncated = "<div class=\"route-abbr\" style=\"x\">\r\n\t21\r\n</div>"
                            "<div class=\"edt-cell late\">\r\n12:5";
    stats = parseDepartures(truncated, 12 * 60, buses);
    CHECK_EQ(stats.rows, 1);
    CHECK_EQ(stats.malformed, 1);
    CHECK_EQ(buses.size(), 0);

    /* A row without a time must not steal the time of the following row. */
    const char* mixed = "<div class=\"route-abbr\">11</div><div class=\"status-cell\">x</div>"
                        "<div class=\"route-abbr\">22</div>"
                        "<div class=\"edt-cell ontime\"> 1:00 PM </div>"
                        "<div class=\"route-abbr\">33</div><div class=\"edt-cell\">Done</div>"
                        "<div class=\"route-abbr\">44</div>";
    stats = parseDepartures(mixed, 12 * 60 + 30, buses);
    CHECK_EQ(stats.rows, 4);
    CHECK_EQ(stats.malformed, 3);
    CHECK_EQ(buses.size(), 1);
    CHECK(buses.getRoute(0) == "22");
    CHECK_EQ(buses.getETA(0), 30);

    /* Skipped (detour) and finished trips are not upcoming buses. */
    const char* statuses =
        "<div class=\"route-abbr\">23</div><div class=\"edt-cell\">1:00 PM</div>"
        "<div class=\"status-cell stopskipped\">Skipped</div>"
        "<div class=\"route-abbr\">24</div><div class=\"edt-cell\">\r\n</div>"
        "<div class=\"status-cell\"></div>"
        "<div class=\"route-abbr\">25</div><div class=\"edt-cell late\">1:05 PM</div>"
        "<div class=\"status-cell late\">Late</div>";
    stats = parseDepartures(statuses, 12 * 60 + 30, buses);
    CHECK_EQ(stats.rows, 3);
    CHECK_EQ(stats.skipped, 1);
    CHECK_EQ(stats.done, 1);
    CHECK_EQ(stats.malformed, 0);
    CHECK_EQ(buses.size(), 1);
    CHECK(buses.getRoute(0) == "25");

    /* The cap must not drop the soonest bus when it is listed last. */
    std::string many;
    for (int i = 0; i < 20; ++i) {
        many += "<div class=\"route-abbr\">21</div><div class=\"edt-cell\">" +
                std::to_string(1 + i / 4) + ":" + (i % 4 == 0 ? "00" : std::to_string(15 * (i % 4))) +
                " PM</div>";
    }
    many += "<div class=\"route-abbr\">22</div><div class=\"edt-cell\">12:32 PM</div>";
    stats = parseDepartures(many, 12 * 60 + 30, buses);
    CHECK_EQ(buses.size(), 16);
    CHECK(buses.getRoute(0) == "22");
    CHECK_EQ(buses.getETA(0), 2);

    /* Route text must be plain printable text. */
    stats = parseDepartures("<div class=\"route-abbr\">>21</div><div class=\"edt-cell\">1:00 PM</div>",
                            12 * 60, buses);
    CHECK_EQ(stats.malformed, 1);
    CHECK_EQ(etaMinutes(0, 720), -720);
    CHECK_EQ(etaMinutes(720, 0), 720);

    /* Marker at the very end. */
    stats = parseDepartures("class=\"route-abbr", 0, buses);
    CHECK_EQ(stats.rows, 1);
    CHECK_EQ(stats.malformed, 1);
}

static void testSchedule()
{
    SignConfig cfg;

    /* Wednesday midday is in service, 03:59 and 23:00 are not. */
    CHECK(inService(cfg, at(3, 12, 0)));
    CHECK(inService(cfg, at(3, 4, 0)));
    CHECK(!inService(cfg, at(3, 3, 59)));
    CHECK(inService(cfg, at(3, 22, 59)));
    CHECK(!inService(cfg, at(3, 23, 0)));
    /* Sunday is off all day. */
    CHECK(!inService(cfg, at(0, 12, 0)));

    CHECK_EQ(secondsUntilService(cfg, at(3, 12, 0)), 0);
    CHECK_EQ(secondsUntilService(cfg, at(3, 3, 0)), 3600);
    CHECK_EQ(secondsUntilService(cfg, at(3, 3, 59, 30)), 30);
    CHECK_EQ(secondsUntilService(cfg, at(3, 23, 0)), 5 * 3600);
    /* Saturday 23:00 skips Sunday: 1 h + 24 h + 4 h. */
    CHECK_EQ(secondsUntilService(cfg, at(6, 23, 0)), 29 * 3600);
    /* Sunday noon: 12 h + 4 h. */
    CHECK_EQ(secondsUntilService(cfg, at(0, 12, 0)), 16 * 3600);

    /* Interval tiers match the original firmware. */
    SleepPlan p = planSleep(cfg, at(3, 12, 0), true, 20, 0);
    CHECK_EQ(p.seconds, 600);
    CHECK(!p.radioOff);
    p = planSleep(cfg, at(3, 12, 0), true, 15, 0);
    CHECK_EQ(p.seconds, 600);
    p = planSleep(cfg, at(3, 12, 0), true, 14, 0);
    CHECK_EQ(p.seconds, 180);
    p = planSleep(cfg, at(3, 12, 0), true, 10, 0);
    CHECK_EQ(p.seconds, 180);
    p = planSleep(cfg, at(3, 12, 0), true, 9, 0);
    CHECK_EQ(p.seconds, 120);
    p = planSleep(cfg, at(3, 12, 0), true, 0, 0);
    CHECK_EQ(p.seconds, 120);

    /* No departures listed must not reboot, it polls slowly. */
    p = planSleep(cfg, at(3, 12, 0), true, -1, 0);
    CHECK_EQ(p.seconds, 600);
    CHECK(std::strcmp(p.reason, "no-departures") == 0);

    /* Failures back off and never exceed the cap. */
    CHECK_EQ(backoffSeconds(0), 60);
    CHECK_EQ(backoffSeconds(1), 60);
    CHECK_EQ(backoffSeconds(2), 120);
    CHECK_EQ(backoffSeconds(5), 900);
    CHECK_EQ(backoffSeconds(1000000), 900);
    p = planSleep(cfg, at(3, 12, 0), false, -1, 3);
    CHECK_EQ(p.seconds, 240);
    CHECK(std::strcmp(p.reason, "retry") == 0);

    /* Off hours: sleep to the start of service, capped by the check-in. */
    p = planSleep(cfg, at(3, 23, 30), false, -1, 0);
    CHECK_EQ(p.seconds, 4 * 3600 + 1800 + 30);
    CHECK(p.radioOff);
    p = planSleep(cfg, at(0, 6, 0), false, -1, 0);
    CHECK_EQ(p.seconds, 21600);
    CHECK(p.radioOff);
    /* Just before service a short sleep keeps the radio registered. */
    p = planSleep(cfg, at(3, 3, 50), false, -1, 0);
    CHECK_EQ(p.seconds, 630);
    CHECK(!p.radioOff);

    /* Failed cycles: back off during service, wait for service otherwise. */
    CHECK_EQ(failureSleepSeconds(cfg, at(3, 12, 0), 1), 60);
    CHECK_EQ(failureSleepSeconds(cfg, at(3, 12, 0), 5), 900);
    CHECK_EQ(failureSleepSeconds(cfg, at(3, 12, 0), 6), 1800);
    CHECK_EQ(failureSleepSeconds(cfg, at(3, 12, 0), 8), 3600);
    CHECK_EQ(failureSleepSeconds(cfg, at(3, 12, 0), 4000000000u), 3600);
    CHECK_EQ(failureSleepSeconds(cfg, at(3, 23, 30), 1), 4 * 3600 + 1800 + 30);
    CHECK_EQ(failureSleepSeconds(cfg, at(0, 6, 0), 3), 21600);
    LocalTime noClock;
    CHECK_EQ(failureSleepSeconds(cfg, noClock, 2), 120);

    /* Unknown time. */
    LocalTime unknown;
    p = planSleep(cfg, unknown, true, 5, 1);
    CHECK_EQ(p.seconds, 60);
    CHECK(std::strcmp(p.reason, "no-clock") == 0);

    /* Always on. */
    SignConfig always = cfg;
    always.svcStartMin = 0;
    always.svcEndMin = 0;
    always.sundayOff = 0;
    CHECK(inService(always, at(0, 2, 0)));
    CHECK_EQ(secondsUntilService(always, at(0, 2, 0)), 0);
    /* Around the clock except Sunday: service resumes at midnight. */
    SignConfig sixDays = cfg;
    sixDays.svcStartMin = 720;
    sixDays.svcEndMin = 720;
    CHECK(!inService(sixDays, at(0, 23, 0)));
    CHECK_EQ(secondsUntilService(sixDays, at(0, 23, 0)), 3600);

    /* Window wrapping past midnight: 05:00 to 01:00. */
    SignConfig wrap = cfg;
    wrap.svcStartMin = 300;
    wrap.svcEndMin = 60;
    CHECK(inService(wrap, at(3, 23, 30)));
    CHECK(inService(wrap, at(3, 0, 30)));
    CHECK(!inService(wrap, at(3, 2, 0)));
    /* Monday 00:30 belongs to Sunday's service, which is off. */
    CHECK(!inService(wrap, at(1, 0, 30)));
    /* Sunday 00:30 belongs to Saturday's service. */
    CHECK(inService(wrap, at(0, 0, 30)));
    CHECK_EQ(secondsUntilService(wrap, at(3, 2, 0)), 3 * 3600);
    CHECK_EQ(secondsUntilService(wrap, at(1, 0, 30)), 4 * 3600 + 1800);
}

static void testConfig()
{
    SignConfig cfg;
    SignConfig defaults;
    sanitizeConfig(cfg);
    CHECK(configEquals(cfg, defaults)); /* Defaults are already sane. */

    const char* json = "{\"ok\":1,\"cfg_v\":7,\"cfg\":{\"stop_id\":1234,\"poll_near_s\":60,"
                       "\"poll_far_s\": 900 ,\"sunday_off\":0,\"log_level\":4}}";
    CHECK(applyConfigJson(cfg, json));
    CHECK_EQ(cfg.stopId, 1234);
    CHECK_EQ(cfg.pollNearS, 60);
    CHECK_EQ(cfg.pollMidS, 180);
    CHECK_EQ(cfg.pollFarS, 900);
    CHECK_EQ(cfg.sundayOff, 0);
    CHECK_EQ(cfg.logLevel, 4);
    CHECK(!applyConfigJson(cfg, json)); /* Applying twice changes nothing. */

    /* A real gateway answer (captured from server/gateway). */
    SignConfig live;
    const char* answer =
        "{\"ok\": 1, \"cfg_v\": 1, \"cfg\": {\"stop_id\": 411, \"poll_near_s\": 120, "
        "\"poll_mid_s\": 180, \"poll_far_s\": 900, \"eta_near_min\": 10, \"eta_far_min\": 15, "
        "\"svc_start_min\": 240, \"svc_end_min\": 1380, \"sunday_off\": 1, "
        "\"offhours_checkin_s\": 21600, \"radio_off_s\": 1800, \"report_every\": 1, "
        "\"log_level\": 3}, \"cmd\": \"logs\", \"cmd_id\": 1}";
    long number = 0;
    char word[16];
    CHECK(jsonGetInt(answer, "cfg_v", number));
    CHECK_EQ(number, 1);
    CHECK(jsonGetInt(answer, "cmd_id", number));
    CHECK_EQ(number, 1);
    CHECK(jsonGetString(answer, "cmd", word, sizeof(word)));
    CHECK(std::strcmp(word, "logs") == 0);
    CHECK(applyConfigJson(live, answer));
    CHECK_EQ(live.pollFarS, 900);
    CHECK_EQ(live.pollNearS, 120);

    /* Hostile values are clamped. */
    SignConfig bad;
    CHECK(applyConfigJson(bad, "{\"poll_near_s\":0,\"poll_far_s\":99999999,\"stop_id\":-5,"
                               "\"eta_near_min\":50,\"eta_far_min\":5,\"report_every\":0,"
                               "\"offhours_checkin_s\":1,\"svc_start_min\":5000,"
                               "\"log_level\":0,\"radio_off_s\":0}"));
    CHECK_EQ(bad.pollNearS, 30);
    CHECK_EQ(bad.pollFarS, 7200);
    CHECK_EQ(bad.stopId, 1);
    CHECK_EQ(bad.etaNearMin, 50);
    CHECK_EQ(bad.etaFarMin, 50);
    CHECK_EQ(bad.reportEvery, 1);
    CHECK_EQ(bad.offhoursCheckinS, 300);
    CHECK_EQ(bad.svcStartMin, 1439);
    CHECK_EQ(bad.logLevel, 1);
    CHECK_EQ(bad.radioOffS, 300);

    /* Clamping must not turn a bad window into "always in service". */
    SignConfig window;
    applyConfigJson(window, "{\"svc_start_min\":1439,\"svc_end_min\":1440}");
    CHECK_EQ(window.svcStartMin, 240);
    CHECK_EQ(window.svcEndMin, 1380);
    CHECK(applyConfigJson(window, "{\"svc_start_min\":0,\"svc_end_min\":0}"));
    CHECK_EQ(window.svcEndMin, 0);

    /* Garbage does not change anything. */
    SignConfig keep;
    CHECK(!applyConfigJson(keep, "not json at all"));
    CHECK(!applyConfigJson(keep, "{\"stop_id\":\"abc\",\"poll_near_s\":1.5}"));
    CHECK(configEquals(keep, defaults));
}

static void testJson()
{
    long v = 0;
    CHECK(jsonGetInt("{\"a\":1,\"b\": -42}", "b", v));
    CHECK_EQ(v, -42);
    CHECK(jsonGetInt("{\"cmd_id\":17}", "cmd_id", v));
    CHECK_EQ(v, 17);
    CHECK(!jsonGetInt("{\"cmd_id\":17}", "cmd", v));
    CHECK(!jsonGetInt("{\"a\":\"x\"}", "a", v));
    CHECK(!jsonGetInt("{\"a\":}", "a", v));
    CHECK(!jsonGetInt("{\"a\":12345678901234567890}", "a", v));
    CHECK(!jsonGetInt("{\"a\"", "a", v));
    CHECK(!jsonGetInt("", "a", v));
    /* Trailing garbage and numbers cut off at the end of the text. */
    CHECK(!jsonGetInt("{\"a\":12abc}", "a", v));
    CHECK(!jsonGetInt("{\"a\":0x10}", "a", v));
    CHECK(!jsonGetInt("{\"a\":7", "a", v));
    CHECK(!jsonGetInt("{\"a\":1.5}", "a", v));
    CHECK(jsonGetInt("{\"a\":7 }", "a", v));
    CHECK(jsonGetInt("{\"a\":999999999}", "a", v));
    CHECK_EQ(v, 999999999);
    CHECK(!jsonGetInt("{\"a\":1000000000}", "a", v));
    /* A string value equal to a key name is not the key. */
    CHECK(jsonGetInt("{\"x\":\"a\",\"a\":5}", "a", v));
    CHECK_EQ(v, 5);

    char buf[16];
    CHECK(jsonGetString("{\"cmd\":\"reboot\",\"cmd_id\":3}", "cmd", buf, sizeof(buf)));
    CHECK(std::strcmp(buf, "reboot") == 0);
    CHECK(jsonGetString("{\"cmd\" : \"a\\\"b\\n\"}", "cmd", buf, sizeof(buf)));
    CHECK(std::strcmp(buf, "a\"b\n") == 0);
    CHECK(!jsonGetString("{\"cmd\":5}", "cmd", buf, sizeof(buf)));
    CHECK(!jsonGetString("{\"cmd\":\"unterminated", "cmd", buf, sizeof(buf)));
    CHECK(!jsonGetString("{\"cmd\":\"this value is far too long\"}", "cmd", buf, sizeof(buf)));
    CHECK_EQ(buf[0], '\0');

    char out[16];
    size_t len = 0;
    out[0] = '\0';
    size_t used = jsonAppendEscaped(out, sizeof(out), len, "a\"b\\c\n\x01");
    CHECK_EQ(used, 7);
    CHECK(std::strcmp(out, "a\\\"b\\\\c\\n?") == 0);
    CHECK_EQ(len, std::strlen(out));

    /* Never overruns and never splits an escape sequence. */
    char tiny[6];
    len = 0;
    tiny[0] = '\0';
    used = jsonAppendEscaped(tiny, sizeof(tiny), len, "ab\"\"\"\"");
    CHECK_EQ(used, 3);
    CHECK(std::strcmp(tiny, "ab\\\"") == 0);
    CHECK_EQ(len, 4);
}

static void testCharger()
{
    using namespace ltc4015;
    const uint32_t R = 4000; /* 4 mOhm, as on the walter-link board */

    /* One step is 250 mA; values from the bring-up sketch. */
    CHECK_EQ(ichargeCode(1000, R), 3);
    CHECK_EQ(ichargeMa(3, R), 1000);
    CHECK_EQ(ichargeCode(250, R), 0);
    CHECK_EQ(ichargeCode(2500, R), 9);
    CHECK_EQ(ichargeCode(0, R), 0);
    CHECK_EQ(ichargeCode(-5, R), 0);
    CHECK_EQ(ichargeCode(1000000, R), 31);
    CHECK_EQ(ichargeMa(31, R), 8000); /* the chip's power-on default */
    CHECK_EQ(ichargeMa(0xFFFF, R), 8000);
    CHECK_EQ(ichargeMa(3, 0), 0);
    for (int ma = CHARGE_MIN_MA; ma <= CHARGE_MAX_MA; ma += 50) {
        /* The chip never gets more than half a step above what was asked. */
        CHECK(ichargeMa(ichargeCode(ma, R), R) <= ma + 125);
    }

    /* 100 mA across 4 mOhm = 400 uV = 273 counts of 1.46487 uV. */
    CHECK_EQ(cOverXCode(100, R), 273);
    CHECK_EQ(senseMa(273, R), 100);
    CHECK_EQ(senseMa(-273, R), -100);
    CHECK_EQ(senseMa(1000, 0), 0);

    CHECK_EQ(cellMv(21845, false), 4200); /* 21845 * 192.264 uV */
    CHECK_EQ(inputMv(7282), 12001);
    CHECK_EQ(dieDeciC(12010), 0);
    CHECK_EQ(dieDeciC(12010 + 1140), 250);

    NtcParams ntc;
    int32_t t = -999;
    CHECK(ntcDeciC(21845 / 2, ntc, t) == NtcState::Ok); /* Rntc = Rbias = R25 */
    CHECK(t >= 249 && t <= 251);
    CHECK(ntcDeciC(21800, ntc, t) == NtcState::Open);
    CHECK(ntcDeciC(100, ntc, t) == NtcState::Shorted);
    int32_t hot = 0, cold = 0;
    CHECK(ntcDeciC(6000, ntc, hot) == NtcState::Ok);
    CHECK(ntcDeciC(16000, ntc, cold) == NtcState::Ok);
    CHECK(hot > 400 && cold < 50);

    SafetyInput ok;
    ok.cellMv = 4200;
    ok.ibatMa = 1000;
    ok.setMa = 1000;
    ok.tempValid = true;
    ok.battDeciC = 250;
    CHECK(safetyTrip(ok) == Trip::None);
    SafetyInput in = ok;
    in.cellMv = 4251;
    CHECK(safetyTrip(in) == Trip::Overvoltage);
    in = ok;
    in.ibatMa = 1401; /* above 1.3 x setting + 100 mA */
    CHECK(safetyTrip(in) == Trip::Overcurrent);
    in.ibatMa = 1400;
    CHECK(safetyTrip(in) == Trip::None);
    in.fixedChem = true;
    in.ibatMa = 1900;
    CHECK(safetyTrip(in) == Trip::None);
    in.ibatMa = 2001;
    CHECK(safetyTrip(in) == Trip::Overcurrent);
    in = ok;
    in.ibatMa = -3000; /* discharging is never an overcurrent */
    CHECK(safetyTrip(in) == Trip::None);
    in = ok;
    in.battDeciC = 451;
    CHECK(safetyTrip(in) == Trip::Hot);
    in.battDeciC = -1;
    CHECK(safetyTrip(in) == Trip::Cold);
    in.tempValid = false; /* open thermistor: the chip's own NTC handling applies */
    CHECK(safetyTrip(in) == Trip::None);

    CHECK(std::strcmp(chargerStateName(0), "idle") == 0);
    CHECK(std::strcmp(chargerStateName(1u << 6), "charging") == 0);
    CHECK(std::strcmp(chargerStateName((1u << 6) | (1u << 8)), "suspended") == 0);
    CHECK(std::strcmp(chargerStateName((1u << 8) | (1u << 1)), "battery-missing") == 0);
    CHECK(std::strcmp(tripName(Trip::Manual), "manual") == 0);
    CHECK(chemistryIsLeadAcid(7) && !chemistryIsLeadAcid(0));

    /* Low battery: below 3.4 V shuts down, stays down until 3.6 V. */
    BatteryReading batt;
    batt.valid = true;
    batt.cellMv = 3401;
    CHECK(!batteryLow(false, batt, 3400, 3600));
    batt.cellMv = 3399;
    CHECK(batteryLow(false, batt, 3400, 3600));
    batt.cellMv = 3599;
    CHECK(batteryLow(true, batt, 3400, 3600));
    CHECK(!batteryLow(false, batt, 3400, 3600));
    batt.cellMv = 3600;
    CHECK(!batteryLow(true, batt, 3400, 3600));
    /* No reading: the state is kept. */
    batt.valid = false;
    batt.cellMv = 0;
    CHECK(batteryLow(true, batt, 3400, 3600));
    CHECK(!batteryLow(false, batt, 3400, 3600));
    /* No battery fitted is not a low battery. */
    batt.valid = true;
    batt.cellMv = 150;
    CHECK(!batteryLow(true, batt, 3400, 3600));
    batt.cellMv = 3200;
    batt.chargerState = 1u << 1;
    CHECK(!batteryLow(true, batt, 3400, 3600));

    SignConfig power;
    CHECK_EQ(power.battLowMv, BATT_LOW_DEFAULT_MV);
    CHECK_EQ(power.battOkMv, BATT_OK_DEFAULT_MV);
    CHECK(applyConfigJson(power, "{\"batt_low_mv\":3700,\"batt_ok_mv\":3500}"));
    CHECK_EQ(power.battLowMv, 3700);
    CHECK_EQ(power.battOkMv, 3800); /* kept 100 mV above the shutdown threshold */
    CHECK(applyConfigJson(power, "{\"batt_low_mv\":1000,\"batt_ok_mv\":9000}"));
    CHECK_EQ(power.battLowMv, BATT_LOW_MIN_MV);
    CHECK_EQ(power.battOkMv, BATT_OK_MAX_MV);

    /* The remote setting is clamped to the allowed range. */
    SignConfig cfg;
    CHECK_EQ(cfg.chargeMa, 1000);
    CHECK(applyConfigJson(cfg, "{\"charge_ma\":8000}"));
    CHECK_EQ(cfg.chargeMa, CHARGE_MAX_MA);
    CHECK(applyConfigJson(cfg, "{\"charge_ma\":0}"));
    CHECK_EQ(cfg.chargeMa, CHARGE_MIN_MA);
}

static void testGps()
{
    const int64_t H = 3600;
    const int64_t now = 1800000000;
    CHECK(!gpsFixDue(now, 0, 0, true));                  /* off */
    CHECK(!gpsFixDue(now, now - 23 * H, 24, true));      /* not due yet */
    CHECK(gpsFixDue(now, now - 24 * H, 24, true));       /* due, long sleep ahead */
    CHECK(!gpsFixDue(now, now - 24 * H, 24, false));     /* due, waits for a long sleep */
    CHECK(!gpsFixDue(now, now - 29 * H, 24, false));
    CHECK(gpsFixDue(now, now - 30 * H, 24, false));      /* waited long enough */
    CHECK(gpsFixDue(now, now - 1 * H, 1, true));

    SignConfig cfg;
    CHECK_EQ(cfg.gpsEveryH, 0); /* GPS is off unless switched on remotely */
    CHECK(applyConfigJson(cfg, "{\"gps_every_h\":24}"));
    CHECK_EQ(cfg.gpsEveryH, 24);
    CHECK(applyConfigJson(cfg, "{\"gps_every_h\":9999}"));
    CHECK_EQ(cfg.gpsEveryH, 168);
    CHECK(applyConfigJson(cfg, "{\"gps_every_h\":-3}"));
    CHECK_EQ(cfg.gpsEveryH, 0);
}

int main(int argc, char** argv)
{
    std::string fixtures = argc > 1 ? argv[1] : "fixtures";

    testClockTime();
    testEta();
    testParseFixture(fixtures);
    testParseEdgeCases();
    testSchedule();
    testConfig();
    testJson();
    testCharger();
    testGps();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
