// LTC4015 charger bring-up test for the walter-link board — revision 5.
//
// Build/flash:   pio run -e charger_test -t upload -t monitor
//
// REQUIRES the Li-ion PROGRAMMABLE jumpers: CHEM1 = L, CHEM0 = L (CELLS stay H L L).
//   In the fixed chemistries (e.g. Li-ion 4.2 V fixed, CHEM = H H) the LTC4015 treats
//   its charger setting registers (0x1A-0x2E) as read-only and ignores writes, so the
//   charge current cannot be lowered from 8 A and C/x termination cannot be enabled.
//   Li-ion programmable still cannot charge above 4.2 V/cell.
//
// rev5 (2026-11-12):
//   - With JEITA on (default) the charge current comes from ICHARGE_JEITA_2..6, not
//     ICHARGE_TARGET, so the current is written into every JEITA region.
//   - If the settings can't be applied and verified (wrong jumpers, read errors), the
//     charger is HELD SUSPENDED so it never charges at the 8 A default. It is released
//     automatically once the settings verify.
//
// rev4 (2026-11-12): ready to charge a real cell.
//   - Sets a LOW charge current at start-up (default 1.0 A) and re-checks it every
//     2 s. The LTC4015 forgets it (back to its 8 A default with R14 = 4 mOhm)
//     whenever the chip loses power, so this re-applies it automatically.
//   - Turns on C/x termination at 10 % of the charge current, so a charge ends when
//     the current tapers off instead of running the full 4 h constant-voltage timer.
//     (The chip's default C/x threshold is 0.8 A, which would end a 1 A charge almost
//     immediately, so the threshold is set to match the charge current.)
//   - Reads the NTC and prints the thermistor temperature.
//   - Safety monitor: SUSPENDS the charger if VBAT > 4.25 V, IBAT is well above the
//     setting, or the NTC reads above 45 C or below 0 C. It stays suspended (latched)
//     until you type 'g'.
// rev3: software I2C at ~10 kHz that waits for each line to rise (weak 45.3k pull-ups).
// rev1/rev2 used hardware Wire; register reads failed at 100 kHz because of slow edges.
//
// Wiring (traced from walter-link.kicad_sch / battery_charger.kicad_sch):
//   Walter IO1  -> I2C_BUSPOW -> LTC4015 DVCC (IC1 pin 3) + pull-ups R1/R2 (45.3k)
//   Walter IO2  -> I2C_SDA    -> LTC4015 SDA  (IC1 pin 5)
//   Walter IO42 -> I2C_SCL    -> LTC4015 SCL  (IC1 pin 4)
//   Walter GND  -> board GND  (required, even when the Walter runs from USB)
//   RSNSB = R14 = 4 mOhm, RSNSI = R13 = 3 mOhm.
//
// Commands (serial monitor):
//   +  / -   raise / lower the charge current by 0.25 A (0.25 .. 2.50 A)
//   g        clear a safety alarm and resume charging
//   s        toggle suspend_charger by hand
//   d        full register dump
//   m        toggle force_meas_sys_on (telemetry when running on battery only)
//   r        repeat the rise-time measurement
//   h        help
// Everything written here lives in the chip's RAM and resets when it loses power.

#include <Arduino.h>
#include <math.h>
#include "driver/gpio.h"

// ---- Charge settings ------------------------------------------------------------
static float g_chargeA                = 1.00f;  // start-up charge current
static const float CHARGE_MIN_A       = 0.25f;
static const float CHARGE_MAX_A       = 2.50f;  // firmware ceiling (0.5C for a 5000 mAh cell)
static const float CHARGE_STEP_A      = 0.25f;  // one register step with R14 = 4 mOhm
static const float TERM_FRACTION      = 0.10f;  // C/x termination at 10 % of charge current

// ---- Bench override for the FIXED chemistry jumpers -----------------------------
// true = allow charging with CHEM = H H (Li-ion 4.2 V fixed). The chip then ignores the
// charge-current setting (it aims for 8 A) and C/x termination is off (charge ends on
// the 4 h CV timer). ONLY safe on a current-limited bench supply: the supply limit is
// what limits the charge current. Never use this with a solar panel or unlimited supply.
static const bool  ALLOW_FIXED_CHEM_ON_BENCH = true;
static const float FIXED_IBAT_ALARM_A        = 2.0f;  // safety trip in fixed mode
static bool g_fixedChem = false;

// ---- Safety limits (firmware suspends the charger if exceeded) ------------------
static const float SAFE_VBAT_MAX_V    = 4.25f;
static const float SAFE_TEMP_MAX_C    = 45.0f;  // typical Li-ion charge limit
static const float SAFE_TEMP_MIN_C    = 0.0f;

