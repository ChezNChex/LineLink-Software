// powerLog.cpp - LTC4015 battery charger on the walter-link board.
// See powerLog.h for what this does. Built from the charger bring-up test
// (rev5, 2026-11-12); the serial-monitor commands, the rise-time test and the
// fixed-chemistry bench override were removed for field use.
//
// REQUIRES the Li-ion PROGRAMMABLE jumpers: CHEM1 = L, CHEM0 = L. In the fixed
// chemistries the LTC4015 treats its charger setting registers (0x1A-0x2E) as
// read-only, so the charge current cannot be lowered from 8 A. If the jumpers
// are wrong the charger is held suspended and the log says why.
//
// Wiring (traced from walter-link.kicad_sch / battery_charger.kicad_sch):
//   Walter IO1  -> I2C_BUSPOW -> LTC4015 DVCC + pull-ups R1/R2 (45.3k)
//   Walter IO2  -> I2C_SDA,  Walter IO42 -> I2C_SCL
//   RSNSB = R14 = 4 mOhm, RSNSI = R13 = 3 mOhm.
//
// Safety layers, in order of independence from this firmware:
//   1. The LTC4015 itself pauses charging when the thermistor is outside
//      JEITA_T1..T6 (region 1 or 7). JEITA_T1 is set to COLD_STOP_C here; if the
//      chip resets it falls back to its default of about 0 C. An open thermistor
//      reads as very cold, a shorted one as very hot: both pause charging.
//   2. suspend_charger, set by this firmware, stays set in the chip while the
//      ESP32 sleeps. It is set when the temperature is outside the window (with
//      hysteresis), when there is no valid reading, when the settings cannot be
//      applied, and on a voltage/current alarm.
//   3. Voltage and current alarms latch until the next reboot.
// Everything written lives in the chip's RAM and resets when it loses power;
// powerLog() re-applies it within a minute.

#include "powerLog.h"

#include <Arduino.h>
#include <math.h>
#include <stdarg.h>
#include <string>
#include <time.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"

static const char* TAG = "POWER";

// ---- Safe charge settings ---------------------------------------------------------
static const int   EXPECTED_CELLS  = 1;       // anything else is a jumper error: hold suspended
static const float CHARGE_A        = 1.00f;   // JEITA regions 3, 4 (10..45 C); 0.2C for a 5000 mAh cell
static const float CHARGE_COOL_A   = 0.50f;   // region 2 (COLD_STOP_C..10 C): half current when cool
static const float CHARGE_WARM_A   = 0.50f;   // regions 5, 6 (45..60 C); firmware suspends above HOT_STOP_C anyway
static const float VCHARGE_V       = 4.10f;   // per cell, regions 2..4 (cell max is 4.20 V; 4.10 V for margin and life)
static const float VCHARGE_WARM_V  = 4.00f;   // per cell, regions 5, 6
static const float TERM_FRACTION   = 0.10f;   // C/x termination at 10 % of the charge current
static const uint16_t MAX_CV_TIME_S = 14400;  // charging ends after 4 h at full voltage even if the current never drops (chip default)

// ---- Temperature window (board thermistor) ------------------------------------------
// The thermistor is on the board, not on the cell, and the charger warms the
// board while charging, so the cold limit has a margin above 0 C.
static const float COLD_STOP_C     = 5.0f;    // charging stops below this (firmware and chip JEITA_T1)
static const float COLD_RESUME_C   = 10.0f;   // and resumes only at or above this (the cell warms slower than the board)
static const float HOT_STOP_C      = 45.0f;   // charging stops above this
static const float HOT_RESUME_C    = 40.0f;   // and resumes only at or below this
static const int   RESUME_CONFIRM_LOGS = 15;  // charging resumes only after this many in-window readings in a row (minutes)

// ---- Electrical limits (latched until reboot) ----------------------------------------
static const float SAFE_VBAT_MAX_V = 4.25f;   // per cell
static const float IBAT_TRIP_A     = CHARGE_A * 1.3f + 0.1f;
static const int   ALARM_CONFIRM_READS = 3;   // a limit must be exceeded on this many reads in a row
static const int   ALARM_RETRY_LOGS = 60;     // an alarm is retried after this many minutes...
static const int   ALARM_MAX_TRIPS  = 3;      // ...until it has tripped this often; then it latches until reboot

// ---- Lost charger ------------------------------------------------------------------------
static const int   LOST_AFTER_FAILS = 3;      // minutes of failed reads before the charger counts as lost
static const int   NOT_FOUND_WARN_LOGS = 60;  // repeat the "not answering" warning this often (minutes)

// ---- NTC (CHECK these against the board and thermistor datasheet) --------------------
static const float R_NTCBIAS       = 10000.0f;  // resistor from NTCBIAS to NTC on the board
static const float NTC_R25         = 10000.0f;  // thermistor resistance at 25 C
static const float NTC_BETA        = 3435.0f;   // thermistor B value (B25/85) from its datasheet
static const float NTC_FULL_SCALE  = 21845.0f;  // NTC_RATIO = 21845 * Rntc / (Rntc + Rbias)

// ---- Measurement system --------------------------------------------------------------
// With no input power the LTC4015 stops measuring to save battery; it is turned on
// briefly for each reading.
static const uint32_t MEAS_WAIT_MS = 1000;      // max wait for MEAS_SYS_VALID after forcing it on
static const int      DUMP_EVERY_N_LOGS = 60;   // full settings dump this often (powerLog() is once a minute)

// ---- Board pins / constants ----------------------------------------------------------
static const gpio_num_t PIN_I2C_PWR = GPIO_NUM_1;
static const gpio_num_t PIN_SDA     = GPIO_NUM_2;
static const gpio_num_t PIN_SCL     = GPIO_NUM_42;
static const uint32_t   HALF_US     = 50;      // half bit period -> ~10 kHz (weak 45.3k pull-ups)
static const uint32_t   STRETCH_US  = 2000;    // max wait for a line to go high

static const float RSNSB_OHM = 0.004f;  // R14
static const float RSNSI_OHM = 0.003f;  // R13

// ---- LTC4015 ----------------------------------------------------------------------
static const uint8_t LTC4015_ADDR = 0x68;

