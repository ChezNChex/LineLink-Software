// Walter-Link rev 3 bring-up firmware.
//
// A bench test driven from a serial console on the module's USB-C port. It
// proves the board works: charger, charging, temperatures, screen, SD card,
// LTE and sleep current. It is NOT the product firmware, and it does not run
// on rev 2 boards (different charger, different pins).
//
// At start it runs the charger start-up sequence by itself, prints the result
// and waits for commands. Type "help" for the list.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"

#include "bq25798.h"
#include "ntc.h"
#include "display.h"
#include "modemSetup.h"

static const char* FW_VERSION = "BENCH 1.0";

// ---- Pins (rev 3) -----------------------------------------------------------------------
// Charger pins (IO1, IO2, IO42, IO8) are in bq25798.cpp; screen pins in display.cpp.
static const gpio_num_t PIN_3V3_EN     = GPIO_NUM_0;    // low = 3V3 OUT on (screen switch, SD card, screen thermistor)
static const gpio_num_t PIN_CHG_INT    = GPIO_NUM_9;    // charger interrupt: not used, registers are polled
static const gpio_num_t PIN_SCREEN_PWR = GPIO_NUM_10;   // screen power switch, high = on
static const gpio_num_t PIN_AMP_EN     = GPIO_NUM_16;   // audio amplifier enable: low except while "spk" plays
static const gpio_num_t PIN_I2S_LRCLK  = GPIO_NUM_15;
static const gpio_num_t PIN_I2S_BCLK   = GPIO_NUM_18;
static const gpio_num_t PIN_I2S_DATA   = GPIO_NUM_17;   // the amplifier's data input
static const int        PIN_SD_CMD     = 4;
static const int        PIN_SD_CLK     = 5;
static const int        PIN_SD_DAT0    = 6;
static const int        PIN_SCREEN_NTC = 7;             // ADC1 channel 6, never an internal pull
static const gpio_num_t SCREEN_PINS[]  = { GPIO_NUM_12, GPIO_NUM_13, GPIO_NUM_39, GPIO_NUM_40,
                                           GPIO_NUM_41, GPIO_NUM_11, GPIO_NUM_38 };

// ---- Limits -------------------------------------------------------------------------------
static const uint32_t RTC_WDT_MS = 60000;           // the task watchdog (30 s, in sdkconfig) fires first
static const int      GUARD_PERIOD_MS = 5000;
static const float    NTC_OPEN_V = 2.9f;            // above: unplugged, or colder than -21 C
static const float    NTC_SHORT_V = 0.29f;          // below: fault
static const int      NTC_SAMPLES = 16;
static const float    NTC_CAL_MAX_C = 5.0f;         // a larger correction than this means something else is wrong
static const float    ESP_SELF_HEAT_C = 15.0f;      // taken off the ESP32's own temperature when it is the only reading
static const uint32_t EPD_TIMEOUT_MS = 150000;

static bool  s_railOn = false;          // 3V3 OUT is on
static bool  s_railManual = false;      // switched on by "rail on": commands leave it on
static bool  s_displayStarted = false;
static bool  s_displayStuck = false;
static bool  s_modemHung = false;       // a modem call never came back; only a restart clears it
static float s_ntcOffsetC = 0.0f;       // one-point calibration, from NVS

// ---- Watchdogs ------------------------------------------------------------------------------
static wdt_hal_context_t s_rtcWdt;      // RTC watchdog: resets the whole chip, RTC domain included

static void feedDogs()
{
    esp_task_wdt_reset();
    wdt_hal_write_protect_disable(&s_rtcWdt);
    wdt_hal_feed(&s_rtcWdt);
    wdt_hal_write_protect_enable(&s_rtcWdt);
}

static void rtcWatchdogStop()
{
    wdt_hal_write_protect_disable(&s_rtcWdt);
    wdt_hal_disable(&s_rtcWdt);
    wdt_hal_write_protect_enable(&s_rtcWdt);
}

static void waitMs(uint32_t ms)
{
    while (ms > 0) {
        uint32_t step = ms > 200 ? 200 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
        feedDogs();
    }
}