// ---- NTC (CHECK these against your board and thermistor) -------------------------
static const float R_NTCBIAS          = 10000.0f;  // resistor from NTCBIAS to NTC on the board
static const float NTC_R25            = 10000.0f;  // thermistor resistance at 25 C
static const float NTC_BETA           = 3435.0f;   // thermistor B value (B25/85) from its datasheet
static const float NTC_FULL_SCALE     = 21845.0f;  // NTC_RATIO = 21845 * Rntc / (Rntc + Rbias)

// ---- Board pins / constants -------------------------------------------------------
static const gpio_num_t PIN_I2C_PWR = GPIO_NUM_1;
static const gpio_num_t PIN_SDA     = GPIO_NUM_2;
static const gpio_num_t PIN_SCL     = GPIO_NUM_42;
static const uint32_t   HALF_US     = 50;      // half bit period -> ~10 kHz
static const uint32_t   STRETCH_US  = 2000;    // max wait for a line to go high

static const float RSNSB_OHM = 0.004f;  // R14
static const float RSNSI_OHM = 0.003f;  // R13
static const float R_EXT_PULLUP = 45300.0f;   // R1/R2
static const float R_INT_PULLUP = 45000.0f;   // ESP32-S3 internal pull-up, nominal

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
    REG_ICHARGE_JEITA_6_5   = 0x27,   // bits 9:5 region 6, 4:0 region 5
    REG_ICHARGE_JEITA_4_3_2 = 0x28,   // bits 14:10 region 4, 9:5 region 3, 4:0 region 2
    REG_CHARGER_CONFIG_BITS = 0x29,
    REG_MAX_CHARGE_TIMER    = 0x30,
    REG_CV_TIMER            = 0x31,
    REG_ABSORB_TIMER        = 0x32,
    REG_EQUALIZE_TIMER      = 0x33,
    REG_CHARGER_STATE       = 0x34,
    REG_CHARGE_STATUS       = 0x35,
    REG_SYSTEM_STATUS       = 0x39,
    REG_VBAT                = 0x3A,
    REG_VIN                 = 0x3B,
    REG_VSYS                = 0x3C,
    REG_IBAT                = 0x3D,
    REG_IIN                 = 0x3E,
    REG_DIE_TEMP            = 0x3F,
    REG_NTC_RATIO           = 0x40,
    REG_JEITA_REGION        = 0x42,
    REG_CHEM_CELLS          = 0x43,
    REG_ICHARGE_DAC         = 0x44,
    REG_VCHARGE_DAC         = 0x45,
    REG_IIN_LIMIT_DAC       = 0x46,
    REG_MEAS_SYS_VALID      = 0x4A,
};

static const uint16_t CFG_SUSPEND_CHARGER   = 1u << 8;
static const uint16_t CFG_FORCE_MEAS_SYS_ON = 1u << 4;
static const uint16_t CCFG_EN_JEITA         = 1u << 0;
static const uint16_t CCFG_EN_C_OVER_X_TERM = 1u << 2;

static const float VBAT_LSB_LI  = 192.264e-6f;
static const float VBAT_LSB_PB  = 128.176e-6f;
static const float VIN_LSB      = 1.648e-3f;
static const float ISENSE_LSB_V = 1.46487e-6f;

// ---- Software (bit-banged) I2C, open-drain --------------------------------------------
static bool g_pullupsInternal = true;

static void lineMode(gpio_num_t p) {
    gpio_reset_pin(p);
    gpio_set_direction(p, GPIO_MODE_INPUT_OUTPUT_OD);  // level 1 = release, 0 = pull low
    gpio_set_pull_mode(p, g_pullupsInternal ? GPIO_PULLUP_ONLY : GPIO_FLOATING);
    gpio_set_level(p, 1);
}

static inline void wait() { delayMicroseconds(HALF_US); }
static inline void sdaLow()  { gpio_set_level(PIN_SDA, 0); }
static inline void sdaRel()  { gpio_set_level(PIN_SDA, 1); }
static inline void sclLow()  { gpio_set_level(PIN_SCL, 0); }
static inline int  sdaRead() { return gpio_get_level(PIN_SDA); }

static bool g_busError = false;

// Release SCL and wait until it really reads high (handles slow edges + stretching).
static void sclRel() {
    gpio_set_level(PIN_SCL, 1);
    uint32_t t0 = micros();
    while (!gpio_get_level(PIN_SCL)) {
        if (micros() - t0 > STRETCH_US) { g_busError = true; return; }
    }
}