enum : uint8_t {
    REG_CONFIG_BITS         = 0x14,
    REG_IIN_LIMIT_SETTING   = 0x15,
    REG_VIN_UVCL_SETTING    = 0x16,
    REG_ICHARGE_TARGET      = 0x1A,
    REG_VCHARGE_SETTING     = 0x1B,
    REG_C_OVER_X_THRESHOLD  = 0x1C,
    REG_MAX_CV_TIME         = 0x1D,
    REG_MAX_CHARGE_TIME     = 0x1E,
    REG_JEITA_T1            = 0x1F,
    REG_JEITA_T2            = 0x20,
    REG_JEITA_T3            = 0x21,
    REG_JEITA_T4            = 0x22,
    REG_JEITA_T5            = 0x23,
    REG_JEITA_T6            = 0x24,
    REG_VCHARGE_JEITA_6_5   = 0x25,   // bits 9:5 region 6, 4:0 region 5
    REG_VCHARGE_JEITA_4_3_2 = 0x26,   // bits 14:10 region 4, 9:5 region 3, 4:0 region 2
    REG_ICHARGE_JEITA_6_5   = 0x27,   // bits 9:5 region 6, 4:0 region 5
    REG_ICHARGE_JEITA_4_3_2 = 0x28,   // bits 14:10 region 4, 9:5 region 3, 4:0 region 2
    REG_CHARGER_CONFIG_BITS = 0x29,
    REG_MAX_CHARGE_TIMER    = 0x30,
    REG_CV_TIMER            = 0x31,
    REG_ABSORB_TIMER        = 0x32,
    REG_EQUALIZE_TIMER      = 0x33,
    REG_CHARGER_STATE       = 0x34,
    REG_CHARGE_STATUS       = 0x35,
    REG_LIMIT_ALERTS        = 0x36,
    REG_CHARGER_STATE_ALERTS = 0x37,
    REG_CHARGE_STATUS_ALERTS = 0x38,
    REG_SYSTEM_STATUS       = 0x39,
    REG_VBAT                = 0x3A,
    REG_VIN                 = 0x3B,
    REG_VSYS                = 0x3C,
    REG_IBAT                = 0x3D,
    REG_IIN                 = 0x3E,
    REG_DIE_TEMP            = 0x3F,
    REG_NTC_RATIO           = 0x40,
    REG_BSR                 = 0x41,
    REG_JEITA_REGION        = 0x42,
    REG_CHEM_CELLS          = 0x43,
    REG_ICHARGE_DAC         = 0x44,
    REG_VCHARGE_DAC         = 0x45,
    REG_IIN_LIMIT_DAC       = 0x46,
    REG_VBAT_FILT           = 0x47,
    REG_ICHARGE_BSR         = 0x48,
    REG_MEAS_SYS_VALID      = 0x4A,
};

// Every setting register, for the full dump (datasheet register map).
struct RegName { uint8_t reg; const char* name; };
static const RegName SETTING_REGS[] = {
    {0x01, "VBAT_LO_ALERT_LIMIT"},   {0x02, "VBAT_HI_ALERT_LIMIT"},
    {0x03, "VIN_LO_ALERT_LIMIT"},    {0x04, "VIN_HI_ALERT_LIMIT"},
    {0x05, "VSYS_LO_ALERT_LIMIT"},   {0x06, "VSYS_HI_ALERT_LIMIT"},
    {0x07, "IIN_HI_ALERT_LIMIT"},    {0x08, "IBAT_LO_ALERT_LIMIT"},
    {0x09, "DIE_TEMP_HI_ALERT_LIMIT"}, {0x0A, "BSR_HI_ALERT_LIMIT"},
    {0x0B, "NTC_RATIO_HI_ALERT_LIMIT"}, {0x0C, "NTC_RATIO_LO_ALERT_LIMIT"},
    {0x0D, "EN_LIMIT_ALERTS"},       {0x0E, "EN_CHARGER_STATE_ALERTS"},
    {0x0F, "EN_CHARGE_STATUS_ALERTS"}, {0x10, "QCOUNT_LO_ALERT_LIMIT"},
    {0x11, "QCOUNT_HI_ALERT_LIMIT"}, {0x12, "QCOUNT_PRESCALE_FACTOR"},
    {0x13, "QCOUNT"},                {0x14, "CONFIG_BITS"},
    {0x15, "IIN_LIMIT_SETTING"},     {0x16, "VIN_UVCL_SETTING"},
    {0x19, "ARM_SHIP_MODE"},         {0x1A, "ICHARGE_TARGET"},
    {0x1B, "VCHARGE_SETTING"},       {0x1C, "C_OVER_X_THRESHOLD"},
    {0x1D, "MAX_CV_TIME"},           {0x1E, "MAX_CHARGE_TIME"},
    {0x1F, "JEITA_T1"},              {0x20, "JEITA_T2"},
    {0x21, "JEITA_T3"},              {0x22, "JEITA_T4"},
    {0x23, "JEITA_T5"},              {0x24, "JEITA_T6"},
    {0x25, "VCHARGE_JEITA_6_5"},     {0x26, "VCHARGE_JEITA_4_3_2"},
    {0x27, "ICHARGE_JEITA_6_5"},     {0x28, "ICHARGE_JEITA_4_3_2"},
    {0x29, "CHARGER_CONFIG_BITS"},   {0x2A, "VABSORB_DELTA"},
    {0x2B, "MAX_ABSORB_TIME"},       {0x2C, "VEQUALIZE_DELTA"},
    {0x2D, "EQUALIZE_TIME"},         {0x2E, "LIFEPO4_RECHARGE_THRESHOLD"},
};
static const RegName STATUS_REGS[] = {
    {0x30, "MAX_CHARGE_TIMER"}, {0x31, "CV_TIMER"}, {0x32, "ABSORB_TIMER"},
    {0x33, "EQUALIZE_TIMER"},   {0x34, "CHARGER_STATE"}, {0x35, "CHARGE_STATUS"},
    {0x36, "LIMIT_ALERTS"},     {0x37, "CHARGER_STATE_ALERTS"}, {0x38, "CHARGE_STATUS_ALERTS"},
    {0x39, "SYSTEM_STATUS"},    {0x41, "BSR"}, {0x42, "JEITA_REGION"},
    {0x43, "CHEM_CELLS"},       {0x44, "ICHARGE_DAC"}, {0x45, "VCHARGE_DAC"},
    {0x46, "IIN_LIMIT_DAC"},    {0x47, "VBAT_FILT"}, {0x48, "ICHARGE_BSR"},
    {0x4A, "MEAS_SYS_VALID"},
};

static const uint16_t CFG_SUSPEND_CHARGER   = 1u << 8;
static const uint16_t CFG_FORCE_MEAS_SYS_ON = 1u << 4;
static const uint16_t CCFG_EN_JEITA         = 1u << 0;
static const uint16_t CCFG_EN_C_OVER_X_TERM = 1u << 2;
static const uint16_t SYS_CELL_COUNT_ERR    = 1u << 8;
static const uint16_t SYS_CHARGER_ENABLED   = 1u << 13;

static const float VBAT_LSB_LI  = 192.264e-6f;   // per cell
static const float VBAT_LSB_PB  = 128.176e-6f;
static const float VIN_LSB      = 1.648e-3f;
static const float ISENSE_LSB_V = 1.46487e-6f;

// ---- Log output: ESP log always, SD card through the sink ----------------------------
static PowerLogSink g_sink = nullptr;
static std::string  g_sdBuf;