static void watchdogsStart()
{
    esp_task_wdt_add(nullptr);          // this task; timeout and panic are set in sdkconfig.defaults

    // Only the console task feeds this one. Its time is counted in ticks of the slow clock.
    const uint32_t ticks = static_cast<uint32_t>(static_cast<uint64_t>(RTC_WDT_MS) * rtc_clk_slow_freq_get_hz() / 1000);
    wdt_hal_init(&s_rtcWdt, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&s_rtcWdt);
    wdt_hal_config_stage(&s_rtcWdt, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_enable(&s_rtcWdt);
    wdt_hal_write_protect_enable(&s_rtcWdt);
}

// ---- Pins ---------------------------------------------------------------------------------------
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

static void pinFloat(int pin)
{
    pinSetUp(pin, GPIO_MODE_INPUT);
}

static void pinDrive(gpio_num_t pin, int level)
{
    gpio_set_level(pin, level);     // level first, so the pin never shows the other one
    pinSetUp(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, level);
}

// Everything off and safe. Called first after any reset; also releases the
// pins that were held through a deep sleep.
static void pinsSafe()
{
    bqPinsSafe();                       // IO8 high (charging off), IO1 low, I2C released

    pinDrive(PIN_SCREEN_PWR, 0);
    gpio_hold_dis(PIN_SCREEN_PWR);
    pinDrive(PIN_3V3_EN, 1);
    gpio_hold_dis(PIN_3V3_EN);
    pinDrive(PIN_AMP_EN, 0);
    gpio_hold_dis(PIN_AMP_EN);
    pinFloat(PIN_CHG_INT);
    pinFloat(PIN_SCREEN_NTC);
    s_railOn = false;
}

// 3V3 OUT on, with time to settle if it was off.
static void railOn()
{
    if (!s_railOn) {
        pinDrive(PIN_3V3_EN, 0);
        s_railOn = true;
        vTaskDelay(pdMS_TO_TICKS(30));  // 10 ms or more before the thermistor is read
    }
}

// 3V3 OUT off again, unless "rail on" asked for it to stay on.
static void railRelease()
{
    if (s_railManual) {
        pinDrive(PIN_3V3_EN, 0);        // the screen code switches it off after a refresh
        s_railOn = true;
    } else {
        pinDrive(PIN_3V3_EN, 1);
        s_railOn = false;
    }
}

// ---- Temperatures -------------------------------------------------------------------------------
struct ScreenNtc {
    float volts;
    float celsius;          // NAN unless status is nullptr
    const char* status;     // nullptr = valid reading
};

static ScreenNtc readScreenNtc(bool withOffset = true)
{
    const bool wasOn = s_railOn;
    railOn();
    // The Arduino core sets the pin up on first use: ADC1, 12 dB attenuation
    // (full 0..3.3 V range), calibrated from eFuse, no pull.
    uint32_t sum = 0;
    for (int i = 0; i < NTC_SAMPLES; i++) {
        sum += analogReadMilliVolts(PIN_SCREEN_NTC);
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ScreenNtc r = {};
    r.volts = (sum / static_cast<float>(NTC_SAMPLES)) / 1000.0f;
    r.celsius = NAN;
    if (r.volts > NTC_OPEN_V) {
        r.status = "unplugged, or colder than -21 C";
    } else if (r.volts < NTC_SHORT_V) {
        r.status = "FAULT (shorted)";
    } else {
        float c = ntcCelsius(NTC_SCREEN_KOHM, screenNtcKohm(r.volts));
        if (std::isnan(c)) {
            r.status = "out of range";
        } else {
            r.celsius = c + (withOffset ? s_ntcOffsetC : 0.0f);
        }
    }
    if (!wasOn) {
        railRelease();      // leave the supply as it was found
    }
    return r;
}

static void ntcOffsetLoad()
{
    nvs_handle_t h;
    if (nvs_open("bench", NVS_READONLY, &h) == ESP_OK) {
        int32_t milli = 0;
        if (nvs_get_i32(h, "ntc_off_mC", &milli) == ESP_OK) {
            s_ntcOffsetC = milli / 1000.0f;
        }
        nvs_close(h);
    }
}

static bool ntcOffsetStore(float offsetC)
{
    nvs_handle_t h;
    if (nvs_open("bench", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_i32(h, "ntc_off_mC", static_cast<int32_t>(lroundf(offsetC * 1000.0f))) == ESP_OK &&
              nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

// ---- Calls that can block for ever ----------------------------------------------------------------
// The modem library waits without a time limit if the modem stops answering.
// Such calls run in their own task while the console task keeps feeding the
// watchdogs and gives up after a time limit. A task that never comes back is
// left behind; the modem is then unusable until the module restarts.
struct Job {
    bool (*run)();
    volatile bool done;
    volatile bool result;
};

static void jobTask(void* arg)
{
    Job* job = static_cast<Job*>(arg);
    job->result = job->run();
    job->done = true;
    vTaskDelete(nullptr);
}

// Returns false if the job did not finish in time (its result is then not valid).
static bool runWithTimeout(bool (*run)(), uint32_t timeoutMs, bool& result)
{
    static Job job;         // static: a job that never finishes still owns it
    job.run = run;
    job.done = false;
    job.result = false;
    if (xTaskCreatePinnedToCore(jobTask, "job", 8192, &job, 2, nullptr, 0) != pdPASS) {
        return false;
    }
    for (uint32_t waited = 0; !job.done && waited < timeoutMs; waited += 50) {
        vTaskDelay(pdMS_TO_TICKS(50));
        feedDogs();
    }
    result = job.result;
    return job.done;
}

// ---- Commands -----------------------------------------------------------------------------------

static bool cmdInit()
{
    BqInitResult r;
    feedDogs();
    return bqInit(r);
}

static void printMeas(const BqMeas& m)
{
    printf("  battery           %d mV\n", m.vbatMv);
    printf("  system            %d mV\n", m.vsysMv);
    printf("  input             %d mV, power %s\n", m.vinMv, m.powerGood ? "good" : "not good");
    printf("  battery current   %+d mA (+ = charging)\n", m.ibatMa);
    printf("  charge state      %d %s, IO8 %s\n", m.chargeState, bqChargeStateName(m.chargeState),
           bqCharging() ? "low (enabled)" : "high (off)");
    if (std::isnan(m.boardC)) printf("  board thermistor  no valid reading\n");
    else                      printf("  board thermistor  %.1f C\n", m.boardC);
    printf("  charger chip      %.1f C\n", m.dieC);
    if (m.fault0 || m.fault1) printf("  FAULTS            0x20 = 0x%02X, 0x21 = 0x%02X\n", m.fault0, m.fault1);
}

static bool cmdMeas()
{
    BqMeas m;
    bool charger = bqMeasure(m);
    printf("meas:\n");
    if (charger) {
        printMeas(m);
    } else {
        printf("  charger           %s\n", bqPresent() ? "measurement FAILED" : "not answering (run init)");
    }
    ScreenNtc n = readScreenNtc();
    if (n.status) printf("  screen thermistor %.3f V: %s\n", n.volts, n.status);
    else          printf("  screen thermistor %.3f V, %.1f C (offset %+.2f C)\n", n.volts, n.celsius, s_ntcOffsetC);
    float chip = temperatureRead();
    if (std::isnan(chip)) printf("  ESP32 chip        no reading\n");
    else                  printf("  ESP32 chip        %.1f C\n", chip);
    return charger;
}

static bool cmdNtc()
{
    ScreenNtc n = readScreenNtc();
    if (n.status) {
        printf("ntc: %.3f V: %s\n", n.volts, n.status);
        return false;
    }
    printf("ntc: %.3f V, %.1f C (offset %+.2f C included)\n", n.volts, n.celsius, s_ntcOffsetC);
    return true;
}

static void cmdNtcCal(const char* arg)
{
    char* end = nullptr;
    float actual = strtof(arg, &end);
    if (end == arg || actual < -40.0f || actual > 125.0f) {
        printf("ntccal: give the real temperature in C, for example: ntccal 23.4\n");
        return;
    }
    ScreenNtc n = readScreenNtc(false);
    if (n.status) {
        printf("ntccal: no valid reading (%.3f V: %s); nothing stored\n", n.volts, n.status);
        return;
    }
    float offset = actual - n.celsius;
    if (fabsf(offset) > NTC_CAL_MAX_C) {
        printf("ntccal: reads %.1f C, you gave %.1f C. A %.1f C correction is too large; nothing stored\n",
               n.celsius, actual, offset);
        return;
    }
    if (!ntcOffsetStore(offset)) {
        printf("ntccal: could not store the offset\n");
        return;
    }
    s_ntcOffsetC = offset;
    printf("ntccal: read %.2f C without offset, offset %+.2f C stored\n", n.celsius, offset);
}

static void cmdRail(bool on)
{
    s_railManual = on;
    if (on) {
        railOn();
    } else {
        railRelease();
    }
    printf("rail: IO0 %s, 3V3 OUT %s\n", on ? "low" : "high", on ? "on" : "off");
}

// Picks the temperature for the screen. Only the screen thermistor allows the
// fast refresh; the fall-backs are rough, so they force the slow one. With no
// reading at all the screen is not refreshed: it could be too cold.
static void setScreenTemperature()
{
    ScreenNtc n = readScreenNtc();
    float celsius = n.celsius;
    const char* source = "screen thermistor";
    bool exact = n.status == nullptr;
    bool have = exact;
    if (!have) {
        BqMeas m;
        if (bqMeasure(m) && !std::isnan(m.boardC)) {
            celsius = m.boardC;
            have = true;
            source = "board thermistor (screen thermistor has no reading)";
        }
    }
    if (!have) {
        float chip = temperatureRead();
        if (!std::isnan(chip) && chip > -60.0f && chip < 130.0f) {
            celsius = chip - ESP_SELF_HEAT_C;
            have = true;
            source = "ESP32 chip less 15 C (no thermistor reading)";
        }
    }
    if (have) {
        displaySetTemperature(static_cast<int>(lroundf(celsius)));
        printf("  temperature for the refresh: %.1f C from the %s\n", celsius, source);
    } else {
        displayClearTemperature();
        printf("  no temperature reading at all\n");
    }
    displayTestForceSlow(!exact);
}

static bool cmdEpd(const char* pattern)
{
    const bool white = strcmp(pattern, "white") == 0;
    const bool black = strcmp(pattern, "black") == 0;
    const bool checker = strcmp(pattern, "checker") == 0;
    const bool text = strcmp(pattern, "text") == 0;
    if (!white && !black && !checker && !text) {
        printf("epd: patterns are white, black, checker, text\n");
        return false;
    }
    if (s_displayStuck) {
        printf("epd: FAIL, the screen did not answer earlier. Check the cable and restart.\n");
        return false;
    }
    if (s_modemHung) {
        printf("epd: refused, the modem is in an unknown state (it may be transmitting). Restart the module.\n");
        return false;
    }
    printf("epd %s:\n", pattern);

    // Measured before the screen is powered, so the text screen shows resting values.
    char lines[DISPLAY_TEXT_LINES][24];
    const char* linePtrs[DISPLAY_TEXT_LINES] = {};
    int lineCount = 0;
    if (text) {
        BqMeas m;
        bool charger = bqMeasure(m);
        ScreenNtc n = readScreenNtc();
        snprintf(lines[lineCount++], sizeof(lines[0]), "WALTER-LINK REV 3");
        snprintf(lines[lineCount++], sizeof(lines[0]), "FW %s", FW_VERSION);
        if (charger) {
            snprintf(lines[lineCount++], sizeof(lines[0]), "BAT %.3f V", m.vbatMv / 1000.0);
            snprintf(lines[lineCount++], sizeof(lines[0]), "SYS %.3f V", m.vsysMv / 1000.0);
            snprintf(lines[lineCount++], sizeof(lines[0]), "IN %.2f V", m.vinMv / 1000.0);
        } else {
            snprintf(lines[lineCount++], sizeof(lines[0]), "NO CHARGER");
        }
        if (n.status) snprintf(lines[lineCount++], sizeof(lines[0]), "SCREEN NTC ---");
        else          snprintf(lines[lineCount++], sizeof(lines[0]), "SCREEN %.1f C", n.celsius);
        for (int i = 0; i < lineCount; i++) linePtrs[i] = lines[i];
    }

    // Power: 3V3 OUT on, 10 ms or more, then the screen switch (done by the screen code).
    railOn();
    if (!s_displayStarted) {
        s_displayStarted = displayInit();
        if (!s_displayStarted) {
            printf("  FAIL  screen task could not start\n");
            railRelease();
            return false;
        }
    }
    setScreenTemperature();
    if (displayGetMode() == DisplayMode::Blocked) {
        printf("  FAIL  not refreshing: no temperature, or outside the panel's -15..60 C range\n");
        if (displayWaitIdle(1000)) {
            displayPowerOff();
        }
        railRelease();
        return false;
    }
    printf("  refresh mode: %s\n", displayGetMode() == DisplayMode::Fast ? "fast" : "slow");

    const int64_t t0 = esp_timer_get_time();
    bool accepted = white ? displayBlank() : black ? displayBlack() : checker ? displayChecker()
                  : displayLines(linePtrs, lineCount);
    bool done = false;
    while (accepted && !done) {
        feedDogs();
        done = displayWaitIdle(250);
        if (!done && (!displayIsHealthy() || (esp_timer_get_time() - t0) / 1000 > EPD_TIMEOUT_MS)) {
            break;
        }
    }
    const long ms = static_cast<long>((esp_timer_get_time() - t0) / 1000);

    if (done) {
        printf("  ok    refreshed in %ld ms (includes powering the panel up)\n", ms);
        displayPowerOff();      // control lines low, IO10 low, then 3V3 OUT off
    } else {
        // The panel library is stuck waiting for the busy line; it cannot be
        // stopped, so only the power is cut.
        s_displayStuck = true;
        printf("  FAIL  %s after %ld ms (no answer on the busy line IO38?)\n",
               accepted ? "screen did not finish" : "request refused", ms);
        pinDrive(PIN_SCREEN_PWR, 0);
    }
    railRelease();
    return done;
}

static bool cmdSd()
{
    static const char* PATH = "/r3test.txt";
    if (s_modemHung) {
        printf("sd: refused, the modem is in an unknown state (it may be transmitting). Restart the module.\n");
        return false;
    }
    printf("sd:\n");
    railOn();
    waitMs(250);            // card power-up
    SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_DAT0);
    feedDogs();
    bool ok = SD_MMC.begin("/sdcard", true /* 1-bit */, false, SDMMC_FREQ_DEFAULT);
    feedDogs();
    if (!ok) {
        printf("  FAIL  card did not mount (no card, or not FAT32)\n");
    } else {
        printf("  ok    mounted, %llu MB\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
        char sent[64];
        snprintf(sent, sizeof(sent), "walter-link rev3 %lld", static_cast<long long>(esp_timer_get_time()));
        File out = SD_MMC.open(PATH, FILE_WRITE);
        bool wrote = out && out.print(sent) == strlen(sent);
        if (out) out.close();
        File in = SD_MMC.open(PATH, FILE_READ);
        String got = in ? in.readString() : String("");
        if (in) in.close();
        bool match = wrote && got == sent;
        bool removed = SD_MMC.remove(PATH) && !SD_MMC.exists(PATH);
        printf("  %s  write\n", wrote ? "ok  " : "FAIL");
        printf("  %s  read back %s\n", match ? "ok  " : "FAIL", match ? "matches" : "does NOT match");
        printf("  %s  delete\n", removed ? "ok  " : "FAIL");
        ok = wrote && match && removed;
        SD_MMC.end();
    }
    // No pull-ups left on the card pins once its supply goes off.
    pinFloat(PIN_SD_CMD);
    pinFloat(PIN_SD_CLK);
    pinFloat(PIN_SD_DAT0);
    railRelease();
    printf("sd: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

static void printModemNotes()
{
    std::string notes;
    if (modemTakeEvents(notes)) {
        printf("%s", notes.c_str());
    }
}

static bool s_lteAttached = false;
static bool s_lteSent = false;

static bool lteJob()
{
    s_lteAttached = modemSetup();
    printModemNotes();
    if (!s_lteAttached) {
        printf("  FAIL  no network registration or no network time\n");
    } else {
        char signal[160];
        if (modemSignal(signal, sizeof(signal))) printf("  ok    attached: %s\n", signal);
        else                                     printf("  ok    attached (cell details not available)\n");
        busArray buses;
        s_lteSent = getData(buses);     // one HTTP POST, and its answer
        printModemNotes();
        printf("  %s  test message: HTTP POST to %s%s\n", s_lteSent ? "ok  " : "FAIL", HTTP_HOST,
               s_lteSent ? ", answer received" : ", no usable answer");
    }
    printf("  radio off: %s\n", modemRadioOff() ? "ok" : "modem did not confirm");
    return s_lteAttached && s_lteSent;
}

// The screen, SD card and Wi-Fi are never used while this runs: commands run
// one at a time and this one only talks to the modem.
static bool cmdLte()
{
    static const uint32_t LTE_TIMEOUT_MS = 420000;  // registration can take 5 minutes, plus clock and message
    if (s_modemHung) {
        printf("lte: FAIL, the modem stopped answering earlier. Restart the module.\n");
        return false;
    }
    printf("lte: attaching (can take a few minutes)\n");
    s_lteAttached = false;
    s_lteSent = false;
    bool pass = false;
    if (!runWithTimeout(lteJob, LTE_TIMEOUT_MS, pass)) {
        s_modemHung = true;
        printf("  FAIL  the modem stopped answering (no reply for %lu s). Is the module's supply strong enough\n"
               "        for the radio? The modem is not used again until the module restarts.\n",
               static_cast<unsigned long>(LTE_TIMEOUT_MS / 1000));
        pass = false;
    }
    printf("lte: %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

// Speaker test (not part of the bring-up specification): two short tones at a
// low level through the I2S amplifier. IO16 is high only while they play.
static bool cmdSpk()
{
    static const int RATE = 16000;
    static const int16_t LEVEL = 14000;             // of 32767: clearly audible, still well below full scale
    static const int TONES_HZ[] = { 600, 1200 };
    static const int TONE_MS = 1500;

    printf("spk: two tones (600 Hz, then 1200 Hz)\n");
    i2s_chan_handle_t tx = nullptr;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.auto_clear = true;                      // silence, not a stuck sample, if data runs out
    if (i2s_new_channel(&channel, &tx, nullptr) != ESP_OK) {
        printf("  FAIL  I2S could not start\n");
        return false;
    }
    i2s_std_clk_config_t clock = I2S_STD_CLK_DEFAULT_CONFIG(RATE);
    i2s_std_slot_config_t slot = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    i2s_std_config_t cfg = {};
    cfg.clk_cfg = clock;
    cfg.slot_cfg = slot;
    cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    cfg.gpio_cfg.bclk = PIN_I2S_BCLK;
    cfg.gpio_cfg.ws = PIN_I2S_LRCLK;
    cfg.gpio_cfg.dout = PIN_I2S_DATA;
    cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    bool ok = i2s_channel_init_std_mode(tx, &cfg) == ESP_OK && i2s_channel_enable(tx) == ESP_OK;

    if (ok) {
        pinDrive(PIN_AMP_EN, 1);
        vTaskDelay(pdMS_TO_TICKS(30));              // amplifier start-up
        static int16_t block[320];                  // 10 ms, left and right
        for (int hz : TONES_HZ) {
            float phase = 0.0f;
            const float step = 2.0f * static_cast<float>(M_PI) * hz / RATE;
            for (int ms = 0; ms < TONE_MS && ok; ms += 10) {
                for (int i = 0; i < 160; i++) {
                    int16_t sample = static_cast<int16_t>(LEVEL * sinf(phase));
                    phase += step;
                    if (phase > 2.0f * static_cast<float>(M_PI)) phase -= 2.0f * static_cast<float>(M_PI);
                    block[2 * i] = sample;
                    block[2 * i + 1] = sample;
                }
                size_t written = 0;
                ok = i2s_channel_write(tx, block, sizeof(block), &written, pdMS_TO_TICKS(200)) == ESP_OK;
                feedDogs();
            }
            vTaskDelay(pdMS_TO_TICKS(150));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        pinDrive(PIN_AMP_EN, 0);
        i2s_channel_disable(tx);
    }
    i2s_del_channel(tx);
    pinDrive(PIN_AMP_EN, 0);
    pinFloat(PIN_I2S_LRCLK);
    pinFloat(PIN_I2S_BCLK);
    pinFloat(PIN_I2S_DATA);
    printf("  %s  %s. IO16 low again.\n", ok ? "ok  " : "FAIL",
           ok ? "tones sent to the amplifier; you should have heard them" : "I2S did not accept the data");
    return ok;
}

// Console input without blocking: one character, or -1 if there is none.
static int readChar()
{
    char c;
    return read(STDIN_FILENO, &c, 1) == 1 ? static_cast<unsigned char>(c) : -1;
}

static void cmdMon(const char* arg)
{
    int seconds = atoi(arg);
    if (seconds < 1) seconds = 5;
    if (seconds > 3600) seconds = 3600;
    printf("mon: one line every %d s, any key stops\n", seconds);
    printf("s,battery_mV,system_mV,input_mV,battery_mA,charge_state,io8_low,board_C,charger_chip_C,screen_C,esp32_C\n");
    const int64_t start = esp_timer_get_time();
    while (true) {
        BqMeas m;
        bool charger = bqMeasure(m);
        ScreenNtc n = readScreenNtc();
        float chip = temperatureRead();
        printf("%lld,", static_cast<long long>((esp_timer_get_time() - start) / 1000000));
        if (charger) printf("%d,%d,%d,%d,%d,%d,%.1f,%.1f,", m.vbatMv, m.vsysMv, m.vinMv, m.ibatMa, m.chargeState,
                            bqCharging() ? 1 : 0, m.boardC, m.dieC);
        else         printf(",,,,,%d,,,", bqCharging() ? 1 : 0);
        if (n.status) printf(",");
        else          printf("%.1f,", n.celsius);
        printf("%.1f\n", chip);
        fflush(stdout);
        for (int waited = 0; waited < seconds * 1000; waited += 50) {
            if (readChar() >= 0) {
                printf("mon: stopped\n");
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            feedDogs();
        }
    }
}

// Section 7 of the specification, then deep sleep. Does not return.
static void cmdSleep(const char* arg)
{
    int seconds = atoi(arg);
    if (seconds < 1) {
        printf("sleep: give the time in seconds, for example: sleep 60\n");
        return;
    }
    printf("sleep: preparing for %d s of deep sleep\n", seconds);

    if (s_displayStarted && !s_displayStuck && displayWaitIdle(1000)) {
        displayPowerOff();
    }
    feedDogs();
    const bool keepCharging = bqPrepareSleep();     // measurement off, watchdog bits checked, I2C released, IO1 low

    pinDrive(PIN_SCREEN_PWR, 0);
    gpio_hold_en(PIN_SCREEN_PWR);
    pinDrive(PIN_3V3_EN, 1);                        // 3V3 OUT off, held through the sleep
    gpio_hold_en(PIN_3V3_EN);
    s_railOn = false;
    if (keepCharging) {
        gpio_hold_en(GPIO_NUM_8);                   // stays low: charging continues
    } else {
        pinFloat(8);                                // the board's pull-up keeps charging off
    }
    gpio_hold_en(GPIO_NUM_1);                       // I2C pull-up supply stays low
    pinDrive(PIN_AMP_EN, 0);
    gpio_hold_en(PIN_AMP_EN);

    // Nothing may pull up or drive high into parts whose supply is now off.
    pinFloat(PIN_SD_CMD);
    pinFloat(PIN_SD_CLK);
    pinFloat(PIN_SD_DAT0);
    pinFloat(PIN_CHG_INT);
    pinFloat(PIN_SCREEN_NTC);
    for (gpio_num_t pin : SCREEN_PINS) {
        pinFloat(pin);
    }

    printf("  IO10 low, IO0 high (3V3 OUT off), IO8 %s, IO1 low, IO16 low\n",
           keepCharging ? "held LOW: charging continues" : "released: charging off");
    bool lowPower = false;
    if (s_modemHung || !runWithTimeout(modemLowPower, 30000, lowPower) || !lowPower) {
        s_modemHung = s_modemHung || !lowPower;
        printf("  WARNING: the modem did not confirm its lowest power state; the sleep current may be high\n");
    } else {
        printf("  modem radio off\n");
    }
    printf("  sleeping now. Wake by timer only.\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));

    // The watchdogs must not fire during the sleep.
    esp_task_wdt_delete(nullptr);
    rtcWatchdogStop();

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    modemSleepNow(static_cast<uint32_t>(seconds));
}

static void cmdWdt()
{
    printf("wdt: hanging on purpose. The task watchdog should reset the module within about 30 s,\n");
    printf("     and init should then run again with the charger still at 3.60 V.\n");
    fflush(stdout);
    volatile bool hang = true;
    while (hang) {
        // no watchdog feed
    }
}

static void cmdAuto()
{
    struct Result { const char* name; bool pass; };
    Result results[6];
    int count = 0;
    printf("auto: init, meas, ntc, sd, epd, lte\n");
    results[count++] = { "init", cmdInit() };
    results[count++] = { "meas", cmdMeas() };
    results[count++] = { "ntc",  cmdNtc() };
    results[count++] = { "sd",   cmdSd() };
    results[count++] = { "epd",  cmdEpd("text") };
    results[count++] = { "lte",  cmdLte() };

    printf("\nauto: summary\n");
    bool all = true;
    for (int i = 0; i < count; i++) {
        printf("  %s  %s\n", results[i].pass ? "PASS" : "FAIL", results[i].name);
        all = all && results[i].pass;
    }
    if (!results[0].pass && bqCharging()) {     // cannot happen; checked because it must not
        bqChargeOff("init failed");
    }
    printf("  IO8 is %s\n", bqCharging() ? "low: charging enabled" : "high: charging off");
    printf("auto: %s\n", all ? "ALL PASS" : "FAILED");
}

static void cmdHelp()
{
    printf("Commands:\n"
           "  init            charger start-up sequence, every step with its read-back\n"
           "  dump            charger registers 0x00..0x48, raw and decoded\n"
           "  meas            one measurement: voltages, current, charge state, temperatures\n"
           "  chg on|off      charging on (if allowed) or off\n"
           "  mon <s>         meas every s seconds as CSV, any key stops\n"
           "  ntc             screen thermistor volts and temperature\n"
           "  ntccal <C>      store an offset so the screen thermistor reads <C> now\n"
           "  rail on|off     3V3 OUT on or off (IO0)\n"
           "  epd <pattern>   refresh the screen: white, black, checker, text\n"
           "  sd              mount, write, read back and delete a test file\n"
           "  lte             attach, print operator and signal, send one test message\n"
           "  spk             two short tones through the speaker amplifier\n"
           "  sleep <s>       deep sleep for s seconds (measure the current at the battery connector)\n"
           "  wdt             hang on purpose to test the watchdog\n"
           "  auto            init, meas, ntc, sd, epd, lte with a pass/fail summary\n");
}

static void runCommand(char* line)
{
    // Split into the command and the rest.
    while (*line == ' ') line++;
    char* arg = strchr(line, ' ');
    if (arg != nullptr) {
        *arg++ = '\0';
        while (*arg == ' ') arg++;
    } else {
        arg = line + strlen(line);
    }
    for (char* p = line; *p; p++) *p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));
    for (char* p = arg; *p; p++) *p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));

    if (*line == '\0') {
        return;
    } else if (!strcmp(line, "init")) {
        cmdInit();
    } else if (!strcmp(line, "dump")) {
        bqDump();
    } else if (!strcmp(line, "meas")) {
        cmdMeas();
    } else if (!strcmp(line, "chg") && !strcmp(arg, "on")) {
        bqChargeOn();
        printf("chg: IO8 is %s\n", bqCharging() ? "LOW, charging enabled" : "high, charging off");
    } else if (!strcmp(line, "chg") && !strcmp(arg, "off")) {
        bqChargeOff("chg off");
        printf("chg: IO8 is %s\n", bqCharging() ? "LOW, charging enabled" : "high, charging off");
    } else if (!strcmp(line, "mon")) {
        cmdMon(arg);
    } else if (!strcmp(line, "ntc")) {
        cmdNtc();
    } else if (!strcmp(line, "ntccal")) {
        cmdNtcCal(arg);
    } else if (!strcmp(line, "rail") && (!strcmp(arg, "on") || !strcmp(arg, "off"))) {
        cmdRail(!strcmp(arg, "on"));
    } else if (!strcmp(line, "epd")) {
        cmdEpd(arg);
    } else if (!strcmp(line, "sd")) {
        cmdSd();
    } else if (!strcmp(line, "lte")) {
        cmdLte();
    } else if (!strcmp(line, "spk")) {
        cmdSpk();
    } else if (!strcmp(line, "sleep")) {
        cmdSleep(arg);
    } else if (!strcmp(line, "wdt")) {
        cmdWdt();
    } else if (!strcmp(line, "auto")) {
        cmdAuto();
    } else if (!strcmp(line, "help") || !strcmp(line, "?")) {
        cmdHelp();
    } else {
        printf("Unknown command \"%s\". Type help.\n", line);
    }
}

// ---- Start-up -----------------------------------------------------------------------------------

static const char* resetName()
{
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "power on";
        case ESP_RST_SW:        return "restart by firmware";
        case ESP_RST_PANIC:     return "crash";
        case ESP_RST_INT_WDT:   return "interrupt watchdog";
        case ESP_RST_TASK_WDT:  return "task watchdog";
        case ESP_RST_WDT:       return "RTC watchdog";
        case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_EXT:       return "reset pin";
        case ESP_RST_USB:       return "reset over USB";
        case ESP_RST_JTAG:      return "reset over JTAG";
        default:                return "other";
    }
}

// Runs beside the console so charging is supervised even during a long
// command: it turns charging off if the charger has reset to its 4.2 V
// default or the board leaves the 10..45 C window.
static void guardTask(void*)
{
    esp_task_wdt_add(nullptr);
    while (true) {
        esp_task_wdt_reset();
        bqGuard();
        vTaskDelay(pdMS_TO_TICKS(GUARD_PERIOD_MS));
    }
}

extern "C" void app_main(void)
{
    // Rule 1: after any reset everything is off and charging is disabled
    // before anything else happens.
    pinsSafe();
    watchdogsStart();

    initArduino();          // the screen library, the ADC and the SD card use the Arduino core

    esp_err_t nvs = nvs_flash_init();
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    ntcOffsetLoad();
    feedDogs();

    printf("\n\nWalter-Link rev 3 bring-up, firmware %s (build %s)\n", FW_VERSION,
           esp_app_get_description()->version);
    printf("Started by: %s\n", resetName());
    printf("Rev 3 boards only. Charging stays off until the charger settings have read back.\n\n");

    cmdInit();
    xTaskCreatePinnedToCore(guardTask, "guard", 4096, nullptr, 3, nullptr, 0);

    printf("\nType help for the commands.\n> ");
    fflush(stdout);

    char line[96];
    size_t len = 0;
    while (true) {
        feedDogs();
        int c = readChar();
        if (c < 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (len == 0) {
                continue;       // second half of CR LF, or an empty line
            }
            printf("\n");
            line[len] = '\0';
            len = 0;
            runCommand(line);
            printf("> ");
            fflush(stdout);
        } else if (c == 0x08 || c == 0x7F) {
            if (len > 0) {
                len--;
                printf("\b \b");
                fflush(stdout);
            }
        } else if (c >= 0x20 && c < 0x7F && len < sizeof(line) - 1) {
            line[len++] = static_cast<char>(c);
            putchar(c);
            fflush(stdout);
        }
    }
}