static void i2cStart() {           // also used as repeated start
    sdaRel(); wait(); sclRel(); wait();
    sdaLow(); wait(); sclLow(); wait();
}
static void i2cStop() {
    sdaLow(); wait(); sclRel(); wait(); sdaRel(); wait();
}
static void writeBit(int b) {
    if (b) sdaRel(); else sdaLow();
    wait(); sclRel(); wait(); sclLow();
}
static int readBit() {
    sdaRel(); wait(); sclRel();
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
    for (int i = 0; i < 9 && !sdaRead(); ++i) { sclLow(); wait(); sclRel(); wait(); }
    i2cStop();
}

// Failure counters by phase, so we can see WHERE transfers fail.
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

// Plain read with retries (for telemetry, which changes between reads).
static uint16_t rd(uint8_t reg) {
    uint16_t v;
    for (int i = 0; i < 4; ++i) if (readWordOnce(reg, v)) return v;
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

// ---- Rise-time measurement ----------------------------------------------------------
// Pulls the line low, releases it, and counts CPU cycles until the ESP32 reads it
// high (ESP32 input-high threshold is ~0.75 x 3.3 V).
static float measureRiseUs(gpio_num_t p) {
    const uint32_t mhz = getCpuFrequencyMhz();
    uint32_t best = UINT32_MAX;
    for (int i = 0; i < 25; ++i) {
        gpio_set_level(p, 0);
        delayMicroseconds(30);
        noInterrupts();
        uint32_t t0 = ESP.getCycleCount();
        gpio_set_level(p, 1);
        uint32_t dt = 0;
        while (!gpio_get_level(p)) {
            dt = ESP.getCycleCount() - t0;
            if (dt > 500u * mhz) break;   // 500 us timeout
        }
        dt = ESP.getCycleCount() - t0;
        interrupts();
        if (dt < best) best = dt;
        delayMicroseconds(30);
    }
    return best / (float)mhz;
}

static void riseReport() {
    Serial.println("\n---- SDA/SCL rise time (release -> reads HIGH, ~75% of 3.3 V) ----");
    Serial.println("For 100 kHz I2C this should be under ~1.6 us. Pulling SDA low and");
    Serial.println("releasing it with SCL high looks like START/STOP to the LTC4015; that's harmless.");
    bool saved = g_pullupsInternal;
    for (int pass = 0; pass < 2; ++pass) {
        g_pullupsInternal = (pass == 1);
        lineMode(PIN_SDA);
        lineMode(PIN_SCL);
        delay(2);
        float r = g_pullupsInternal ? (R_EXT_PULLUP * R_INT_PULLUP) / (R_EXT_PULLUP + R_INT_PULLUP)
                                    : R_EXT_PULLUP;
        float tSda = measureRiseUs(PIN_SDA);
        float tScl = measureRiseUs(PIN_SCL);
        // t(0->75%) = RC * ln(4)
        Serial.printf("  %-34s SDA %6.2f us (~%4.0f pF)   SCL %6.2f us (~%4.0f pF)\n",
                      g_pullupsInternal ? "R1/R2 + ESP32 internal (~22.6k):" : "R1/R2 45.3k only:",
                      tSda, tSda * 1e-6f / (r * 1.386f) * 1e12f,
                      tScl, tScl * 1e-6f / (r * 1.386f) * 1e12f);
    }
    Serial.println("  (pF = bus capacitance implied by that rise time; >200 us or huge pF means a line");
    Serial.println("   isn't pulling up properly: check R1/R2 values and that IO1 is really high.)");
    Serial.println("----------------------------------------------------------------\n");
    g_pullupsInternal = saved;
    lineMode(PIN_SDA);
    lineMode(PIN_SCL);
}

// ---- Decoding -------------------------------------------------------------------------
struct Chem { const char *name; bool lifepo4; bool leadAcid; bool programmable; };

static Chem decodeChem(uint8_t c) {
    switch (c) {
        case 0: return {"Li-ion, programmable (VCHARGE_SETTING)", false, false, true};
        case 1: return {"Li-ion, fixed 4.2 V/cell", false, false, false};
        case 2: return {"Li-ion, fixed 4.1 V/cell", false, false, false};
        case 3: return {"Li-ion, fixed 4.0 V/cell", false, false, false};
        case 4: return {"LiFePO4, programmable (VCHARGE_SETTING)", true, false, true};
        case 5: return {"LiFePO4, fixed fast charge (3.8 absorb / 3.6 V/cell)", true, false, false};
        case 6: return {"LiFePO4, fixed standard (3.6 V/cell)", true, false, false};
        case 7: return {"LEAD-ACID, fixed (2.2 CV / 2.4 absorb / 2.6 equalize V/cell)", false, true, false};
        case 8: return {"LEAD-ACID, programmable", false, true, true};
        default: return {"UNKNOWN chemistry code", false, false, false};
    }
}

static float vchargePerCell(const Chem &ch, uint16_t code) {
    if (ch.leadAcid) return 2.0f + (code & 0x3F) / 105.0f;
    if (ch.lifepo4)  return 3.4125f + (code & 0x1F) / 80.0f;
    return 3.8125f + (code & 0x1F) / 80.0f;
}

// Charge current <-> ICHARGE_TARGET code: I = (code + 1) * 1 mV / RSNSB.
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

static void printBits(uint16_t v, const char *const names[16]) {
    bool any = false;
    for (int b = 15; b >= 0; --b)
        if ((v & (1u << b)) && names[b]) { Serial.printf(" %s", names[b]); any = true; }
    if (!any) Serial.print(" (none)");
}

static const char *const CHARGER_STATE_BITS[16] = {
    "bat_short_fault", "bat_missing_fault", "max_charge_time_fault", "c_over_x_term",
    "timer_term", "ntc_pause", "cc_cv_charge", "precharge",
    "CHARGER_SUSPENDED", "absorb_charge", "equalize_charge", nullptr,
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

static void printStats() {
    Serial.printf("I2C stats: ok=%lu  NACK addr-write=%lu  NACK register=%lu  NACK addr-read=%lu  "
                  "NACK write-data=%lu  bus-stuck=%lu\n",
                  (unsigned long)nOk, (unsigned long)nackAddrW, (unsigned long)nackReg,
                  (unsigned long)nackAddrR, (unsigned long)nackData, (unsigned long)nBusErr);
}

// ---- Charge settings + safety ----------------------------------------------------------
static bool g_alarm = false;   // latched by the safety monitor, cleared with 'g'

// Applies charge current, C/x threshold, and C/x + JEITA enable. Only writes what differs.
// verbose = print even if nothing changed (start-up and +/- commands).
static bool applyChargeSettings(bool verbose) {
    g_readFail = false;
    bool s0, s1, s2, s3, s4;

    // Settings can only be written in Li-ion programmable (chemistry code 0).
    uint16_t cc = rdStable(REG_CHEM_CELLS, s0);
    if (!s0) {
        if (verbose) Serial.println("!! could not read CHEM_CELLS reliably; nothing written.");
        return false;
    }
    const uint8_t chemC = (cc >> 8) & 0x0F;
    g_fixedChem = (chemC == 1);
    if (g_fixedChem && ALLOW_FIXED_CHEM_ON_BENCH) {
        static bool warnedBench = false;
        if (verbose || !warnedBench) {
            Serial.printf("** BENCH MODE: Li-ion 4.2 V FIXED. Charge-current setting is ignored (chip aims for 8 A),\n"
                          "** C/x termination is off. The BENCH SUPPLY LIMIT is the only current limit.\n"
                          "** Firmware safety cut-off is active: VBAT > %.2f V, IBAT > %.1f A, NTC > %.0f C or < %.0f C.\n",
                          SAFE_VBAT_MAX_V, FIXED_IBAT_ALARM_A, SAFE_TEMP_MAX_C, SAFE_TEMP_MIN_C);
            warnedBench = true;
        }
        return true;   // nothing writable; don't hold the charger
    }
    if (chemC != 0) {
        static bool warned = false;
        if (verbose || !warned) {
            Serial.printf("!! Chemistry is '%s'. The LTC4015 ignores charge-setting writes in fixed\n"
                          "!! chemistries, so the current stays at 8 A. Re-jumper CHEM1 = L, CHEM0 = L\n"
                          "!! (Li-ion programmable), then power-cycle the board.\n", decodeChem(chemC).name);
            warned = true;
        }
        return false;
    }

    const uint16_t code  = ichargeCode(g_chargeA);
    const uint16_t wantJ65  = (uint16_t)((code << 5) | code);                 // regions 6, 5
    const uint16_t wantJ432 = (uint16_t)((code << 10) | (code << 5) | code);  // regions 4, 3, 2
    const uint16_t wantT = cOverXCode(ichargeAmps(code) * TERM_FRACTION);
    uint16_t curJ65  = rdStable(REG_ICHARGE_JEITA_6_5, s1);
    uint16_t curJ432 = rdStable(REG_ICHARGE_JEITA_4_3_2, s2);
    uint16_t curT    = rdStable(REG_C_OVER_X_THRESHOLD, s3);
    uint16_t curC    = rdStable(REG_CHARGER_CONFIG_BITS, s4);
    if (!(s1 && s2 && s3 && s4)) {
        if (verbose) Serial.println("!! could not read charge settings reliably; nothing written.");
        return false;
    }
    const uint16_t wantC = (curC & 0x0007) | CCFG_EN_C_OVER_X_TERM | CCFG_EN_JEITA;

    bool changed = false, ok = true;
    if ((curJ65 & 0x03FF) != wantJ65)   { changed = true; if (!writeAndVerify(REG_ICHARGE_JEITA_6_5, wantJ65, 0x03FF)) ok = false; }
    if ((curJ432 & 0x7FFF) != wantJ432) { changed = true; if (!writeAndVerify(REG_ICHARGE_JEITA_4_3_2, wantJ432, 0x7FFF)) ok = false; }
    if (curT != wantT)                  { changed = true; if (!writeAndVerify(REG_C_OVER_X_THRESHOLD, wantT)) ok = false; }
    if ((curC & 0x0007) != wantC)       { changed = true; if (!writeAndVerify(REG_CHARGER_CONFIG_BITS, wantC, 0x0007)) ok = false; }
    const uint16_t wantI = code;
    if (changed) writeWordOnce(REG_ICHARGE_TARGET, wantI);  // JEITA overrides this; written for consistency

    if (changed && !verbose)
        Serial.println("!! charge settings had reset (did the LTC4015 lose power?). Re-applying:");
    if (changed || verbose)
        Serial.printf(">> charge settings %s: charge current %.2f A (ICHARGE_TARGET %u), "
                      "stop at %.3f A (C/x on), JEITA on\n",
                      ok ? "OK" : "WRITE FAILED", ichargeAmps(wantI), wantI, cOverXAmps(wantT));
    return ok;
}

static bool setSuspend(bool on) {
    bool s;
    g_readFail = false;
    uint16_t cfg = rdStable(REG_CONFIG_BITS, s);
    if (!s) return false;
    uint16_t want = on ? (uint16_t)(cfg | CFG_SUSPEND_CHARGER) : (uint16_t)(cfg & ~CFG_SUSPEND_CHARGER);
    if (want == cfg) return true;
    return writeAndVerify(REG_CONFIG_BITS, want);
}

static void tripAlarm(const char *why) {
    bool wasAlarm = g_alarm;
    g_alarm = true;
    bool ok = setSuspend(true);
    if (!wasAlarm) {
        Serial.println("\n##################################################################");
        Serial.printf ("## SAFETY ALARM: %s\n", why);
        Serial.printf ("## Charger %s. Check the cell before typing 'g' to resume.\n",
                       ok ? "SUSPENDED" : "SUSPEND FAILED - REMOVE INPUT POWER NOW");
        Serial.println("##################################################################\n");
    }
}

static void safetyCheck(float vbat, float ibat, float tC, const char *ntcStatus) {
    char why[96];
    const float iSet = ichargeAmps(ichargeCode(g_chargeA));
    const float iTrip = g_fixedChem ? FIXED_IBAT_ALARM_A : iSet * 1.3f + 0.1f;
    if (vbat > SAFE_VBAT_MAX_V)
        snprintf(why, sizeof why, "VBAT %.3f V is above %.2f V", vbat, SAFE_VBAT_MAX_V);
    else if (ibat > iTrip)
        snprintf(why, sizeof why, "IBAT %.2f A is above the %.2f A trip", ibat, iTrip);
    else if (!ntcStatus && tC > SAFE_TEMP_MAX_C)
        snprintf(why, sizeof why, "NTC %.1f C is above %.0f C", tC, SAFE_TEMP_MAX_C);
    else if (!ntcStatus && tC < SAFE_TEMP_MIN_C)
        snprintf(why, sizeof why, "NTC %.1f C is below %.0f C", tC, SAFE_TEMP_MIN_C);
    else
        return;
    tripAlarm(why);
}

// Applies the settings; if they can't be verified, holds the charger suspended so it can
// never run at the 8 A default. Releases the hold once the settings verify.
static bool g_settingsHold = false;

static void enforceSettings(bool verbose) {
    bool ok = applyChargeSettings(verbose);
    if (!ok) {
        bool held = setSuspend(true);
        if (!g_settingsHold || verbose)
            Serial.printf("!! Charger %s until the charge settings apply.\n",
                          held ? "HELD SUSPENDED" : "COULD NOT BE SUSPENDED - do not connect a cell");
        g_settingsHold = true;
    } else if (g_settingsHold) {
        g_settingsHold = false;
        if (!g_alarm) {
            bool rel = setSuspend(false);
            Serial.printf(">> settings verified, charger %s\n", rel ? "released" : "release FAILED");
        }
    }
}

// ---- Reports -------------------------------------------------------------------------------
static void fullDump() {
    g_readFail = false;
    bool st1, st2, st3, st4, st5, st6;
    uint16_t sys  = rdStable(REG_SYSTEM_STATUS, st1);
    uint16_t cc   = rdStable(REG_CHEM_CELLS, st2);
    uint16_t cst  = rdStable(REG_CHARGER_STATE, st3);
    uint16_t cs   = rdStable(REG_CHARGE_STATUS, st4);
    uint16_t cfg  = rdStable(REG_CONFIG_BITS, st5);
    uint16_t ccfg = rdStable(REG_CHARGER_CONFIG_BITS, st6);
    uint8_t chemC = (cc >> 8) & 0x0F, cells = cc & 0x0F;
    Chem chem = decodeChem(chemC);
    const char *U = " [UNSTABLE READ]";

    Serial.println("\n================ LTC4015 FULL DUMP ================");
    Serial.printf("CHEM_CELLS     0x%04X%s -> chemistry %u = %s\n", cc, st2 ? "" : U, chemC, chem.name);
    Serial.printf("                         cells = %u\n", cells);
    Serial.printf("SYSTEM_STATUS  0x%04X%s ->", sys, st1 ? "" : U); printBits(sys, SYSTEM_STATUS_BITS); Serial.println();
    Serial.printf("CHARGER_STATE  0x%04X%s ->", cst, st3 ? "" : U); printBits(cst, CHARGER_STATE_BITS); Serial.println();
    Serial.printf("CHARGE_STATUS  0x%04X%s ->", cs, st4 ? "" : U); printBits(cs, CHARGE_STATUS_BITS); Serial.println();
    Serial.printf("CONFIG_BITS    0x%04X%s ->", cfg, st5 ? "" : U); printBits(cfg, CONFIG_BITS_NAMES); Serial.println();
    Serial.printf("CHARGER_CONFIG 0x%04X%s -> en_jeita=%u en_lead_acid_temp_comp=%u en_c_over_x_term=%u\n",
                  ccfg, st6 ? "" : U, ccfg & 1, (ccfg >> 1) & 1, (ccfg >> 2) & 1);

    if (sys & (1u << 8))
        Serial.println("  !! CELL_COUNT_ERR: CELLS0/1/2 jumpers are an invalid combination -> charger is held SUSPENDED.");
    if (!(sys & (1u << 13)))
        Serial.println("  !! charger_enabled = 0: the LTC4015 is NOT charging the battery right now.");

    bool s;
    uint16_t vset = rdStable(REG_VCHARGE_SETTING, s);
    uint16_t vdac = rdStable(REG_VCHARGE_DAC, s);
    Serial.printf("VCHARGE_SETTING 0x%04X -> %.4f V/cell x %u = %.3f V%s\n", vset, vchargePerCell(chem, vset),
                  cells, vchargePerCell(chem, vset) * cells, chem.programmable ? "" : "  (ignored: fixed chemistry)");
    Serial.printf("VCHARGE_DAC     0x%04X -> %.4f V/cell x %u = %.3f V   <- ACTUAL charge target\n",
                  vdac, vchargePerCell(chem, vdac), cells, vchargePerCell(chem, vdac) * cells);
    if (chem.leadAcid)
        Serial.println("  !! Lead-acid mode: absorb/equalize go up to 2.6 V/cell. Wrong for a lithium pack.");

    uint16_t iset = rdStable(REG_ICHARGE_TARGET, s);
    uint16_t idac = rdStable(REG_ICHARGE_DAC, s);
    Serial.printf("ICHARGE_TARGET  0x%04X -> %.2f A    ICHARGE_DAC 0x%04X -> %.2f A (actual limit)\n",
                  iset, ichargeAmps(iset), idac, ichargeAmps(idac));
    uint16_t ilim = rdStable(REG_IIN_LIMIT_SETTING, s);
    uint16_t idl  = rdStable(REG_IIN_LIMIT_DAC, s);
    Serial.printf("IIN_LIMIT_SET   0x%04X -> %.2f A    IIN_LIMIT_DAC 0x%04X -> %.2f A\n",
                  ilim, ((ilim & 0x3F) + 1) * 0.5e-3f / RSNSI_OHM, idl, ((idl & 0x3F) + 1) * 0.5e-3f / RSNSI_OHM);
    uint16_t cox = rdStable(REG_C_OVER_X_THRESHOLD, s);
    Serial.printf("VIN_UVCL_SET    0x%04X   C_OVER_X_THR 0x%04X -> stops at %.3f A\n",
                  rdStable(REG_VIN_UVCL_SETTING, s), cox, cOverXAmps(cox));
    Serial.printf("MAX_CV_TIME %u s  MAX_CHARGE_TIME %u s  | timers: charge %u, CV %u, absorb %u, equalize %u s\n",
                  rdStable(REG_MAX_CV_TIME, s), rdStable(REG_MAX_CHARGE_TIME, s), rd(REG_MAX_CHARGE_TIMER),
                  rd(REG_CV_TIMER), rd(REG_ABSORB_TIMER), rd(REG_EQUALIZE_TIMER));
    uint16_t ntc = rd(REG_NTC_RATIO);
    const char *ntcStatus;
    float tC = ntcTempC(ntc, &ntcStatus);
    if (ntcStatus) Serial.printf("JEITA_REGION %u   NTC_RATIO %u -> thermistor %s\n", rd(REG_JEITA_REGION), ntc, ntcStatus);
    else           Serial.printf("JEITA_REGION %u   NTC_RATIO %u -> thermistor %.1f C\n", rd(REG_JEITA_REGION), ntc, tC);
    uint16_t j65 = rdStable(REG_ICHARGE_JEITA_6_5, s), j432 = rdStable(REG_ICHARGE_JEITA_4_3_2, s);
    Serial.printf("ICHARGE_JEITA regions 2..6: %.2f %.2f %.2f %.2f %.2f A\n",
                  ichargeAmps(j432 & 0x1F), ichargeAmps((j432 >> 5) & 0x1F), ichargeAmps((j432 >> 10) & 0x1F),
                  ichargeAmps(j65 & 0x1F), ichargeAmps((j65 >> 5) & 0x1F));
    Serial.printf("Firmware: charge current %.2f A, settings %s, safety alarm %s\n",
                  ichargeAmps(ichargeCode(g_chargeA)),
                  g_settingsHold ? "NOT APPLIED (charger held suspended)" : "applied",
                  g_alarm ? "LATCHED (type 'g' to clear)" : "clear");
    if (g_readFail) Serial.println("!! Some reads failed or were unstable (marked above / shown as 0).");
    printStats();
    Serial.println("===================================================\n");
}

static void telemetryLine() {
    g_readFail = false;
    uint16_t valid = rd(REG_MEAS_SYS_VALID);
    uint16_t cc    = rd(REG_CHEM_CELLS);
    Chem chem = decodeChem((cc >> 8) & 0x0F);
    uint8_t cells = cc & 0x0F;
    float lsb = chem.leadAcid ? VBAT_LSB_PB : VBAT_LSB_LI;
    int16_t vbat = (int16_t)rd(REG_VBAT), vin = (int16_t)rd(REG_VIN), vsys = (int16_t)rd(REG_VSYS);
    int16_t ibat = (int16_t)rd(REG_IBAT), iin = (int16_t)rd(REG_IIN), tdie = (int16_t)rd(REG_DIE_TEMP);
    uint16_t ntc = rd(REG_NTC_RATIO), idac = rd(REG_ICHARGE_DAC);
    uint16_t vdac = rd(REG_VCHARGE_DAC), st = rd(REG_CHARGER_STATE), cs = rd(REG_CHARGE_STATUS);
    if (g_readFail) { Serial.print("(telemetry skipped: I2C read failed) "); printStats(); return; }

    const float vPack = vbat * lsb * cells;
    const float iBat  = ibat * ISENSE_LSB_V / RSNSB_OHM;
    const char *ntcStatus;
    const float tC = ntcTempC(ntc, &ntcStatus);
    char ntcStr[16];
    if (ntcStatus) snprintf(ntcStr, sizeof ntcStr, "%s", ntcStatus);
    else           snprintf(ntcStr, sizeof ntcStr, "%.1fC", tC);

    Serial.printf("VIN %5.2fV  VSYS %5.2fV  VBAT %5.3fV  IBAT %+6.3fA (set %.2fA, chip %.2fA)  IIN %+6.3fA  "
                  "NTC %s  die %4.1fC  target %.3fV |",
                  vin * VIN_LSB, vsys * VIN_LSB, vPack, iBat, ichargeAmps(ichargeCode(g_chargeA)), ichargeAmps(idac),
                  iin * ISENSE_LSB_V / RSNSI_OHM, ntcStr, (tdie - 12010) / 45.6f,
                  vchargePerCell(chem, vdac) * cells);
    printBits(st, CHARGER_STATE_BITS);
    Serial.print(" /");
    printBits(cs, CHARGE_STATUS_BITS);
    if (g_alarm) Serial.print("   [ALARM LATCHED]");
    if (!(valid & 1)) { Serial.println("   [STALE: measurement system off - type 'm']"); return; }
    Serial.println();

    safetyCheck(vPack, iBat, tC, ntcStatus);
}

static void toggleConfigBit(uint16_t mask, const char *name) {
    bool s;
    g_readFail = false;
    uint16_t before = rdStable(REG_CONFIG_BITS, s);
    if (!s) { Serial.println("  could not read CONFIG_BITS reliably; not writing."); return; }
    uint16_t after = before ^ mask;
    if (!writeWordOnce(REG_CONFIG_BITS, after)) { Serial.println("  write FAILED"); return; }
    uint16_t check = rdStable(REG_CONFIG_BITS, s);
    Serial.printf(">> WROTE CONFIG_BITS: 0x%04X -> 0x%04X (readback 0x%04X%s)  %s is now %s\n",
                  before, after, check, s ? "" : ", unstable", name, (check & mask) ? "ON" : "OFF");
}

static void help() {
    Serial.println("Commands: + / - = charge current up/down 0.25 A, g = clear alarm and resume,");
    Serial.println("          s = toggle suspend_charger, d = full dump, m = toggle force_meas_sys_on,");
    Serial.println("          r = re-measure rise time, h = help");
}

static void onChargerFound() {
    enforceSettings(true);
    fullDump();
    if (g_settingsHold) {
        Serial.println("NOT READY: fix the line marked !! above before connecting a cell.");
        return;
    }
    Serial.println("READY. To charge a cell:");
    Serial.println("  1. Keep 12 V on the solar input (J2), bench limit ~0.5 A, and confirm the");
    Serial.println("     '>> charge settings OK' line above shows the current you want.");
    Serial.println("  2. Connect the cell THROUGH its protection board, + and - checked with a meter.");
    Serial.println("  3. Watch VBAT rise, IBAT hold near the setting, then taper once VBAT reaches 4.2 V.");
}

// ---- Arduino ------------------------------------------------------------------------------------
static bool chargerFound = false;

void powerSetup() {
    Serial.begin(115200);
    delay(1500);
    Serial.println("\n=== walter-link LTC4015 charger test rev5 (software I2C ~10 kHz) ===");

    gpio_reset_pin(PIN_I2C_PWR);
    gpio_set_direction(PIN_I2C_PWR, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_I2C_PWR, 1);
    delay(20);
    Serial.println("IO1 (I2C_BUSPOW) driven HIGH: LTC4015 DVCC + pull-ups R1/R2 powered.");

    lineMode(PIN_SDA);
    lineMode(PIN_SCL);
    delay(2);
    Serial.printf("Idle levels: SDA(IO2)=%s  SCL(IO42)=%s\n",
                  gpio_get_level(PIN_SDA) ? "HIGH" : "LOW", gpio_get_level(PIN_SCL) ? "HIGH" : "LOW");

    riseReport();
    busRecover();

    int acks = 0;
    for (int i = 0; i < 20; ++i) acks += probe() ? 1 : 0;
    Serial.printf("Address 0x68 probe: %d/20 ACKs\n", acks);
    chargerFound = acks > 0;
    if (chargerFound) onChargerFound();
    else Serial.println("LTC4015 not answering. Check 12 V on J2 and the GND link. Retrying every 5 s.");
    help();
}

void powerLog() {
//    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == 'd') fullDump();
        else if (c == 'm') toggleConfigBit(CFG_FORCE_MEAS_SYS_ON, "force_meas_sys_on");
        else if (c == 's') toggleConfigBit(CFG_SUSPEND_CHARGER, "suspend_charger");
        else if (c == 'r') riseReport();
        else if (c == 'h') help();
        else if (c == '+' || c == '-') {
            float next = g_chargeA + (c == '+' ? CHARGE_STEP_A : -CHARGE_STEP_A);
            if (next < CHARGE_MIN_A) next = CHARGE_MIN_A;
            if (next > CHARGE_MAX_A) next = CHARGE_MAX_A;
            g_chargeA = next;
            enforceSettings(true);
        }
        else if (c == 'g') {
            g_alarm = false;
            if (g_settingsHold) {
                Serial.println(">> alarm cleared, but the charger stays held until the charge settings apply.");
            } else {
                bool ok = setSuspend(false);
                Serial.printf(">> alarm cleared, charger %s\n", ok ? "resumed" : "resume FAILED");
            }
        }
//    }

    static uint32_t last = 0;
    if (millis() - last >= (chargerFound ? 2000u : 5000u)) {
        last = millis();
        if (chargerFound) {
            enforceSettings(false);             // re-applies if the chip reset; holds suspended if it can't
            if (g_alarm) setSuspend(true);      // keep a latched alarm enforced across chip resets
            telemetryLine();
        } else if (probe()) {
            chargerFound = true;
            onChargerFound();
        }
    }
}