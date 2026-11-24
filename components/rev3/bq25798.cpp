// bq25798.cpp - see bq25798.h.
//
// Step names (A0..A14) are the ones in the rev 3 bring-up specification.
//
// 16-bit registers are two bytes with the most significant byte at the lower
// address. No transaction carries more than two data bytes.

#include "bq25798.h"
#include "ntc.h"

#include <cmath>
#include <cstdio>
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// ---- Pins ---------------------------------------------------------------------------
static const gpio_num_t PIN_BUSPOW = GPIO_NUM_1;    // supplies the I2C pull-ups
static const gpio_num_t PIN_SDA    = GPIO_NUM_2;
static const gpio_num_t PIN_SCL    = GPIO_NUM_42;
static const gpio_num_t PIN_CE     = GPIO_NUM_8;    // charger CE, low = charging enabled (1 M pull-up on the board)

static const uint8_t BQ_ADDR = 0x6B;

// ---- Registers (hex, as in the datasheet) -------------------------------------------
static const uint8_t REG_VSYSMIN  = 0x00;
static const uint8_t REG_VREG     = 0x01;   // 16-bit, 10 mV per count
static const uint8_t REG_ICHG     = 0x03;   // 16-bit, 10 mA per count
static const uint8_t REG_ITERM    = 0x09;
static const uint8_t REG_RECHARGE = 0x0A;   // bits 7:6 cell count (never changed), bits 3:0 written
static const uint8_t REG_CTRL0    = 0x0F;
static const uint8_t REG_CTRL1    = 0x10;   // bits 2:0 watchdog
static const uint8_t REG_CTRL3    = 0x12;
static const uint8_t REG_MPPT     = 0x15;
static const uint8_t REG_TEMP     = 0x16;
static const uint8_t REG_NTC0     = 0x17;
static const uint8_t REG_NTC1     = 0x18;
static const uint8_t REG_STATUS0  = 0x1B;   // bit 3 power good
static const uint8_t REG_STATUS1  = 0x1C;   // bits 7:5 charge state
static const uint8_t REG_STATUS3  = 0x1E;   // bit 5 measurement done, bit 4 minimum system voltage regulation
static const uint8_t REG_STATUS4  = 0x1F;   // bits 3:0 temperature zone
static const uint8_t REG_FAULT0   = 0x20;
static const uint8_t REG_FAULT1   = 0x21;
static const uint8_t REG_ADC_CTRL = 0x2E;
static const uint8_t REG_IBAT_ADC = 0x33;   // 16-bit signed, 1 mA
static const uint8_t REG_VIN_ADC  = 0x35;   // 16-bit, 1 mV
static const uint8_t REG_VBAT_ADC = 0x3B;   // 16-bit, 1 mV
static const uint8_t REG_VSYS_ADC = 0x3D;   // 16-bit, 1 mV
static const uint8_t REG_TS_ADC   = 0x3F;   // 16-bit, 0.0976563 % of REGN
static const uint8_t REG_TDIE_ADC = 0x41;   // 16-bit signed, 0.5 C
static const uint8_t REG_PART     = 0x48;
static const uint8_t REG_LAST     = 0x48;

static const uint8_t  PART_ID       = 0x19;
static const uint16_t VREG_3V60     = 0x0168;   // 3.60 V. Never higher.
static const uint16_t ICHG_0A3      = 0x001E;   // 0.3 A, for a cell below 2.9 V
static const uint16_t ICHG_1A0      = 0x0064;   // 1 A. Never higher.
static const uint8_t  CTRL0_CHARGE  = 0xA2;
static const uint8_t  CTRL0_NO_CHG  = 0x82;
static const uint8_t  ADC_ONE_SHOT  = 0xC0;
static const uint8_t  ADC_OFF       = 0x40;

// ---- Limits ---------------------------------------------------------------------------
static const float CHARGE_MIN_C = 10.0f;
static const float CHARGE_MAX_C = 45.0f;
static const int   LOW_CELL_MV  = 2900;     // below this the charge current is 0.3 A
static const int   HIGH_CELL_MV = 3700;     // above the 3.60 V limit by more than measurement error: do not charge
static const int   ADC_WAIT_MS  = 400;
static const int   GUARD_MEASURE_EVERY = 6; // guard calls between temperature checks while charging