static void logLine(esp_log_level_t level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void logLine(esp_log_level_t level, const char* fmt, ...)
{
    char line[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ESP_LOG_LEVEL(level, TAG, "%s", line);
    if (g_sink) {
        if (level == ESP_LOG_ERROR) g_sdBuf += "!! ";
        else if (level == ESP_LOG_WARN) g_sdBuf += "! ";
        g_sdBuf += line;
        g_sdBuf += '\n';
    }
}

// Writes the buffered lines to the SD card in one go, under a time stamp.
static void flushSd()
{
    if (!g_sink || g_sdBuf.empty()) {
        g_sdBuf.clear();
        return;
    }
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    char head[48];
    strftime(head, sizeof(head), "---- POWER %Y-%m-%d %H:%M:%S ----\n", &t);
    std::string out = head + g_sdBuf;
    if (out.back() == '\n') out.pop_back();
    if (!g_sink(out.c_str())) {
        ESP_LOGW(TAG, "power log not written to SD");
    }
    g_sdBuf.clear();
}

// ---- Software (bit-banged) I2C, open-drain --------------------------------------------
// ~10 kHz and waits for each line to rise: the 45.3k pull-ups are too weak for hardware I2C.
static void lineMode(gpio_num_t p) {
    gpio_reset_pin(p);
    gpio_set_direction(p, GPIO_MODE_INPUT_OUTPUT_OD);  // level 1 = release, 0 = pull low
    gpio_set_pull_mode(p, GPIO_PULLUP_ONLY);           // internal pull-up in parallel with R1/R2
    gpio_set_level(p, 1);
}

static inline void halfBit() { delayMicroseconds(HALF_US); }
static inline void sdaLow()  { gpio_set_level(PIN_SDA, 0); }
static inline void sdaRel()  { gpio_set_level(PIN_SDA, 1); }
static inline void sclLow()  { gpio_set_level(PIN_SCL, 0); }
static inline int  sdaRead() { return gpio_get_level(PIN_SDA); }

static bool g_busError = false;

// Release SCL and wait until it really reads high (slow edges + clock stretching).
static void sclRel() {
    gpio_set_level(PIN_SCL, 1);
    uint32_t t0 = micros();
    while (!gpio_get_level(PIN_SCL)) {
        if (micros() - t0 > STRETCH_US) { g_busError = true; return; }
    }
}

static void i2cStart() {           // also used as repeated start
    sdaRel(); halfBit(); sclRel(); halfBit();
    sdaLow(); halfBit(); sclLow(); halfBit();
}
static void i2cStop() {
    sdaLow(); halfBit(); sclRel(); halfBit(); sdaRel(); halfBit();
}
static void writeBit(int b) {
    if (b) sdaRel(); else sdaLow();
    halfBit(); sclRel(); halfBit(); sclLow();
}
static int readBit() {
    sdaRel(); halfBit(); sclRel();
    delayMicroseconds(HALF_US / 2);
    int b = sdaRead();
    delayMicroseconds(HALF_US / 2);
    sclLow();
    return b;
}
static bool writeByte(uint8_t v) {            // returns true on ACK
    for (int i = 7; i >= 0; --i) writeBit((v >> i) & 1);
    return readBit() == 0;
}
static uint8_t readByte(bool ack) {
    uint8_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 1) | (readBit() & 1);
    writeBit(ack ? 0 : 1);
    return v;
}
static void busRecover() {
    sdaRel();
    for (int i = 0; i < 9 && !sdaRead(); ++i) { sclLow(); halfBit(); sclRel(); halfBit(); }
    i2cStop();
}

// Failure counters by phase, so the log shows WHERE transfers fail.
static uint32_t nackAddrW = 0, nackReg = 0, nackAddrR = 0, nackData = 0, nBusErr = 0, nOk = 0;

static bool probe() {
    g_busError = false;
    i2cStart();
    bool ack = writeByte(LTC4015_ADDR << 1);
    i2cStop();
    return ack && !g_busError;
}

static bool readWordOnce(uint8_t reg, uint16_t &out) {
    g_busError = false;
    i2cStart();
    if (!writeByte(LTC4015_ADDR << 1))       { i2cStop(); ++nackAddrW; return false; }
    if (!writeByte(reg))                     { i2cStop(); ++nackReg;   return false; }
    i2cStart();                              // repeated start (SMBus read word)
    if (!writeByte((LTC4015_ADDR << 1) | 1)) { i2cStop(); ++nackAddrR; return false; }
    uint8_t lo = readByte(true);
    uint8_t hi = readByte(false);
    i2cStop();
    if (g_busError) { ++nBusErr; busRecover(); return false; }
    out = (uint16_t)lo | ((uint16_t)hi << 8);
    ++nOk;
    return true;
}

static bool writeWordOnce(uint8_t reg, uint16_t v) {
    g_busError = false;
    i2cStart();
    bool ok = writeByte(LTC4015_ADDR << 1) && writeByte(reg) &&
              writeByte(v & 0xFF) && writeByte(v >> 8);
    i2cStop();
    if (!ok) ++nackData;
    if (g_busError) { ++nBusErr; busRecover(); }
    return ok && !g_busError;
}

static bool g_readFail = false;
static bool g_failFast = false;   // set while reading telemetry: after one failed read, skip the rest

// Plain read with retries (for telemetry, which changes between reads).
static uint16_t rd(uint8_t reg) {
    if (g_failFast && g_readFail) return 0;
    uint16_t v;
    for (int i = 0; i < 4; ++i) {
        if (readWordOnce(reg, v)) return v;
        delay(1);   // yield: a stuck bus must not starve other tasks
    }
    g_readFail = true;
    return 0;
}

// Read until two consecutive reads agree (for settings/status that should be stable).
static uint16_t rdStable(uint8_t reg, bool &stable) {
    uint16_t a, b;
    for (int i = 0; i < 6; ++i) {
        if (readWordOnce(reg, a) && readWordOnce(reg, b) && a == b) { stable = true; return a; }
    }
    stable = false;
    g_readFail = true;
    return 0;
}

// Write a register, read it back, retry up to 3 times. Compares only the bits in mask.
static bool writeAndVerify(uint8_t reg, uint16_t val, uint16_t mask = 0xFFFF) {
    for (int i = 0; i < 3; ++i) {
        if (!writeWordOnce(reg, val)) continue;
        bool s;
        uint16_t rb = rdStable(reg, s);
        if (s && (rb & mask) == (val & mask)) return true;
    }
    return false;
}

// Sets or clears bits in CONFIG_BITS, leaving the others. Verified.
static bool setConfigBits(uint16_t mask, bool on) {
    bool s;
    uint16_t cfg = rdStable(REG_CONFIG_BITS, s);
    if (!s) return false;
    uint16_t want = on ? (uint16_t)(cfg | mask) : (uint16_t)(cfg & ~mask);
    if (want == cfg) return true;
    return writeAndVerify(REG_CONFIG_BITS, want);
}

// ---- Decoding -------------------------------------------------------------------------
struct Chem { const char *name; bool lifepo4; bool leadAcid; bool programmable; };

static Chem decodeChem(uint8_t c) {
    switch (c) {
        case 0: return {"Li-ion, programmable", false, false, true};
        case 1: return {"Li-ion, fixed 4.2 V/cell", false, false, false};
        case 2: return {"Li-ion, fixed 4.1 V/cell", false, false, false};
        case 3: return {"Li-ion, fixed 4.0 V/cell", false, false, false};
        case 4: return {"LiFePO4, programmable", true, false, true};
        case 5: return {"LiFePO4, fixed fast charge", true, false, false};
        case 6: return {"LiFePO4, fixed standard", true, false, false};
        case 7: return {"LEAD-ACID, fixed", false, true, false};
        case 8: return {"LEAD-ACID, programmable", false, true, true};
        default: return {"UNKNOWN chemistry code", false, false, false};
    }
}

// Li-ion: V/cell = 3.8125 + code / 80 (code 0..31).
static float vchargeLiIon(uint16_t code) { return 3.8125f + (code & 0x1F) / 80.0f; }
static uint16_t vchargeLiIonCode(float v) {
    long code = lroundf((v - 3.8125f) * 80.0f);
    if (code < 0) code = 0;
    if (code > 31) code = 31;
    return (uint16_t)code;
}

// Charge current <-> code: I = (code + 1) * 1 mV / RSNSB.
static uint16_t ichargeCode(float amps) {
    long code = lroundf(amps * RSNSB_OHM / 1e-3f) - 1;
    if (code < 0) code = 0;
    if (code > 31) code = 31;
    return (uint16_t)code;
}
static float ichargeAmps(uint16_t code) { return ((code & 0x1F) + 1) * 1e-3f / RSNSB_OHM; }

// C/x threshold uses the same scale as the IBAT measurement.
static uint16_t cOverXCode(float amps) { return (uint16_t)lroundf(amps * RSNSB_OHM / ISENSE_LSB_V); }
static float cOverXAmps(uint16_t code) { return code * ISENSE_LSB_V / RSNSB_OHM; }

static float iinLimitAmps(uint16_t code) { return ((code & 0x3F) + 1) * 0.5e-3f / RSNSI_OHM; }

// Thermistor temperature from NTC_RATIO. Returns NAN and sets *status if open/shorted.
static float ntcTempC(uint16_t ratioCode, const char **status) {
    float r = ratioCode / NTC_FULL_SCALE;
    if (r >= 0.98f) { *status = "OPEN"; return NAN; }
    if (r <= 0.02f) { *status = "SHORTED"; return NAN; }
    float rntc = R_NTCBIAS * r / (1.0f - r);
    float invT = 1.0f / 298.15f + logf(rntc / NTC_R25) / NTC_BETA;
    *status = nullptr;
    return 1.0f / invT - 273.15f;
}

// NTC_RATIO code for a temperature (inverse of ntcTempC).
static uint16_t ntcRatioFor(float tC) {
    float rntc = NTC_R25 * expf(NTC_BETA * (1.0f / (tC + 273.15f) - 1.0f / 298.15f));
    return (uint16_t)lroundf(NTC_FULL_SCALE * rntc / (rntc + R_NTCBIAS));
}

static float ntcRatioToC(uint16_t code) {
    const char* st;
    float t = ntcTempC(code, &st);
    return st ? NAN : t;
}

static void bitNames(char* out, size_t n, uint16_t v, const char *const names[16]) {
    size_t len = 0;
    out[0] = '\0';
    for (int b = 15; b >= 0; --b) {
        if ((v & (1u << b)) && names[b] && len < n) {
            len += snprintf(out + len, n - len, "%s%s", len ? " " : "", names[b]);
        }
    }
    if (len == 0) snprintf(out, n, "(none)");
}

static const char *const CHARGER_STATE_BITS[16] = {
    "bat_short_fault", "bat_missing_fault", "max_charge_time_fault", "c_over_x_term",
    "timer_term", "ntc_pause", "cc_cv_charge", "precharge",
    "charger_suspended", "absorb_charge", "equalize_charge", nullptr,
    nullptr, nullptr, nullptr, nullptr};
static const char *const CHARGE_STATUS_BITS[16] = {
    "const_voltage", "const_current", "iin_limit_active", "vin_uvcl_active",
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr};
static const char *const SYSTEM_STATUS_BITS[16] = {
    "intvcc_gt_2p8v", "intvcc_gt_4p3v", "vin_gt_vbat", "VIN_OVLO",
    "THERMAL_SHUTDOWN", "NO_RT", "ok_to_charge", nullptr,
    "CELL_COUNT_ERR", "drvcc_good", "equalize_req", "mppt_en_pin",
    nullptr, "charger_enabled", nullptr, nullptr};
static const char *const CONFIG_BITS_NAMES[16] = {
    nullptr, nullptr, "en_qcount", "mppt_en_i2c",
    "force_meas_sys_on", "run_bsr", nullptr, nullptr,
    "suspend_charger", nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr};

// ---- State ------------------------------------------------------------------------------
static bool        g_chargerFound = false;
static bool        g_settingsHold = false;      // settings not verified: charger held suspended
static const char* g_holdWhy = "";
static bool        g_alarm = false;             // electrical alarm (retried, see ALARM_RETRY_LOGS)
static int         g_alarmTrips = 0;
static int         g_alarmAge = 0;              // minutes since the alarm tripped
static char        g_alarmWhy[96] = "";
static bool        g_tempBlock = true;          // outside the temperature window, or no valid reading
static char        g_tempWhy[64] = "no thermistor reading yet";
static int         g_suspendState = -1;         // last suspend state written: -1 unknown, 0 charging allowed, 1 suspended
static bool        g_tempValid = false;
static float       g_tempC = NAN;
static int         g_logCount = 0;
static int         g_sinceChangedDump = 1 << 30;   // minutes since a dump caused by re-applied settings
static int         g_inWindowCount = 0;         // in-window readings in a row while blocked
static int         g_failCount = 0;             // minutes in a row with failed telemetry
static int         g_notFoundAge = 0;
static bool        g_tempHistory = false;       // false = no valid reading since power-on: the first one decides at once
static bool        g_dieValid = false;          // LTC4015 die temperature from the last reading
static float       g_dieC = NAN;
static bool        g_battValid = false;         // battery voltage from the last reading
static float       g_battV = NAN;               // per cell
static float       g_battA = NAN;               // into the battery (+ = charging)

// The temperature lockout survives restarts and deep sleep (not loss of power).
// Without this every restart began a new RESUME_CONFIRM_LOGS-minute wait with
// charging suspended, so a sign that kept restarting never charged; and a
// restart must not cancel a cold lockout either.
static const uint32_t KEEP_MAGIC = 0x50574B31;   // "PWK1"
struct Keep {
    uint32_t magic;
    uint8_t  tempBlock;
    uint8_t  inWindowCount;
    uint8_t  tempHistory;
    uint8_t  pad;
};
static RTC_NOINIT_ATTR Keep g_keep;

static void saveKeep() {
    g_keep.magic = KEEP_MAGIC;
    g_keep.tempBlock = g_tempBlock ? 1 : 0;
    g_keep.inWindowCount = (uint8_t)g_inWindowCount;
    g_keep.tempHistory = g_tempHistory ? 1 : 0;
    g_keep.pad = 0;
}

static void loadKeep() {
    if (g_keep.magic != KEEP_MAGIC || g_keep.tempBlock > 1 || g_keep.tempHistory > 1 ||
        g_keep.inWindowCount > RESUME_CONFIRM_LOGS) {
        return;   // power-on, or not ours: start from "no reading yet"
    }
    g_tempHistory = g_keep.tempHistory != 0;
    if (g_tempHistory) {
        g_tempBlock = g_keep.tempBlock != 0;
        g_inWindowCount = g_keep.inWindowCount;
    }
}

struct Telemetry {
    bool ok;            // all reads succeeded
    bool fresh;         // MEAS_SYS_VALID was set
    uint8_t chem, cells;
    float vbatCell, vin, vsys, ibat, iin, dieC;
    uint16_t ntcRaw;
    const char* ntcStatus;  // nullptr = valid
    float ntcC;
    uint16_t chargerState, chargeStatus, systemStatus, jeitaRegion, idac, vdac;
};

// Reads all telemetry. Turns the measurement system on for the reading if the chip
// had it off (no input power), and back off afterwards.
static void readTelemetry(Telemetry& t) {
    g_readFail = false;
    g_failFast = true;
    t = {};
    uint16_t valid = rd(REG_MEAS_SYS_VALID);
    bool forced = false;
    if (!g_readFail && !(valid & 1)) {
        forced = setConfigBits(CFG_FORCE_MEAS_SYS_ON, true);
        uint32_t t0 = millis();
        while (forced && millis() - t0 < MEAS_WAIT_MS) {
            delay(20);
            valid = rd(REG_MEAS_SYS_VALID);
            if (valid & 1) break;
        }
    }

    uint16_t cc = rd(REG_CHEM_CELLS);
    t.chem  = (cc >> 8) & 0x0F;
    t.cells = cc & 0x0F;
    Chem chem = decodeChem(t.chem);
    int16_t vbat = (int16_t)rd(REG_VBAT), vin = (int16_t)rd(REG_VIN), vsys = (int16_t)rd(REG_VSYS);
    int16_t ibat = (int16_t)rd(REG_IBAT), iin = (int16_t)rd(REG_IIN), tdie = (int16_t)rd(REG_DIE_TEMP);
    t.ntcRaw       = rd(REG_NTC_RATIO);
    t.idac         = rd(REG_ICHARGE_DAC);
    t.vdac         = rd(REG_VCHARGE_DAC);
    t.chargerState = rd(REG_CHARGER_STATE);
    t.chargeStatus = rd(REG_CHARGE_STATUS);
    t.systemStatus = rd(REG_SYSTEM_STATUS);
    t.jeitaRegion  = rd(REG_JEITA_REGION);
    t.ok = !g_readFail;
    t.fresh = (valid & 1) != 0;
    g_failFast = false;

    if (forced && !setConfigBits(CFG_FORCE_MEAS_SYS_ON, false)) {
        logLine(ESP_LOG_WARN, "could not turn force_meas_sys_on back off (extra battery drain)");
    }

    t.vbatCell = vbat * (chem.leadAcid ? VBAT_LSB_PB : VBAT_LSB_LI);
    t.vin  = vin * VIN_LSB;
    t.vsys = vsys * VIN_LSB;
    t.ibat = ibat * ISENSE_LSB_V / RSNSB_OHM;
    t.iin  = iin * ISENSE_LSB_V / RSNSI_OHM;
    t.dieC = (tdie - 12010) / 45.6f;
    t.ntcC = ntcTempC(t.ntcRaw, &t.ntcStatus);

    // For main: battery voltage (Li-ion scale only) and a back-up temperature.
    const bool usable = t.ok && t.fresh;
    g_battValid = usable && t.chem == 0;
    g_battV = t.vbatCell;
    g_battA = t.ibat;
    g_dieValid = usable && t.dieC > -60.0f && t.dieC < 150.0f;
    g_dieC = t.dieC;
}

// ---- Charge settings ---------------------------------------------------------------------
struct Setting { uint8_t reg; uint16_t want; uint16_t mask; const char* name; };

static const char* holdReason(const char* why) { g_holdWhy = why; return why; }

// Applies the safe settings, writing only what differs. Returns true if every setting
// verified. `changed` is set if anything had to be written (the chip lost them).
static bool applyChargeSettings(bool& changed) {
    changed = false;
    g_readFail = false;
    bool s;

    uint16_t cc = rdStable(REG_CHEM_CELLS, s);
    if (!s) { holdReason("could not read CHEM_CELLS"); return false; }
    const uint8_t chemC = (cc >> 8) & 0x0F;
    const uint8_t cells = cc & 0x0F;
    if (chemC != 0) {
        holdReason("chemistry jumpers are not Li-ion programmable (CHEM1 = L, CHEM0 = L)");
        return false;
    }
    if (cells != EXPECTED_CELLS) {
        holdReason("cell count jumpers do not match EXPECTED_CELLS");
        return false;
    }
    uint16_t sys = rdStable(REG_SYSTEM_STATUS, s);
    if (!s) { holdReason("could not read SYSTEM_STATUS"); return false; }
    if (sys & SYS_CELL_COUNT_ERR) { holdReason("CELL_COUNT_ERR: invalid CELLS jumpers"); return false; }

    // Cold pause threshold in the chip. It must stay colder than JEITA_T2
    // (a larger NTC ratio means colder), or the JEITA regions would be out of order.
    const uint16_t wantT1 = ntcRatioFor(COLD_STOP_C);
    uint16_t t2 = rdStable(REG_JEITA_T2, s);
    if (!s) { holdReason("could not read JEITA_T2"); return false; }
    if (wantT1 <= t2) { holdReason("JEITA_T2 is colder than COLD_STOP_C"); return false; }

    const uint16_t iCode     = ichargeCode(CHARGE_A);
    const uint16_t iCoolCode = ichargeCode(CHARGE_COOL_A);
    const uint16_t iWarmCode = ichargeCode(CHARGE_WARM_A);
    const uint16_t vCode     = vchargeLiIonCode(VCHARGE_V);
    const uint16_t vWarmCode = vchargeLiIonCode(VCHARGE_WARM_V);

    const Setting settings[] = {
        {REG_VCHARGE_JEITA_4_3_2, (uint16_t)((vCode << 10) | (vCode << 5) | vCode), 0x7FFF, "VCHARGE_JEITA_4_3_2"},
        {REG_VCHARGE_JEITA_6_5,   (uint16_t)((vWarmCode << 5) | vWarmCode),       0x03FF, "VCHARGE_JEITA_6_5"},
        {REG_VCHARGE_SETTING,     vCode,                                          0x001F, "VCHARGE_SETTING"},
        {REG_ICHARGE_JEITA_4_3_2, (uint16_t)((iCode << 10) | (iCode << 5) | iCoolCode), 0x7FFF, "ICHARGE_JEITA_4_3_2"},
        {REG_ICHARGE_JEITA_6_5,   (uint16_t)((iWarmCode << 5) | iWarmCode),       0x03FF, "ICHARGE_JEITA_6_5"},
        {REG_ICHARGE_TARGET,      iCode,                                          0x001F, "ICHARGE_TARGET"},
        {REG_C_OVER_X_THRESHOLD,  cOverXCode(ichargeAmps(iCode) * TERM_FRACTION), 0xFFFF, "C_OVER_X_THRESHOLD"},
        {REG_MAX_CV_TIME,         MAX_CV_TIME_S,                                  0xFFFF, "MAX_CV_TIME"},
        {REG_JEITA_T1,            wantT1,                                         0xFFFF, "JEITA_T1"},
        // en_jeita = 1, en_lead_acid_temp_comp = 0, en_c_over_x_term = 1
        {REG_CHARGER_CONFIG_BITS, (uint16_t)(CCFG_EN_JEITA | CCFG_EN_C_OVER_X_TERM), 0x0007, "CHARGER_CONFIG_BITS"},
    };

    bool ok = true;
    for (const Setting& st : settings) {
        uint16_t cur = rdStable(st.reg, s);
        if (!s) { holdReason("could not read a charge setting"); ok = false; continue; }
        if ((cur & st.mask) == (st.want & st.mask)) continue;
        changed = true;
        if (writeAndVerify(st.reg, (uint16_t)((cur & ~st.mask) | (st.want & st.mask)), st.mask)) {
            logLine(ESP_LOG_INFO, "set %s: 0x%04X -> 0x%04X", st.name, cur, (uint16_t)((cur & ~st.mask) | (st.want & st.mask)));
        } else {
            bool rs;
            uint16_t rb = rdStable(st.reg, rs);
            logLine(ESP_LOG_ERROR, "could not set %s to 0x%04X (reads 0x%04X%s)", st.name, st.want, rb,
                    rs ? "" : ", read failed");
            holdReason("a charge setting did not verify");
            ok = false;
        }
    }
    return ok;
}

// ---- Logging --------------------------------------------------------------------------------
static void fullDump(const char* why) {
    g_readFail = false;
    bool s;
    char bits[160];

    logLine(ESP_LOG_INFO, "==== LTC4015 settings (%s) ====", why);
    uint16_t regs[0x30] = {};
    for (const RegName& r : SETTING_REGS) {
        uint16_t v = rdStable(r.reg, s);
        regs[r.reg] = v;
        logLine(ESP_LOG_INFO, "0x%02X %-26s 0x%04X%s", r.reg, r.name, v, s ? "" : "  [READ FAILED]");
    }

    uint16_t cc = rdStable(REG_CHEM_CELLS, s);
    uint8_t chemC = (cc >> 8) & 0x0F, cells = cc & 0x0F;
    Chem chem = decodeChem(chemC);
    logLine(ESP_LOG_INFO, "chemistry %u = %s, cells = %u", chemC, chem.name, cells);

    if (!chem.leadAcid && !chem.lifepo4) {
        uint16_t v432 = regs[REG_VCHARGE_JEITA_4_3_2], v65 = regs[REG_VCHARGE_JEITA_6_5];
        logLine(ESP_LOG_INFO, "charge voltage per cell, JEITA regions 2..6: %.4f %.4f %.4f %.4f %.4f V (VCHARGE_SETTING %.4f V)",
                vchargeLiIon(v432 & 0x1F), vchargeLiIon((v432 >> 5) & 0x1F), vchargeLiIon((v432 >> 10) & 0x1F),
                vchargeLiIon(v65 & 0x1F), vchargeLiIon((v65 >> 5) & 0x1F), vchargeLiIon(regs[REG_VCHARGE_SETTING]));
    }
    uint16_t i432 = regs[REG_ICHARGE_JEITA_4_3_2], i65 = regs[REG_ICHARGE_JEITA_6_5];
    logLine(ESP_LOG_INFO, "charge current, JEITA regions 2..6: %.2f %.2f %.2f %.2f %.2f A (ICHARGE_TARGET %.2f A)",
            ichargeAmps(i432 & 0x1F), ichargeAmps((i432 >> 5) & 0x1F), ichargeAmps((i432 >> 10) & 0x1F),
            ichargeAmps(i65 & 0x1F), ichargeAmps((i65 >> 5) & 0x1F), ichargeAmps(regs[REG_ICHARGE_TARGET]));
    logLine(ESP_LOG_INFO, "JEITA_T1..T6: %.1f %.1f %.1f %.1f %.1f %.1f C (charging pauses below T1 and above T6)",
            ntcRatioToC(regs[REG_JEITA_T1]), ntcRatioToC(regs[REG_JEITA_T2]), ntcRatioToC(regs[REG_JEITA_T3]),
            ntcRatioToC(regs[REG_JEITA_T4]), ntcRatioToC(regs[REG_JEITA_T5]), ntcRatioToC(regs[REG_JEITA_T6]));
    uint16_t ccfg = regs[REG_CHARGER_CONFIG_BITS];
    logLine(ESP_LOG_INFO, "CHARGER_CONFIG: en_jeita=%u en_lead_acid_temp_comp=%u en_c_over_x_term=%u, C/x stops at %.3f A",
            ccfg & 1, (ccfg >> 1) & 1, (ccfg >> 2) & 1, cOverXAmps(regs[REG_C_OVER_X_THRESHOLD]));
    logLine(ESP_LOG_INFO, "input current limit %.2f A, MAX_CV_TIME %u s, MAX_CHARGE_TIME %u s",
            iinLimitAmps(regs[REG_IIN_LIMIT_SETTING]), regs[REG_MAX_CV_TIME], regs[REG_MAX_CHARGE_TIME]);
    bitNames(bits, sizeof(bits), regs[REG_CONFIG_BITS], CONFIG_BITS_NAMES);
    logLine(ESP_LOG_INFO, "CONFIG_BITS: %s", bits);

    logLine(ESP_LOG_INFO, "---- LTC4015 status ----");
    uint16_t st[0x50] = {};
    for (const RegName& r : STATUS_REGS) {
        uint16_t v = rd(r.reg);
        st[r.reg] = v;
        logLine(ESP_LOG_INFO, "0x%02X %-26s 0x%04X", r.reg, r.name, v);
    }
    bitNames(bits, sizeof(bits), st[REG_SYSTEM_STATUS], SYSTEM_STATUS_BITS);
    logLine(ESP_LOG_INFO, "SYSTEM_STATUS: %s", bits);
    bitNames(bits, sizeof(bits), st[REG_CHARGER_STATE], CHARGER_STATE_BITS);
    logLine(ESP_LOG_INFO, "CHARGER_STATE: %s", bits);
    bitNames(bits, sizeof(bits), st[REG_CHARGE_STATUS], CHARGE_STATUS_BITS);
    logLine(ESP_LOG_INFO, "CHARGE_STATUS: %s", bits);
    logLine(ESP_LOG_INFO, "actual targets: %.4f V/cell, %.2f A, input limit %.2f A",
            vchargeLiIon(st[REG_VCHARGE_DAC]), ichargeAmps(st[REG_ICHARGE_DAC]), iinLimitAmps(st[REG_IIN_LIMIT_DAC]));

    logLine(ESP_LOG_INFO, "firmware: settings %s, temperature %s, alarm %s",
            g_settingsHold ? g_holdWhy : "applied",
            g_tempBlock ? g_tempWhy : "in charge window",
            g_alarm ? g_alarmWhy : "clear");
    logLine(ESP_LOG_INFO, "firmware limits: charge %.1f..%.1f C (resume %.1f..%.1f C), VBAT max %.2f V/cell, IBAT trip %.2f A",
            COLD_STOP_C, HOT_STOP_C, COLD_RESUME_C, HOT_RESUME_C, SAFE_VBAT_MAX_V, IBAT_TRIP_A);
    logLine(ESP_LOG_INFO, "I2C: ok=%lu nack addr-w=%lu reg=%lu addr-r=%lu data=%lu bus-stuck=%lu%s",
            (unsigned long)nOk, (unsigned long)nackAddrW, (unsigned long)nackReg, (unsigned long)nackAddrR,
            (unsigned long)nackData, (unsigned long)nBusErr, g_readFail ? "  (some reads failed above)" : "");
    logLine(ESP_LOG_INFO, "==============================");
}

static void telemetryLine(const Telemetry& t) {
    if (!t.ok) {
        logLine(ESP_LOG_WARN, "telemetry read failed (I2C)");
        return;
    }
    char ntcStr[16];
    if (t.ntcStatus) snprintf(ntcStr, sizeof ntcStr, "%s", t.ntcStatus);
    else             snprintf(ntcStr, sizeof ntcStr, "%.1fC", t.ntcC);
    char st[160], cs[80];
    bitNames(st, sizeof(st), t.chargerState, CHARGER_STATE_BITS);
    bitNames(cs, sizeof(cs), t.chargeStatus, CHARGE_STATUS_BITS);
    logLine(ESP_LOG_INFO,
            "VIN %.2fV VSYS %.2fV VBAT %.3fV/cell IBAT %+.3fA IIN %+.3fA NTC %s die %.1fC JEITA %u "
            "target %.3fV %.2fA | %s / %s | %s%s",
            t.vin, t.vsys, t.vbatCell, t.ibat, t.iin, ntcStr, t.dieC, t.jeitaRegion,
            vchargeLiIon(t.vdac), ichargeAmps(t.idac), st, cs,
            g_suspendState == 0 ? "charging allowed" : (g_suspendState == 1 ? "charging suspended" : "charger state UNKNOWN"),
            t.fresh ? "" : " [STALE: measurement system off]");
}

// ---- Safety ---------------------------------------------------------------------------------
static void updateTemperature(const Telemetry& t) {
    if (!t.ok || !t.fresh || t.ntcStatus) {
        g_tempValid = false;
        g_inWindowCount = 0;
        if (!g_tempBlock) logLine(ESP_LOG_WARN, "no valid thermistor reading: suspending charging");
        g_tempBlock = true;
        snprintf(g_tempWhy, sizeof(g_tempWhy), "no valid thermistor reading (%s)",
                 !t.ok ? "I2C" : (!t.fresh ? "stale" : t.ntcStatus));
        return;
    }
    g_tempValid = true;
    g_tempC = t.ntcC;
    const bool firstReading = !g_tempHistory;
    g_tempHistory = true;

    if (g_tempBlock) {
        if (t.ntcC >= COLD_RESUME_C && t.ntcC <= HOT_RESUME_C) {
            if (firstReading) {
                // First reading since power-on: nothing has been too cold or too
                // hot, and the board has not been warmed by charging yet.
                g_tempBlock = false;
                g_inWindowCount = 0;
                logLine(ESP_LOG_INFO, "thermistor %.1f C is inside the charge window at power-on", t.ntcC);
            }
            // Only after several minutes in the window, so a cold cell has time to warm with the board.
            else if (++g_inWindowCount >= RESUME_CONFIRM_LOGS) {
                g_tempBlock = false;
                g_inWindowCount = 0;
                logLine(ESP_LOG_INFO, "thermistor %.1f C has been inside the charge window for %d readings",
                        t.ntcC, RESUME_CONFIRM_LOGS);
            } else {
                snprintf(g_tempWhy, sizeof(g_tempWhy), "waiting: %.1f C in window, %d/%d readings",
                         t.ntcC, g_inWindowCount, RESUME_CONFIRM_LOGS);
            }
        } else if (t.ntcC < COLD_RESUME_C) {
            g_inWindowCount = 0;
            snprintf(g_tempWhy, sizeof(g_tempWhy), "too cold (%.1f C, resumes at %.1f C)", t.ntcC, COLD_RESUME_C);
        } else {
            g_inWindowCount = 0;
            snprintf(g_tempWhy, sizeof(g_tempWhy), "too hot (%.1f C, resumes at %.1f C)", t.ntcC, HOT_RESUME_C);
        }
    } else if (t.ntcC < COLD_STOP_C) {
        g_tempBlock = true;
        snprintf(g_tempWhy, sizeof(g_tempWhy), "too cold (%.1f C, resumes at %.1f C)", t.ntcC, COLD_RESUME_C);
        logLine(ESP_LOG_WARN, "thermistor %.1f C is below %.1f C: suspending charging", t.ntcC, COLD_STOP_C);
    } else if (t.ntcC > HOT_STOP_C) {
        g_tempBlock = true;
        snprintf(g_tempWhy, sizeof(g_tempWhy), "too hot (%.1f C, resumes at %.1f C)", t.ntcC, HOT_RESUME_C);
        logLine(ESP_LOG_WARN, "thermistor %.1f C is above %.1f C: suspending charging", t.ntcC, HOT_STOP_C);
    }
}

// A limit counts only if it is exceeded on several reads in a row (not one noisy sample).
static bool confirmAbove(uint8_t reg, float scale, float limit) {
    for (int i = 0; i < ALARM_CONFIRM_READS; ++i) {
        g_readFail = false;
        float v = (int16_t)rd(reg) * scale;
        if (g_readFail || v <= limit) return false;
        delay(50);
    }
    return true;
}

static void checkElectrical(const Telemetry& t) {
    if (g_alarm || !t.ok || !t.fresh) return;
    if (t.chem != 0) return;   // VBAT scale below is Li-ion; other chemistries are held anyway
    if (t.vbatCell > SAFE_VBAT_MAX_V && confirmAbove(REG_VBAT, VBAT_LSB_LI, SAFE_VBAT_MAX_V)) {
        snprintf(g_alarmWhy, sizeof(g_alarmWhy), "VBAT %.3f V/cell above %.2f V", t.vbatCell, SAFE_VBAT_MAX_V);
    } else if (t.ibat > IBAT_TRIP_A && confirmAbove(REG_IBAT, ISENSE_LSB_V / RSNSB_OHM, IBAT_TRIP_A)) {
        snprintf(g_alarmWhy, sizeof(g_alarmWhy), "IBAT %.2f A above %.2f A", t.ibat, IBAT_TRIP_A);
    } else {
        return;
    }
    g_alarm = true;
    g_alarmAge = 0;
    ++g_alarmTrips;
    if (g_alarmTrips >= ALARM_MAX_TRIPS) {
        logLine(ESP_LOG_ERROR, "SAFETY ALARM %d/%d: %s. Charging suspended until reboot.",
                g_alarmTrips, ALARM_MAX_TRIPS, g_alarmWhy);
    } else {
        logLine(ESP_LOG_ERROR, "SAFETY ALARM %d/%d: %s. Charging suspended, retry in %d min.",
                g_alarmTrips, ALARM_MAX_TRIPS, g_alarmWhy, ALARM_RETRY_LOGS);
    }
}

// Sets suspend_charger from the current state. Logs every change and every failure.
static void enforceSuspend() {
    const bool want = g_settingsHold || g_alarm || g_tempBlock;
    const char* why = g_alarm ? g_alarmWhy : (g_settingsHold ? g_holdWhy : (g_tempBlock ? g_tempWhy : ""));
    g_readFail = false;
    if (!setConfigBits(CFG_SUSPEND_CHARGER, want)) {
        logLine(ESP_LOG_ERROR, "could not %s the charger (%s)",
                want ? "SUSPEND" : "release", want ? why : "all checks pass");
        g_suspendState = -1;
        return;
    }
    const int now = want ? 1 : 0;
    if (now != g_suspendState) {
        if (want) logLine(ESP_LOG_WARN, "charging suspended: %s", why);
        else      logLine(ESP_LOG_INFO, "charging allowed");
    }
    g_suspendState = now;
}

// Settings, readings, safety and suspend, in that order.
static void runChecks(bool boot) {
    bool changed = false;
    bool ok = applyChargeSettings(changed);
    if (!ok && !g_settingsHold) {
        logLine(ESP_LOG_ERROR, "charge settings not applied: %s. Charger held suspended.", g_holdWhy);
    } else if (ok && g_settingsHold) {
        logLine(ESP_LOG_INFO, "charge settings verified");
    }
    g_settingsHold = !ok;
    if (changed && !boot) {
        logLine(ESP_LOG_WARN, "charge settings had reset (did the LTC4015 lose power?); re-applied");
    }

    if (g_alarm && g_alarmTrips < ALARM_MAX_TRIPS && ++g_alarmAge >= ALARM_RETRY_LOGS) {
        g_alarm = false;
        logLine(ESP_LOG_WARN, "retrying after safety alarm (%s)", g_alarmWhy);
    }

    Telemetry t;
    readTelemetry(t);
    updateTemperature(t);
    saveKeep();
    checkElectrical(t);
    enforceSuspend();
    telemetryLine(t);

    g_failCount = t.ok ? 0 : g_failCount + 1;
    if (g_failCount >= LOST_AFTER_FAILS) {
        g_chargerFound = false;
        g_failCount = 0;
        g_notFoundAge = 0;
        logLine(ESP_LOG_ERROR, "LTC4015 lost: %d minutes of failed reads. The chip's own state applies "
                "until it answers again.", LOST_AFTER_FAILS);
        return;
    }

    // A setting that keeps failing would otherwise dump every minute.
    ++g_sinceChangedDump;
    bool changedDump = changed && g_sinceChangedDump >= DUMP_EVERY_N_LOGS;
    if (boot || changedDump || ++g_logCount >= DUMP_EVERY_N_LOGS) {
        g_logCount = 0;
        if (changedDump) g_sinceChangedDump = 0;
        fullDump(boot ? "start-up" : (changedDump ? "settings re-applied" : "hourly"));
    }
}

static void onChargerFound() {
    logLine(ESP_LOG_INFO, "LTC4015 found at 0x%02X", LTC4015_ADDR);
    g_suspendState = -1;
    runChecks(true);   // full checks and a settings dump, as at start-up
}

// ---- Public -----------------------------------------------------------------------------------
void powerSetup() {
    gpio_reset_pin(PIN_I2C_PWR);
    gpio_set_direction(PIN_I2C_PWR, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_I2C_PWR, 1);    // LTC4015 DVCC + pull-ups R1/R2
    delay(20);
    lineMode(PIN_SDA);
    lineMode(PIN_SCL);
    delay(2);
    busRecover();
    loadKeep();

    int acks = 0;
    for (int i = 0; i < 20; ++i) acks += probe() ? 1 : 0;
    g_chargerFound = acks > 0;
    if (g_chargerFound) {
        if (acks < 20) logLine(ESP_LOG_WARN, "LTC4015 answered %d/20 probes", acks);
        onChargerFound();
    } else {
        logLine(ESP_LOG_ERROR, "LTC4015 not answering at 0x%02X (check input power and GND). "
                "The chip's own defaults apply until it answers.", LTC4015_ADDR);
    }
    flushSd();
}

void powerLog() {
    if (!g_chargerFound) {
        if (probe()) {
            g_chargerFound = true;
            onChargerFound();
        } else if (++g_notFoundAge >= NOT_FOUND_WARN_LOGS) {
            g_notFoundAge = 0;
            logLine(ESP_LOG_ERROR, "LTC4015 still not answering: charge settings and limits are NOT applied");
        }
    } else {
        runChecks(false);
    }
    flushSd();
}

void powerSetLogSink(PowerLogSink sink) {
    g_sink = sink;
    g_sdBuf.clear();
    if (!g_sink) return;
    if (g_chargerFound) fullDump("log started");
    else logLine(ESP_LOG_WARN, "LTC4015 not found yet");
    flushSd();
}

bool powerTemperature(float& celsius) {
    if (!g_tempValid) return false;
    celsius = g_tempC;
    return true;
}

bool powerDieTemperature(float& celsius) {
    if (!g_dieValid) return false;
    celsius = g_dieC;
    return true;
}

bool powerBattery(float& voltsPerCell, float& chargeAmps) {
    if (!g_chargerFound || !g_battValid) return false;
    voltsPerCell = g_battV;
    chargeAmps = g_battA;
    return true;
}

bool powerChargerFound() {
    return g_chargerFound;
}
