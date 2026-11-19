#include "charger.h"

#include <sdkconfig.h>

#if CONFIG_LINELINK_CHARGER_ENABLE

#include <cstdio>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static constexpr const char* TAG = "charger";

namespace {

using namespace ltc4015;

constexpr gpio_num_t PIN_PWR = static_cast<gpio_num_t>(CONFIG_LINELINK_CHARGER_PIN_BUS_POWER);
constexpr gpio_num_t PIN_SDA = static_cast<gpio_num_t>(CONFIG_LINELINK_CHARGER_PIN_SDA);
constexpr gpio_num_t PIN_SCL = static_cast<gpio_num_t>(CONFIG_LINELINK_CHARGER_PIN_SCL);

constexpr uint32_t RSNSB_UOHM = CONFIG_LINELINK_CHARGER_RSNSB_UOHM;
constexpr uint32_t RSNSI_UOHM = CONFIG_LINELINK_CHARGER_RSNSI_UOHM;

/* The bus has weak 45.3 kOhm pull-ups: hardware I2C at 100 kHz failed on the
 * slow edges, so the bus is bit-banged at about 10 kHz and every release of
 * SCL waits for the line to really read high. */
constexpr uint32_t HALF_US = 50;
constexpr int64_t STRETCH_US = 2000;

constexpr uint8_t ADDR = 0x68;

constexpr uint8_t REG_CONFIG_BITS = 0x14;
constexpr uint8_t REG_ICHARGE_TARGET = 0x1A;
constexpr uint8_t REG_C_OVER_X_THRESHOLD = 0x1C;
constexpr uint8_t REG_ICHARGE_JEITA_6_5 = 0x27;   /* bits 9:5 region 6, 4:0 region 5 */
constexpr uint8_t REG_ICHARGE_JEITA_4_3_2 = 0x28; /* bits 14:10 region 4, 9:5 region 3, 4:0 region 2 */
constexpr uint8_t REG_CHARGER_CONFIG_BITS = 0x29;
constexpr uint8_t REG_CHARGER_STATE = 0x34;
constexpr uint8_t REG_CHARGE_STATUS = 0x35;
constexpr uint8_t REG_SYSTEM_STATUS = 0x39;
constexpr uint8_t REG_VBAT = 0x3A;
constexpr uint8_t REG_VIN = 0x3B;
constexpr uint8_t REG_VSYS = 0x3C;
constexpr uint8_t REG_IBAT = 0x3D;
constexpr uint8_t REG_IIN = 0x3E;
constexpr uint8_t REG_DIE_TEMP = 0x3F;
constexpr uint8_t REG_NTC_RATIO = 0x40;
constexpr uint8_t REG_CHEM_CELLS = 0x43;
constexpr uint8_t REG_ICHARGE_DAC = 0x44;
constexpr uint8_t REG_MEAS_SYS_VALID = 0x4A;

constexpr uint16_t CFG_SUSPEND_CHARGER = 1u << 8;
constexpr uint16_t CFG_FORCE_MEAS_SYS_ON = 1u << 4;
constexpr uint16_t CCFG_EN_JEITA = 1u << 0;
constexpr uint16_t CCFG_EN_C_OVER_X_TERM = 1u << 2;

/** Longest wait for the measurement system after forcing it on (battery only). */
constexpr uint32_t MEAS_WAIT_MS = 500;
constexpr uint32_t MEAS_POLL_MS = 25;

bool s_busError = false;
bool s_readFail = false;
uint32_t s_errors = 0;

/* ---- Bit-banged open-drain I2C ------------------------------------------ */

void lineMode(gpio_num_t pin)
{
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD); /* level 1 = release, 0 = pull low */
    gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);          /* in parallel with the 45.3k on the board */
    gpio_set_level(pin, 1);
}

void halfBit() { esp_rom_delay_us(HALF_US); }
void sdaLow() { gpio_set_level(PIN_SDA, 0); }
void sdaRelease() { gpio_set_level(PIN_SDA, 1); }
void sclLow() { gpio_set_level(PIN_SCL, 0); }
int sdaRead() { return gpio_get_level(PIN_SDA); }