// ---- State ------------------------------------------------------------------------------
static SemaphoreHandle_t s_lock = nullptr;
static bool     s_busOn = false;
static bool     s_present = false;
static bool     s_settingsOk = false;
static bool     s_ceLow = false;
static bool     s_quiet = false;            // no step lines (repeated measurements)
static uint16_t s_ichg = ICHG_0A3;          // charge current chosen by the last init
static uint8_t  s_ctrl0 = CTRL0_NO_CHG;     // what register 0x0F was last set to

struct Lock {
    Lock()  { xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGiveRecursive(s_lock); }
};

// ---- CE pin ----------------------------------------------------------------------------
static void ceHigh()
{
    gpio_set_level(PIN_CE, 1);
    s_ceLow = false;
}

static void ceLow()
{
    gpio_set_level(PIN_CE, 0);
    s_ceLow = true;
}

// gpio_config() sets a pin up as a plain GPIO, but logs a "conflict" warning
// every time it is used on the same pin again. So it is used once per pin, and
// later changes only touch the direction and the pulls.
static uint64_t s_pinsSetUp = 0;

static void pinSetUp(int pin, gpio_mode_t mode)
{
    const uint64_t bit = 1ULL << pin;
    if (!(s_pinsSetUp & bit)) {
        s_pinsSetUp |= bit;
        gpio_config_t cfg = {};
        cfg.pin_bit_mask = bit;
        cfg.mode = mode;
        cfg.pull_up_en = GPIO_PULLUP_DISABLE;       // never an internal pull on these pins
        cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        cfg.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&cfg);
        return;
    }
    gpio_set_direction(static_cast<gpio_num_t>(pin), mode);
    gpio_set_pull_mode(static_cast<gpio_num_t>(pin), GPIO_FLOATING);
}

static void pinFloat(gpio_num_t pin)
{
    pinSetUp(pin, GPIO_MODE_INPUT);
}

static void pinOutput(gpio_num_t pin, int level, gpio_mode_t mode = GPIO_MODE_OUTPUT)
{
    gpio_set_level(pin, level);     // level first, so the pin never shows the other one
    pinSetUp(pin, mode);
    gpio_set_level(pin, level);
}

void bqPinsSafe()
{
    if (s_lock == nullptr) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }
    // A pin held through deep sleep keeps its old level until the hold is
    // released, so the safe level is set up first.
    pinOutput(PIN_CE, 1);
    gpio_hold_dis(PIN_CE);
    s_ceLow = false;

    pinOutput(PIN_BUSPOW, 0);
    gpio_hold_dis(PIN_BUSPOW);
    pinFloat(PIN_SDA);
    pinFloat(PIN_SCL);
    s_busOn = false;
    s_present = false;
    s_settingsOk = false;
}

// ---- I2C (bit-banged, open-drain, about 40 kHz) --------------------------------------------
// Waits for each rising edge, so it works whatever the pull-up strength is.
static const uint32_t HALF_US = 10;
static const uint32_t STRETCH_US = 2000;
static bool s_busError = false;

static inline void halfBit() { esp_rom_delay_us(HALF_US); }
static inline void sdaLow()  { gpio_set_level(PIN_SDA, 0); }
static inline void sdaRel()  { gpio_set_level(PIN_SDA, 1); }
static inline void sclLow()  { gpio_set_level(PIN_SCL, 0); }

static void sclRel()
{
    gpio_set_level(PIN_SCL, 1);
    int64_t t0 = esp_timer_get_time();
    while (!gpio_get_level(PIN_SCL)) {
        if (esp_timer_get_time() - t0 > STRETCH_US) { s_busError = true; return; }
    }
}

static void i2cStart() { sdaRel(); halfBit(); sclRel(); halfBit(); sdaLow(); halfBit(); sclLow(); halfBit(); }
static void i2cStop()  { sdaLow(); halfBit(); sclRel(); halfBit(); sdaRel(); halfBit(); }

static void writeBit(int b)
{
    if (b) sdaRel(); else sdaLow();
    halfBit(); sclRel(); halfBit(); sclLow();
}

static int readBit()
{
    sdaRel(); halfBit(); sclRel();
    esp_rom_delay_us(HALF_US / 2);
    int b = gpio_get_level(PIN_SDA);
    esp_rom_delay_us(HALF_US / 2);
    sclLow();
    return b;
}

static bool writeByte(uint8_t v)
{
    for (int i = 7; i >= 0; --i) writeBit((v >> i) & 1);
    return readBit() == 0;      // ACK
}