/** Release SCL and wait until it reads high (slow edges, clock stretching). */
void sclRelease()
{
    gpio_set_level(PIN_SCL, 1);
    int64_t start = esp_timer_get_time();
    while (!gpio_get_level(PIN_SCL)) {
        if (esp_timer_get_time() - start > STRETCH_US) {
            s_busError = true;
            return;
        }
    }
}

void i2cStart() /* also the repeated start */
{
    sdaRelease();
    halfBit();
    sclRelease();
    halfBit();
    sdaLow();
    halfBit();
    sclLow();
    halfBit();
}

void i2cStop()
{
    sdaLow();
    halfBit();
    sclRelease();
    halfBit();
    sdaRelease();
    halfBit();
}

void writeBit(int bit)
{
    if (bit) {
        sdaRelease();
    } else {
        sdaLow();
    }
    halfBit();
    sclRelease();
    halfBit();
    sclLow();
}

int readBit()
{
    sdaRelease();
    halfBit();
    sclRelease();
    esp_rom_delay_us(HALF_US / 2);
    int bit = sdaRead();
    esp_rom_delay_us(HALF_US / 2);
    sclLow();
    return bit;
}

bool writeByte(uint8_t value) /* true on ACK */
{
    for (int i = 7; i >= 0; --i) {
        writeBit((value >> i) & 1);
    }
    return readBit() == 0;
}

uint8_t readByte(bool ack)
{
    uint8_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = static_cast<uint8_t>((value << 1) | (readBit() & 1));
    }
    writeBit(ack ? 0 : 1);
    return value;
}

void busRecover()
{
    sdaRelease();
    for (int i = 0; i < 9 && !sdaRead(); ++i) {
        sclLow();
        halfBit();
        sclRelease();
        halfBit();
    }
    i2cStop();
}

bool probe()
{
    s_busError = false;
    i2cStart();
    bool ack = writeByte(ADDR << 1);
    i2cStop();
    return ack && !s_busError;
}

bool readWordOnce(uint8_t reg, uint16_t& out)
{
    s_busError = false;
    i2cStart();
    if (!writeByte(ADDR << 1) || !writeByte(reg)) {
        i2cStop();
        ++s_errors;
        return false;
    }
    i2cStart(); /* repeated start (SMBus read word) */
    if (!writeByte((ADDR << 1) | 1)) {
        i2cStop();
        ++s_errors;
        return false;
    }
    uint8_t lo = readByte(true);
    uint8_t hi = readByte(false);
    i2cStop();
    if (s_busError) {
        ++s_errors;
        busRecover();
        return false;
    }
    out = static_cast<uint16_t>(lo | (hi << 8));
    return true;
}

bool writeWordOnce(uint8_t reg, uint16_t value)
{
    s_busError = false;
    i2cStart();
    bool ok = writeByte(ADDR << 1) && writeByte(reg) && writeByte(value & 0xFF) &&
              writeByte(static_cast<uint8_t>(value >> 8));
    i2cStop();
    if (s_busError) {
        busRecover();
    }
    if (!ok || s_busError) {
        ++s_errors;
        return false;
    }
    return true;
}

/** Plain read with retries, for measurements that change between reads. */
uint16_t rd(uint8_t reg)
{
    uint16_t value = 0;
    for (int i = 0; i < 4; ++i) {
        if (readWordOnce(reg, value)) {
            return value;
        }
    }
    s_readFail = true;
    return 0;
}

/** Read until two reads in a row agree, for settings and status. */
uint16_t rdStable(uint8_t reg, bool& stable)
{
    uint16_t a = 0;
    uint16_t b = 0;
    for (int i = 0; i < 6; ++i) {
        if (readWordOnce(reg, a) && readWordOnce(reg, b) && a == b) {
            stable = true;
            return a;
        }
    }
    stable = false;
    s_readFail = true;
    return 0;
}

/** Write, read back, retry up to three times. Only the bits in `mask` are compared. */
bool writeAndVerify(uint8_t reg, uint16_t value, uint16_t mask)
{
    for (int i = 0; i < 3; ++i) {
        if (!writeWordOnce(reg, value)) {
            continue;
        }
        bool stable = false;
        uint16_t back = rdStable(reg, stable);
        if (stable && (back & mask) == (value & mask)) {
            return true;
        }
    }
    return false;
}

/* ---- Charger logic -------------------------------------------------------- */

void busPowerUp()
{
    /* The pin may still be held high from the last sleep: set the level first
     * so releasing the hold does not interrupt the chip's logic supply. */
    gpio_reset_pin(PIN_PWR);
    gpio_set_level(PIN_PWR, 1);
    gpio_set_direction(PIN_PWR, GPIO_MODE_OUTPUT);
    gpio_hold_dis(PIN_PWR);
    vTaskDelay(pdMS_TO_TICKS(20));

    lineMode(PIN_SDA);
    lineMode(PIN_SCL);
    vTaskDelay(pdMS_TO_TICKS(2));
    busRecover();
}

void busPowerDown()
{
    sdaRelease();
    gpio_set_level(PIN_SCL, 1);
#if CONFIG_LINELINK_CHARGER_BUS_OFF_IN_SLEEP
    /* No pull-ups against an unpowered bus. */
    gpio_set_direction(PIN_SDA, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_SDA, GPIO_FLOATING);
    gpio_set_direction(PIN_SCL, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_SCL, GPIO_FLOATING);
    gpio_set_level(PIN_PWR, 0);
#endif
    /* Keeps the level through deep sleep (the pin must be GPIO 0 to 21). */
    gpio_hold_en(PIN_PWR);
}

/**
 * Charge current into every JEITA region, C/x termination and JEITA on. Only
 * writes what differs.
 *
 * @return false when the settings are not in place; the charger must then be
 * held suspended so it can never run at the chip's 8 A default.
 */
bool applySettings(int32_t chargeMa, ChargerStatus& st)
{
    bool stable = false;
    uint16_t chemCells = rdStable(REG_CHEM_CELLS, stable);
    if (!stable) {
        ESP_LOGE(TAG, "Could not read the chemistry; nothing written");
        return false;
    }
    st.chem = (chemCells >> 8) & 0x0F;
    st.cells = chemCells & 0x0F;
    st.fixedChem = st.chem != CHEM_LI_ION_PROGRAMMABLE;

    if (st.chem != CHEM_LI_ION_PROGRAMMABLE) {
        /* The chip ignores charge-setting writes in the fixed chemistries. */
#if CONFIG_LINELINK_CHARGER_ALLOW_FIXED_CHEM
        if (st.chem == CHEM_LI_ION_FIXED_4V2) {
            ESP_LOGW(TAG, "BENCH MODE: Li-ion 4.2 V fixed jumpers. The charge current setting is "
                          "ignored (the chip aims for its maximum) and C/x termination is off; "
                          "only the supply's current limit protects the cell");
            st.setMa = ichargeMa(31, RSNSB_UOHM);
            return true;
        }
#endif
        ESP_LOGE(TAG, "Chemistry jumpers are '%s': the charge current cannot be set. "
                      "Set CHEM1 = L, CHEM0 = L (Li-ion programmable) and power-cycle the board",
                 chemistryName(st.chem));
        return false;
    }

    if (chargeMa > CONFIG_LINELINK_CHARGER_MAX_MA) {
        chargeMa = CONFIG_LINELINK_CHARGER_MAX_MA;
    }
    if (chargeMa < CHARGE_MIN_MA) {
        chargeMa = CHARGE_MIN_MA;
    }
    const uint16_t code = ichargeCode(chargeMa, RSNSB_UOHM);
    const uint16_t wantJ65 = static_cast<uint16_t>((code << 5) | code);
    const uint16_t wantJ432 = static_cast<uint16_t>((code << 10) | (code << 5) | code);
    const uint16_t wantTerm = cOverXCode(ichargeMa(code, RSNSB_UOHM) * TERM_PERCENT / 100, RSNSB_UOHM);
    st.setMa = ichargeMa(code, RSNSB_UOHM);

    bool s1 = false, s2 = false, s3 = false, s4 = false;
    uint16_t curJ65 = rdStable(REG_ICHARGE_JEITA_6_5, s1);
    uint16_t curJ432 = rdStable(REG_ICHARGE_JEITA_4_3_2, s2);
    uint16_t curTerm = rdStable(REG_C_OVER_X_THRESHOLD, s3);
    uint16_t curCfg = rdStable(REG_CHARGER_CONFIG_BITS, s4);
    if (!(s1 && s2 && s3 && s4)) {
        ESP_LOGE(TAG, "Could not read the charge settings; nothing written");
        return false;
    }
    const uint16_t wantCfg = (curCfg & 0x0007) | CCFG_EN_C_OVER_X_TERM | CCFG_EN_JEITA;

    bool changed = false;
    bool ok = true;
    /* With JEITA on the current comes from the JEITA regions, not ICHARGE_TARGET. */
    if ((curJ65 & 0x03FF) != wantJ65) {
        changed = true;
        ok = writeAndVerify(REG_ICHARGE_JEITA_6_5, wantJ65, 0x03FF) && ok;
    }
    if ((curJ432 & 0x7FFF) != wantJ432) {
        changed = true;
        ok = writeAndVerify(REG_ICHARGE_JEITA_4_3_2, wantJ432, 0x7FFF) && ok;
    }
    if (curTerm != wantTerm) {
        changed = true;
        ok = writeAndVerify(REG_C_OVER_X_THRESHOLD, wantTerm, 0xFFFF) && ok;
    }
    if ((curCfg & 0x0007) != wantCfg) {
        changed = true;
        ok = writeAndVerify(REG_CHARGER_CONFIG_BITS, wantCfg, 0x0007) && ok;
    }
    if (changed) {
        writeWordOnce(REG_ICHARGE_TARGET, code); /* overridden by JEITA; kept consistent */
    }

    st.settingsReapplied = changed;
    if (changed) {
        ESP_LOGW(TAG, "Charge settings %s: %ld mA, stop at %ld mA, JEITA on",
                 ok ? "written" : "WRITE FAILED", static_cast<long>(st.setMa),
                 static_cast<long>(st.setMa * TERM_PERCENT / 100));
    }
    return ok;
}