static uint8_t readByte(bool ack)
{
    uint8_t v = 0;
    for (int i = 0; i < 8; ++i) v = static_cast<uint8_t>((v << 1) | (readBit() & 1));
    writeBit(ack ? 0 : 1);
    return v;
}

static void busRecover()
{
    sdaRel();
    for (int i = 0; i < 9 && !gpio_get_level(PIN_SDA); ++i) { sclLow(); halfBit(); sclRel(); halfBit(); }
    i2cStop();
}

static void busOn()
{
    if (s_busOn) {
        return;
    }
    pinOutput(PIN_BUSPOW, 1);
    vTaskDelay(pdMS_TO_TICKS(2));           // at least 1 ms for the pull-ups
    pinOutput(PIN_SDA, 1, GPIO_MODE_INPUT_OUTPUT_OD);
    pinOutput(PIN_SCL, 1, GPIO_MODE_INPUT_OUTPUT_OD);
    esp_rom_delay_us(200);
    busRecover();
    s_busOn = true;
}

static void busOff()
{
    pinFloat(PIN_SDA);
    pinFloat(PIN_SCL);
    pinOutput(PIN_BUSPOW, 0);
    s_busOn = false;
}

// One or two bytes starting at `reg`.
static bool rawRead(uint8_t reg, uint8_t* data, int count)
{
    if (!s_busOn || count < 1 || count > 2) {
        return false;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        s_busError = false;
        i2cStart();
        if (s_busError) {       // a line is stuck low (no pull-ups): no point clocking a whole transfer
            return false;
        }
        bool ok = writeByte(static_cast<uint8_t>(BQ_ADDR << 1)) && writeByte(reg);
        if (ok) {
            i2cStart();
            ok = writeByte(static_cast<uint8_t>((BQ_ADDR << 1) | 1));
        }
        if (ok) {
            for (int i = 0; i < count; ++i) data[i] = readByte(i < count - 1);
        }
        i2cStop();
        if (s_busError) { busRecover(); ok = false; }
        if (ok) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return false;
}

// One or two bytes starting at `reg`. Only bqWrite() may call this.
static bool rawWrite(uint8_t reg, const uint8_t* data, int count)
{
    if (!s_busOn || count < 1 || count > 2) {
        return false;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        s_busError = false;
        i2cStart();
        if (s_busError) {
            return false;
        }
        bool ok = writeByte(static_cast<uint8_t>(BQ_ADDR << 1)) && writeByte(reg);
        for (int i = 0; ok && i < count; ++i) ok = writeByte(data[i]);
        i2cStop();
        if (s_busError) { busRecover(); ok = false; }
        if (ok) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return false;
}

static bool rd8(uint8_t reg, uint8_t& value)
{
    return rawRead(reg, &value, 1);
}

static bool rd16(uint8_t reg, uint16_t& value)
{
    uint8_t b[2];
    if (!rawRead(reg, b, 2)) {
        return false;
    }
    value = static_cast<uint16_t>((b[0] << 8) | b[1]);      // most significant byte first
    return true;
}

// ---- The only way to write to the charger -------------------------------------------------
// Refuses anything that is not on the allowlist, writes, reads back and
// compares. `ignore` bits change by themselves and are left out of the compare.
// bytes = 1 or 2. Returns true only if the read-back matches.
static bool bqWrite(uint8_t reg, uint16_t value, int bytes, const char* what)
{
    bool allowed = false;
    uint8_t ignore = 0;
    if (bytes == 2) {
        allowed = (reg == REG_VREG && value == VREG_3V60) ||
                  (reg == REG_ICHG && (value == ICHG_0A3 || value == ICHG_1A0));
    } else if (bytes == 1 && value <= 0xFF) {
        switch (reg) {
            case REG_VSYSMIN:  allowed = value == 0x02; break;
            case REG_ITERM:    allowed = value == 0x25; break;
            case REG_RECHARGE: {
                // Only bits 3:0 may change (to 0101), and only for a one-cell setting.
                uint8_t now;
                allowed = rd8(REG_RECHARGE, now) && (now & 0xC0) == 0 &&
                          value == static_cast<uint8_t>((now & 0xF0) | 0x05);
                break;
            }
            case REG_CTRL0:    allowed = value == CTRL0_CHARGE || value == CTRL0_NO_CHG; ignore = 0x0C; break;
            case REG_CTRL1:    allowed = value == 0x80; ignore = 0x08; break;
            case REG_CTRL3:    allowed = value == 0x10 || value == 0x90; ignore = 0x80; break;
            case REG_MPPT:     allowed = value == 0xAB; ignore = 0x01; break;
            case REG_NTC0:     allowed = value == 0x12; break;
            case REG_ADC_CTRL: allowed = value == ADC_ONE_SHOT || value == ADC_OFF; ignore = 0x80; break;
            default: break;
        }
    }
    const int digits = bytes * 2;
    if (!allowed) {
        printf("  REFUSED: 0x%02X = 0x%0*X is not an allowed write (%s)\n", reg, digits, value, what);
        return false;
    }

    uint8_t out[2];
    if (bytes == 2) {
        out[0] = static_cast<uint8_t>(value >> 8);
        out[1] = static_cast<uint8_t>(value & 0xFF);
    } else {
        out[0] = static_cast<uint8_t>(value);
    }
    if (!rawWrite(reg, out, bytes)) {
        printf("  FAIL  %s: write 0x%02X = 0x%0*X not acknowledged\n", what, reg, digits, value);
        return false;
    }

    uint16_t back = 0;
    bool read;
    if (bytes == 2) {
        read = rd16(reg, back);
    } else {
        uint8_t b = 0;
        read = rd8(reg, b);
        back = b;
    }
    const uint16_t mask = static_cast<uint16_t>(~ignore);
    const bool match = read && (back & mask) == (value & mask);
    if (!s_quiet || !match) {
        if (!read) {
            printf("  FAIL  %s: 0x%02X = 0x%0*X written, read-back failed\n", what, reg, digits, value);
        } else {
            printf("  %s  %s: 0x%02X = 0x%0*X, reads 0x%0*X\n", match ? "ok  " : "FAIL", what, reg,
                   digits, value, digits, back);
        }
    }
    return match;
}

// ---- Measurement (A9) ----------------------------------------------------------------------
const char* bqChargeStateName(uint8_t state)
{
    switch (state) {
        case 0: return "not charging";
        case 1: return "trickle";
        case 2: return "pre-charge";
        case 3: return "fast";
        case 4: return "taper";
        case 6: return "top-off";
        case 7: return "done";
        default: return "reserved";
    }
}

static bool measureLocked(BqMeas& m)
{
    m = {};
    m.boardC = NAN;
    m.dieC = NAN;
    if (!s_present) {
        return false;
    }

    bool done = false;
    if (bqWrite(REG_ADC_CTRL, ADC_ONE_SHOT, 1, "A9 measure")) {
        for (int waited = 0; waited <= ADC_WAIT_MS; waited += 10) {
            vTaskDelay(pdMS_TO_TICKS(10));
            uint8_t st;
            if (rd8(REG_STATUS3, st) && (st & 0x20)) {
                done = true;
                break;
            }
        }
    }

    bool ok = done;
    if (done) {
        uint16_t ibat = 0, vin = 0, vbat = 0, vsys = 0, ts = 0, tdie = 0;
        ok = rd16(REG_IBAT_ADC, ibat) && rd16(REG_VIN_ADC, vin) && rd16(REG_VBAT_ADC, vbat) &&
             rd16(REG_VSYS_ADC, vsys) && rd16(REG_TS_ADC, ts) && rd16(REG_TDIE_ADC, tdie);
        if (ok) {
            m.ibatMa = static_cast<int16_t>(ibat);
            m.vinMv = vin;
            m.vbatMv = vbat;
            m.vsysMv = vsys;
            m.dieC = static_cast<int16_t>(tdie) * 0.5f;
            float fraction = ts * 0.000976563f;             // 0.0976563 % of REGN per count
            m.boardC = ntcCelsius(NTC_BOARD_KOHM, boardNtcKohm(fraction));
        }
    } else if (!s_quiet) {
        printf("  FAIL  A9 measurement did not finish within %d ms\n", ADC_WAIT_MS);
    }
    bqWrite(REG_ADC_CTRL, ADC_OFF, 1, "A9 measurement off");

    uint8_t s0 = 0, s1 = 0, s4 = 0, f0 = 0, f1 = 0;
    bool status = rd8(REG_STATUS0, s0) && rd8(REG_STATUS1, s1) && rd8(REG_STATUS4, s4) &&
                  rd8(REG_FAULT0, f0) && rd8(REG_FAULT1, f1);
    m.powerGood = (s0 & 0x08) != 0;
    m.chargeState = static_cast<uint8_t>(s1 >> 5);
    m.tempZone = static_cast<uint8_t>(s4 & 0x0F);
    m.fault0 = f0;
    m.fault1 = f1;
    m.valid = ok && status;
    return m.valid;
}

// nullptr if charging is allowed, otherwise the reason.
static const char* whyNoCharge(const BqMeas& m)
{
    if (!m.valid)                    return "no valid measurement";
    if (std::isnan(m.boardC))        return "board thermistor has no valid reading";
    if (m.boardC < CHARGE_MIN_C)     return "board colder than 10 C";
    if (m.boardC > CHARGE_MAX_C)     return "board hotter than 45 C";
    if (m.fault0 != 0 || m.fault1 != 0) return "charger reports a fault";
    if (m.vbatMv > HIGH_CELL_MV)     return "battery already above 3.70 V";
    return nullptr;
}

// ---- Init (A0..A14) ---------------------------------------------------------------------------
static void printRange(const char* what, uint8_t first, uint8_t last)
{
    printf("  %s:", what);
    for (uint8_t reg = first; reg <= last; ++reg) {
        uint8_t v;
        if (rd8(reg, v)) printf(" %02X=%02X", reg, v);
        else             printf(" %02X=??", reg);
    }
    printf("\n");
}

// A4..A14. Returns true if every setting read back correctly.
static bool configure(BqInitResult& r)
{
    bool ok = true;
    uint8_t v = 0;

    ok &= bqWrite(REG_CTRL1, 0x80, 1, "A4 charger watchdog off");
    ok &= bqWrite(REG_VREG, VREG_3V60, 2, "A5 charge voltage 3.60 V");
    ok &= bqWrite(REG_VSYSMIN, 0x02, 1, "A6 minimum system voltage 3.0 V");
    if (!rd8(REG_RECHARGE, v)) {
        printf("  FAIL  A6 could not read 0x0A\n");
        ok = false;
    } else if (v & 0xC0) {
        printf("  FAIL  A6 0x0A reads 0x%02X: cell count bits 7:6 are not 00 (one cell); not written\n", v);
        ok = false;
    } else {
        ok &= bqWrite(REG_RECHARGE, static_cast<uint8_t>((v & 0xF0) | 0x05), 1, "A6 recharge setting");
    }
    ok &= bqWrite(REG_ITERM, 0x25, 1, "A6 termination current");
    if (!rd8(REG_CTRL3, v)) {
        printf("  FAIL  A7 could not read 0x12\n");
        ok = false;
    } else {
        ok &= bqWrite(REG_CTRL3, static_cast<uint8_t>((v & 0x80) | 0x10), 1, "A7 forward PFM off");
    }
    ok &= bqWrite(REG_NTC0, 0x12, 1, "A8 temperature profile");
    const struct { uint8_t reg; uint8_t want; } fixed[] = { { REG_NTC1, 0x54 }, { REG_TEMP, 0xC0 } };
    for (const auto& f : fixed) {
        bool good = rd8(f.reg, v) && v == f.want;
        printf("  %s  A8 0x%02X reads 0x%02X, expected 0x%02X\n", good ? "ok  " : "FAIL", f.reg, v, f.want);
        ok &= good;
    }

    measureLocked(r.meas);
    if (r.meas.valid) {
        printf("  A9 battery %d mV, system %d mV, input %d mV, battery current %+d mA, board %.1f C, chip %.1f C\n",
               r.meas.vbatMv, r.meas.vsysMv, r.meas.vinMv, r.meas.ibatMa, r.meas.boardC, r.meas.dieC);
    }

    // A10: gentle current for a deeply discharged cell, or when the voltage is not known.
    s_ichg = (r.meas.valid && r.meas.vbatMv >= LOW_CELL_MV) ? ICHG_1A0 : ICHG_0A3;
    ok &= bqWrite(REG_ICHG, s_ichg, 2, s_ichg == ICHG_1A0 ? "A10 charge current 1 A" : "A10 charge current 0.3 A");

    // A11, A12
    const char* why = ok ? whyNoCharge(r.meas) : "a setting did not read back";
    const bool allow = ok && why == nullptr;
    s_ctrl0 = allow ? CTRL0_CHARGE : CTRL0_NO_CHG;
    const bool ctrlOk = bqWrite(REG_CTRL0, s_ctrl0, 1, allow ? "A11 charging enabled" : "A11 charging disabled");
    ok &= ctrlOk;
    if (allow && ctrlOk) {
        ceLow();
        printf("  A12 IO8 low: charging enabled\n");
    } else {
        ceHigh();
        printf("  A12 IO8 high: charging off (%s)\n", why ? why : "0x0F did not read back");
    }
    r.chargeAllowed = allow;
    r.whyNot = s_ceLow ? "" : (why ? why : "0x0F did not read back");

    // A13: solar tracking, only with good input power and outside minimum-system-voltage regulation.
    uint8_t s0 = 0, s3 = 0;
    if (rd8(REG_STATUS0, s0) && rd8(REG_STATUS3, s3) && (s0 & 0x08) && !(s3 & 0x10)) {
        bool mppt = bqWrite(REG_MPPT, 0xAB, 1, "A13 solar tracking");
        if (rd8(REG_MPPT, v)) {
            printf("  A13 0x15 reads 0x%02X, tracking enable bit 0 = %d\n", v, v & 1);
        }
        if (!mppt) {
            printf("  note  A13 did not read back; charging is not affected\n");
        }
    } else {
        printf("  A13 skipped: no good input power (0x1B = 0x%02X, 0x1E = 0x%02X)\n", s0, s3);
    }

    // A14: final compare of everything written. A mismatch is rewritten once.
    struct Check { uint8_t reg; int bytes; uint16_t want; uint16_t mask; const char* name; };
    const Check checks[] = {
        { REG_VSYSMIN,  1, 0x02,      0xFF,   "0x00" },
        { REG_VREG,     2, VREG_3V60, 0xFFFF, "0x01/02" },
        { REG_ICHG,     2, s_ichg,    0xFFFF, "0x03/04" },
        { REG_ITERM,    1, 0x25,      0xFF,   "0x09" },
        { REG_RECHARGE, 1, 0x05,      0x0F,   "0x0A bits 3:0" },
        { REG_CTRL0,    1, s_ctrl0,   0xF3,   "0x0F" },
        { REG_CTRL1,    1, 0x80,      0xF7,   "0x10" },
        { REG_CTRL3,    1, 0x10,      0x7F,   "0x12" },
        { REG_NTC0,     1, 0x12,      0xFF,   "0x17" },
    };
    bool finalOk = true;
    for (const Check& c : checks) {
        uint16_t now = 0;
        uint8_t b = 0;
        bool read = (c.bytes == 2) ? rd16(c.reg, now) : rd8(c.reg, b);
        if (c.bytes == 1) now = b;
        if (read && (now & c.mask) == (c.want & c.mask)) {
            continue;
        }
        printf("  A14 %s reads 0x%0*X, expected 0x%0*X: rewriting once\n", c.name, c.bytes * 2, now,
               c.bytes * 2, c.want);
        uint16_t value = c.want;
        if (c.reg == REG_RECHARGE) value = static_cast<uint16_t>((now & 0xF0) | 0x05);
        if (c.reg == REG_CTRL3)    value = static_cast<uint16_t>((now & 0x80) | 0x10);
        if (!read || !bqWrite(c.reg, value, c.bytes, "A14 rewrite")) {
            finalOk = false;
        }
    }
    printf("  %s  A14 final compare\n", finalOk ? "ok  " : "FAIL");
    ok &= finalOk;

    if (!ok && s_ceLow) {
        ceHigh();
        s_ctrl0 = CTRL0_NO_CHG;
        bqWrite(REG_CTRL0, CTRL0_NO_CHG, 1, "charging disabled after a failed compare");
        r.whyNot = "a setting did not read back";
    }
    return ok;
}

bool bqInit(BqInitResult& r)
{
    Lock l;
    r = {};
    r.whyNot = "";
    r.meas.boardC = NAN;
    r.meas.dieC = NAN;

    // Rule 1: nothing is enabled until the settings are written and read back.
    ceHigh();
    s_present = false;
    s_settingsOk = false;
    s_quiet = false;

    printf("init: charger start-up sequence\n");
    printf("  A0 IO8 high, IO1 high (I2C pull-ups on)\n");
    busOn();

    uint8_t id = 0;
    bool answered = false;
    for (int attempt = 0; attempt < 4 && !answered; ++attempt) {    // one try and three retries
        answered = rd8(REG_PART, id);
        if (!answered) vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!answered || id != PART_ID) {
        if (!answered) printf("  FAIL  A0 charger does not answer at 0x%02X (USB power only, or no carrier board)\n", BQ_ADDR);
        else           printf("  FAIL  A1 0x48 reads 0x%02X, expected 0x%02X: not a BQ25798\n", id, PART_ID);
        busOff();       // rule 8: IO1 low, IO8 high, carry on with the other tests
        printf("  IO1 low, IO8 high. Charger tests are skipped; the other commands still work.\n");
        r.whyNot = "charger not answering";
        return false;
    }
    printf("  ok    A1 0x48 reads 0x%02X: BQ25798\n", id);
    s_present = true;
    r.present = true;

    printRange("A2 status", 0x1B, 0x21);
    printRange("A2 flags (cleared by this read)", 0x22, 0x27);

    uint8_t ctrl1 = 0;
    if (rd8(REG_CTRL1, ctrl1)) {
        r.wasReset = (ctrl1 & 0x07) != 0;
        printf("  A3 0x10 reads 0x%02X: %s\n", ctrl1,
               r.wasReset ? "charger was reset (its defaults were loaded)" : "settings kept since the last init");
    }

    bool ok = false;
    for (int pass = 0; pass < 2; ++pass) {
        ok = configure(r);
        if (rd8(REG_CTRL1, ctrl1) && (ctrl1 & 0x07) == 0) {
            break;
        }
        // The charger reset itself while being set up: nothing above can be trusted.
        ceHigh();
        ok = false;
        printf("  A14 0x10 reads 0x%02X: watchdog bits are set, %s\n", ctrl1,
               pass == 0 ? "running again from A4" : "giving up");
        r.whyNot = "charger keeps resetting";
    }

    s_settingsOk = ok;
    r.settingsOk = ok;
    r.ceLow = s_ceLow;
    printf("init: %s, charging %s%s%s\n", ok ? "PASS" : "FAIL", s_ceLow ? "ON" : "OFF",
           s_ceLow ? "" : ": ", s_ceLow ? "" : r.whyNot);
    return ok;
}

bool bqPresent()    { return s_present; }
bool bqSettingsOk() { return s_settingsOk; }
bool bqCharging()   { return s_ceLow; }

bool bqMeasure(BqMeas& out)
{
    Lock l;
    s_quiet = true;
    bool ok = measureLocked(out);
    s_quiet = false;
    return ok;
}

// The limits that must hold whenever IO8 is low. Returns nullptr if they do.
static const char* settingsFault()
{
    uint8_t ctrl1 = 0;
    uint16_t vreg = 0, ichg = 0;
    if (!rd8(REG_CTRL1, ctrl1) || !rd16(REG_VREG, vreg) || !rd16(REG_ICHG, ichg)) {
        return "charger stopped answering";
    }
    if (ctrl1 & 0x07)       return "charger was reset (watchdog bits set)";
    if (vreg != VREG_3V60)  return "charge voltage is no longer 3.60 V";
    if (ichg > ICHG_1A0)    return "charge current is above 1 A";
    return nullptr;
}

bool bqChargeOn()
{
    Lock l;
    if (!s_present || !s_settingsOk) {
        printf("chg on: refused, the last init was not clean. Run init first.\n");
        return false;
    }
    const char* fault = settingsFault();
    if (fault) {
        bqChargeOff(fault);
        s_settingsOk = false;
        printf("chg on: refused, %s. Run init.\n", fault);
        return false;
    }
    BqMeas m;
    s_quiet = true;
    measureLocked(m);
    s_quiet = false;
    const char* why = whyNoCharge(m);
    if (why) {
        bqChargeOff(why);
        printf("chg on: refused, %s\n", why);
        return false;
    }
    if (!bqWrite(REG_CTRL0, CTRL0_CHARGE, 1, "A11 charging enabled")) {
        bqChargeOff("0x0F did not read back");
        return false;
    }
    s_ctrl0 = CTRL0_CHARGE;
    ceLow();
    printf("  A12 IO8 low: charging enabled (board %.1f C, battery %d mV)\n", m.boardC, m.vbatMv);
    return true;
}

void bqChargeOff(const char* why)
{
    Lock l;
    ceHigh();       // the pin first: it works even if the charger does not answer
    printf("  IO8 high: charging off (%s)\n", why ? why : "requested");
    if (s_present && s_busOn) {
        s_ctrl0 = CTRL0_NO_CHG;
        bqWrite(REG_CTRL0, CTRL0_NO_CHG, 1, "charging disabled");
    }
}

void bqGuard()
{
    Lock l;
    static int calls = 0;
    if (!s_present || !s_ceLow || !s_busOn) {
        calls = 0;
        return;
    }
    const char* fault = settingsFault();
    if (fault) {
        printf("\n[guard] %s\n", fault);
        bqChargeOff(fault);
        s_settingsOk = false;
        printf("[guard] run init to set the charger up again\n");
        return;
    }
    if (++calls >= GUARD_MEASURE_EVERY) {
        calls = 0;
        BqMeas m;
        s_quiet = true;
        measureLocked(m);
        s_quiet = false;
        const char* why = whyNoCharge(m);
        if (why) {
            printf("\n[guard] %s\n", why);
            bqChargeOff(why);
        }
    }
}

bool bqPrepareSleep()
{
    Lock l;
    bool keep = false;
    if (s_present && s_busOn) {
        bool adcOff = bqWrite(REG_ADC_CTRL, ADC_OFF, 1, "measurement off");
        const char* fault = settingsFault();
        if (!adcOff || fault) {
            bqChargeOff(fault ? fault : "0x2E did not read back");
        } else {
            printf("  ok    0x10 watchdog bits are 000, charge voltage still 3.60 V\n");
            keep = s_ceLow;
        }
    } else {
        ceHigh();
    }
    busOff();
    printf("  IO2, IO42 released, IO1 low\n");
    return keep;
}

void bqDump()
{
    Lock l;
    if (!s_busOn) {
        busOn();
    }
    uint8_t reg[REG_LAST + 1] = {};
    bool any = false;
    uint8_t part = 0;
    if (!rd8(REG_PART, part)) {
        printf("dump: charger does not answer at 0x%02X\n", BQ_ADDR);
        if (!s_present) busOff();
        return;
    }
    printf("dump: charger registers 0x00..0x48 (reading 0x22..0x27 clears the flags)\n");
    for (int row = 0; row <= REG_LAST; row += 8) {
        printf("  0x%02X:", row);
        for (int i = row; i < row + 8 && i <= REG_LAST; ++i) {
            uint8_t v = 0;
            if (rd8(static_cast<uint8_t>(i), v)) {
                reg[i] = v;
                any = true;
                printf(" %02X", v);
            } else {
                printf(" ??");
            }
        }
        printf("\n");
    }
    if (!any) {
        printf("  charger does not answer\n");
        if (!s_present) busOff();
        return;
    }
    const int vreg = (reg[0x01] << 8) | reg[0x02];
    const int ichg = (reg[0x03] << 8) | reg[0x04];
    printf("  0x48 part            0x%02X  %s\n", reg[0x48], reg[0x48] == PART_ID ? "BQ25798" : "NOT 0x19");
    printf("  0x01/02 charge voltage 0x%02X 0x%02X  %d mV%s\n", reg[0x01], reg[0x02], vreg * 10,
           vreg == VREG_3V60 ? "" : (vreg == 0x01A4 ? "  (power-on default, too high for this cell)" : "  (NOT 3.60 V)"));
    printf("  0x03/04 charge current 0x%02X 0x%02X  %d mA\n", reg[0x03], reg[0x04], ichg * 10);
    printf("  0x00 minimum system  0x%02X  %d mV\n", reg[0x00], 2500 + (reg[0x00] & 0x3F) * 250);
    printf("  0x0F control         0x%02X  charging %s in the charger\n", reg[0x0F], (reg[0x0F] & 0x20) ? "enabled" : "disabled");
    printf("  0x10 watchdog        0x%02X  %s\n", reg[0x10], (reg[0x10] & 0x07) ? "ON (charger was reset; run init)" : "off");
    printf("  0x1B power good      %d\n", (reg[0x1B] >> 3) & 1);
    printf("  0x1C charge state    %d  %s\n", reg[0x1C] >> 5, bqChargeStateName(static_cast<uint8_t>(reg[0x1C] >> 5)));
    printf("  0x1F temperature zone%s%s%s%s%s\n", (reg[0x1F] & 0x0F) ? "" : " normal", (reg[0x1F] & 8) ? " cold" : "",
           (reg[0x1F] & 4) ? " cool" : "", (reg[0x1F] & 2) ? " warm" : "", (reg[0x1F] & 1) ? " hot" : "");
    printf("  0x20/21 faults       0x%02X 0x%02X\n", reg[0x20], reg[0x21]);
    printf("  IO8 is %s\n", s_ceLow ? "LOW (charging enabled)" : "high (charging off)");
    if (!s_present) {
        busOff();
    }
}