/** Set the suspend bit and switch the forced measurement system off again. */
bool writeConfig(bool suspend)
{
    bool stable = false;
    uint16_t cfg = rdStable(REG_CONFIG_BITS, stable);
    if (!stable) {
        return false;
    }
    uint16_t want = cfg & static_cast<uint16_t>(~(CFG_SUSPEND_CHARGER | CFG_FORCE_MEAS_SYS_ON));
    if (suspend) {
        want |= CFG_SUSPEND_CHARGER;
    }
    return want == cfg || writeAndVerify(REG_CONFIG_BITS, want, 0xFFFF);
}

bool suspendNow()
{
    bool stable = false;
    uint16_t cfg = rdStable(REG_CONFIG_BITS, stable);
    if (!stable) {
        return false;
    }
    uint16_t want = cfg | CFG_SUSPEND_CHARGER;
    return want == cfg || writeAndVerify(REG_CONFIG_BITS, want, 0xFFFF);
}

void measure(ChargerStatus& st)
{
    s_readFail = false;
    bool valid = (rd(REG_MEAS_SYS_VALID) & 1) != 0;
    if (s_readFail) {
        /* A dead bus: do not spend seconds retrying every register. */
        ESP_LOGW(TAG, "No fresh measurements (I2C read failed)");
        return;
    }
    if (!valid) {
        /* Running from the battery alone: the chip only measures on request. */
        bool stable = false;
        uint16_t cfg = rdStable(REG_CONFIG_BITS, stable);
        if (stable && writeWordOnce(REG_CONFIG_BITS, cfg | CFG_FORCE_MEAS_SYS_ON)) {
            for (uint32_t waited = 0; waited < MEAS_WAIT_MS && !valid; waited += MEAS_POLL_MS) {
                vTaskDelay(pdMS_TO_TICKS(MEAS_POLL_MS));
                valid = (rd(REG_MEAS_SYS_VALID) & 1) != 0;
            }
        }
    }

    s_readFail = false;
    int16_t vbat = static_cast<int16_t>(rd(REG_VBAT));
    int16_t vin = static_cast<int16_t>(rd(REG_VIN));
    int16_t vsys = static_cast<int16_t>(rd(REG_VSYS));
    int16_t ibat = static_cast<int16_t>(rd(REG_IBAT));
    int16_t iin = static_cast<int16_t>(rd(REG_IIN));
    int16_t die = static_cast<int16_t>(rd(REG_DIE_TEMP));
    uint16_t ntc = rd(REG_NTC_RATIO);
    uint16_t dac = rd(REG_ICHARGE_DAC);
    st.chargerState = rd(REG_CHARGER_STATE);
    st.chargeStatus = rd(REG_CHARGE_STATUS);
    st.systemStatus = rd(REG_SYSTEM_STATUS);
    if (s_readFail || !valid) {
        ESP_LOGW(TAG, "No fresh measurements (%s)", s_readFail ? "I2C read failed" : "measurement system off");
        return;
    }

    st.measValid = true;
    st.cellMv = cellMv(vbat, chemistryIsLeadAcid(st.chem));
    st.vbatMv = st.cellMv * (st.cells > 0 ? st.cells : 1);
    st.vinMv = inputMv(vin);
    st.vsysMv = inputMv(vsys);
    st.ibatMa = senseMa(ibat, RSNSB_UOHM);
    st.iinMa = senseMa(iin, RSNSI_UOHM);
    st.dieDeciC = dieDeciC(die);

    NtcParams params;
    params.biasOhm = CONFIG_LINELINK_CHARGER_NTC_BIAS_OHM;
    params.r25Ohm = CONFIG_LINELINK_CHARGER_NTC_R25_OHM;
    params.beta = CONFIG_LINELINK_CHARGER_NTC_BETA;
    NtcState ntcState = ntcDeciC(ntc, params, st.battDeciC);
    st.battTempValid = ntcState == NtcState::Ok;

    char temp[16];
    if (st.battTempValid) {
        snprintf(temp, sizeof(temp), "%ld.%ld C", static_cast<long>(st.battDeciC / 10),
                 static_cast<long>(st.battDeciC < 0 ? -(st.battDeciC % 10) : st.battDeciC % 10));
    } else {
        snprintf(temp, sizeof(temp), "%s", ntcState == NtcState::Open ? "OPEN" : "SHORTED");
    }
    ESP_LOGI(TAG, "Battery %ld mV %+ld mA (set %ld, chip limit %ld), input %ld mV %ld mA, "
                  "system %ld mV, NTC %s, die %ld C, %s (state 0x%04X, status 0x%04X)",
             static_cast<long>(st.vbatMv), static_cast<long>(st.ibatMa),
             static_cast<long>(st.setMa), static_cast<long>(ichargeMa(dac, RSNSB_UOHM)),
             static_cast<long>(st.vinMv), static_cast<long>(st.iinMa),
             static_cast<long>(st.vsysMv), temp, static_cast<long>(st.dieDeciC / 10),
             chargerStateName(st.chargerState), st.chargerState, st.chargeStatus);
}

} // namespace

bool chargerService(const ChargerRequest& request, ChargerStatus& st)
{
    st = ChargerStatus {};
    s_errors = 0;

    busPowerUp();
    for (int i = 0; i < 3 && !st.present; ++i) {
        st.present = probe();
    }
    if (!st.present) {
        ESP_LOGW(TAG, "LTC4015 is not answering");
        busPowerDown();
        st.busErrors = s_errors;
        return false;
    }

    st.hold = !applySettings(request.chargeMa, st);
    st.suspendWanted = st.hold || request.alarmLatched;
    if (st.suspendWanted && !suspendNow()) {
        st.suspendFailed = true;
    }

    measure(st);
    if (st.measValid) {
        SafetyInput in;
        in.cellMv = st.cellMv;
        in.ibatMa = st.ibatMa;
        in.setMa = st.setMa;
        in.fixedChem = st.fixedChem;
        in.tempValid = st.battTempValid;
        in.battDeciC = st.battDeciC;
        st.trip = safetyTrip(in);
        if (st.trip != Trip::None) {
            ESP_LOGE(TAG, "SAFETY: %s, suspending the charger", tripName(st.trip));
            st.suspendWanted = true;
        }
    }

    st.suspendFailed = !writeConfig(st.suspendWanted);
    if (st.suspendFailed) {
        ESP_LOGE(TAG, "Could not %s the charger", st.suspendWanted ? "SUSPEND" : "release");
    } else if (st.suspendWanted) {
        ESP_LOGW(TAG, "Charger suspended (%s)",
                 st.hold ? "settings not applied" : (st.trip != Trip::None ? "safety" : "alarm latched"));
    }

    busPowerDown();
    st.busErrors = s_errors;
    return true;
}

#else /* !CONFIG_LINELINK_CHARGER_ENABLE */

bool chargerService(const ChargerRequest& request, ChargerStatus& status)
{
    (void) request;
    status = ChargerStatus {};
    return false;
}

#endif
