#include "sdLog.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <esp_attr.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

#if CONFIG_LINELINK_SD_ENABLE
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <driver/gpio.h>
#include <driver/sdmmc_host.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#endif

[[maybe_unused]] static constexpr const char* TAG = "sdlog";

#if CONFIG_LINELINK_SD_ENABLE && CONFIG_LINELINK_SD_PIN_POWER >= 0
/* The walter-link board switches the card's 3.3 V supply with an active-low enable. */
#if CONFIG_LINELINK_SD_POWER_ACTIVE_LOW
static constexpr uint32_t SD_POWER_ON = 0;
#else
static constexpr uint32_t SD_POWER_ON = 1;
#endif
static constexpr uint32_t SD_POWER_OFF = 1 - SD_POWER_ON;
#endif

/** Longest single log line that is captured, longer lines are truncated. */
static constexpr size_t MAX_LINE = 192;

static char s_buf[CONFIG_LINELINK_LOG_BUFFER_BYTES];
static size_t s_len = 0;
static uint32_t s_dropped = 0;
static uint32_t s_written = 0;
static bool s_lastFlushOk = false;
static bool s_pruneRequested = false;
static vprintf_like_t s_prevVprintf = nullptr;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/**
 * The most recent log output, kept in RTC memory so it survives a watchdog
 * sleep, a panic or a brownout. It is emptied when a cycle ends normally; if
 * it still holds text at the next start, that text is the end of a cycle
 * that never got to write its log.
 */
static constexpr uint32_t TAIL_MAGIC = 0x4C4C5431; /* "LLT1" */
struct LogTail {
    uint32_t magic;
    uint32_t len;
    char data[1536];
};
static RTC_NOINIT_ATTR LogTail s_tail;
/** Set once the cycle ended in an orderly way: later lines are not a crash trail. */
static bool s_tailClosed = false;

/** Append to the RTC tail, discarding the oldest half when it is full. Lock held. */
static void tailAppend(const char* text, size_t len)
{
    if (len > sizeof(s_tail.data) / 2) {
        text += len - sizeof(s_tail.data) / 2;
        len = sizeof(s_tail.data) / 2;
    }
    if (s_tail.len + len > sizeof(s_tail.data)) {
        size_t keep = sizeof(s_tail.data) / 2;
        if (keep > s_tail.len) {
            keep = s_tail.len;
        }
        memmove(s_tail.data, s_tail.data + s_tail.len - keep, keep);
        s_tail.len = keep;
    }
    memcpy(s_tail.data + s_tail.len, text, len);
    s_tail.len += len;
}

/** Called by ESP-IDF for every log line, from any task. */
static int captureVprintf(const char* fmt, va_list args)
{
    char line[MAX_LINE];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (n > 0) {
        size_t len = static_cast<size_t>(n);
        if (len >= sizeof(line)) {
            len = sizeof(line) - 1;
            line[len - 1] = '\n'; /* Keep truncated lines terminated. */
        }

        portENTER_CRITICAL(&s_lock);
        if (s_len + len <= sizeof(s_buf)) {
            memcpy(s_buf + s_len, line, len);
            s_len += len;
        } else {
            s_dropped += len;
        }
        if (!s_tailClosed) {
            tailAppend(line, len);
        }
        portEXIT_CRITICAL(&s_lock);
    }

    return s_prevVprintf != nullptr ? s_prevVprintf(fmt, args) : vprintf(fmt, args);
}

void sdLogInstall()
{
    if (s_prevVprintf != nullptr) {
        return;
    }

    /* Recover what the previous cycle logged if it never wrote its log. */
    if (s_tail.magic == TAIL_MAGIC && s_tail.len > 0 && s_tail.len <= sizeof(s_tail.data)) {
        static const char begin[] = "--- end of a previous cycle that did not write its log ---\n";
        static const char end[] = "--- end of recovered log ---\n";
        memcpy(s_buf, begin, sizeof(begin) - 1);
        s_len = sizeof(begin) - 1;
        memcpy(s_buf + s_len, s_tail.data, s_tail.len);
        s_len += s_tail.len;
        if (s_buf[s_len - 1] != '\n') {
            s_buf[s_len++] = '\n';
        }
        memcpy(s_buf + s_len, end, sizeof(end) - 1);
        s_len += sizeof(end) - 1;
    }
    s_tail.magic = TAIL_MAGIC;
    s_tail.len = 0;

#if CONFIG_LINELINK_SD_ENABLE && CONFIG_LINELINK_SD_PIN_POWER >= 0
    /* Make sure the card is off until it is needed. */
    gpio_num_t pin = static_cast<gpio_num_t>(CONFIG_LINELINK_SD_PIN_POWER);
    gpio_hold_dis(pin);
    gpio_set_level(pin, SD_POWER_OFF);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_hold_en(pin);
#endif

    s_prevVprintf = esp_log_set_vprintf(captureVprintf);
}

void sdLogCycleEnded()
{
    portENTER_CRITICAL(&s_lock);
    s_tail.len = 0;
    s_tailClosed = true;
    portEXIT_CRITICAL(&s_lock);
}

void sdLogCycleStarted()
{
    portENTER_CRITICAL(&s_lock);
    s_tailClosed = false;
    portEXIT_CRITICAL(&s_lock);
}

size_t sdLogCopyRecent(char* out, size_t cap)
{
    if (out == nullptr || cap < 2) {
        return 0;
    }
    portENTER_CRITICAL(&s_lock);
    size_t n = s_len < cap - 1 ? s_len : cap - 1;
    memcpy(out, s_buf + s_len - n, n);
    portEXIT_CRITICAL(&s_lock);
    out[n] = '\0';
    return n;
}

void sdLogPrune()
{
    s_pruneRequested = true;
}

SdLogStats sdLogGetStats()
{
    SdLogStats stats;
#if CONFIG_LINELINK_SD_ENABLE
    stats.enabled = true;
#endif
    stats.lastFlushOk = s_lastFlushOk;
    portENTER_CRITICAL(&s_lock);
    stats.droppedBytes = s_dropped;
    portEXIT_CRITICAL(&s_lock);
    stats.writtenBytes = s_written;
    return stats;
}

/** Drop the first `n` captured bytes, they were written or given up on. */
static void consume(size_t n, bool lost)
{
    portENTER_CRITICAL(&s_lock);
    if (n > s_len) {
        n = s_len;
    }
    memmove(s_buf, s_buf + n, s_len - n);
    s_len -= n;
    if (lost) {
        s_dropped += n;
    }
    portEXIT_CRITICAL(&s_lock);
}

void sdLogDiscard()
{
    portENTER_CRITICAL(&s_lock);
    size_t n = s_len;
    portEXIT_CRITICAL(&s_lock);
    consume(n, true);
}

#if CONFIG_LINELINK_SD_ENABLE

#define MOUNT_POINT "/sdcard"
#define LOG_DIR MOUNT_POINT "/LOG"

static sdmmc_card_t* s_card = nullptr;

static void cardPower(bool on)
{
#if CONFIG_LINELINK_SD_PIN_POWER >= 0
    gpio_num_t pin = static_cast<gpio_num_t>(CONFIG_LINELINK_SD_PIN_POWER);
    gpio_hold_dis(pin);
    gpio_set_level(pin, on ? SD_POWER_ON : SD_POWER_OFF);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    if (on) {
        vTaskDelay(pdMS_TO_TICKS(250)); /* Let the supply settle and the card start. */
    } else {
        gpio_hold_en(pin); /* Keep the card off through deep sleep. */
    }
#else
    (void) on;
#endif
}

static void unmountCard()
{
    if (s_card != nullptr) {
        esp_vfs_fat_sdcard_unmount(MOUNT_POINT, s_card);
        s_card = nullptr;
    }
    cardPower(false);
}

static bool mountCard()
{
    if (s_card != nullptr) {
        return true;
    }

    cardPower(true);

    /* SD-MMC in 1-bit mode: CLK, CMD and DAT0 only, as wired on the board. */
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_1BIT;
    host.max_freq_khz = CONFIG_LINELINK_SD_FREQ_KHZ;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = static_cast<gpio_num_t>(CONFIG_LINELINK_SD_PIN_CLK);
    slot.cmd = static_cast<gpio_num_t>(CONFIG_LINELINK_SD_PIN_CMD);
    slot.d0 = static_cast<gpio_num_t>(CONFIG_LINELINK_SD_PIN_D0);
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_mount_config_t mountConfig = {};
    mountConfig.format_if_mount_failed = false;
    mountConfig.max_files = 2;
    mountConfig.allocation_unit_size = 16 * 1024;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot, &mountConfig, &s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(err));
        s_card = nullptr;
        unmountCard();
        return false;
    }

    return true;
}

/** Path of the file for the current local date. */
static void currentLogPath(char* path, size_t cap)
{
    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);

    /* Before the first clock sync the date is 1970, keep those lines apart. */
    if (local.tm_year + 1900 < 2024) {
        snprintf(path, cap, LOG_DIR "/NOTIME.TXT");
    } else {
        snprintf(path, cap, LOG_DIR "/%04d%02d%02d.TXT", local.tm_year + 1900, local.tm_mon + 1,
                 local.tm_mday);
    }
}

static bool isDailyLogName(const char* name)
{
    if (strlen(name) != 12) {
        return false;
    }
    for (int i = 0; i < 8; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return strcasecmp(name + 8, ".TXT") == 0;
}

/** Delete the oldest daily files until at most `keep` are left. */
static void pruneMounted(int keep)
{
    /* Bounded so a card full of files cannot keep the sign awake. */
    for (int round = 0; round < 16; ++round) {
        DIR* dir = opendir(LOG_DIR);
        if (dir == nullptr) {
            return;
        }

        int count = 0;
        char oldest[16] = { 0 };
        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            if (!isDailyLogName(entry->d_name)) {
                continue;
            }
            ++count;
            /* Names are dates, so the smallest name is the oldest file. */
            if (oldest[0] == '\0' || strcasecmp(entry->d_name, oldest) < 0) {
                strlcpy(oldest, entry->d_name, sizeof(oldest));
            }
        }
        closedir(dir);

        if (count <= keep || oldest[0] == '\0') {
            return;
        }

        char path[48];
        snprintf(path, sizeof(path), LOG_DIR "/%s", oldest);
        if (unlink(path) != 0) {
            ESP_LOGW(TAG, "Could not delete %s", path);
            return;
        }
        ESP_LOGI(TAG, "Deleted old log %s", path);
    }
}

bool sdLogFlush(const char* header)
{
    portENTER_CRITICAL(&s_lock);
    size_t n = s_len;
    portEXIT_CRITICAL(&s_lock);

    if (n == 0 && header == nullptr && !s_pruneRequested) {
        return true;
    }

    bool ok = false;
    bool cardOk = false;
    if (mountCard()) {
        mkdir(LOG_DIR, 0775); /* Fails harmlessly when it already exists. */

        char path[48];
        currentLogPath(path, sizeof(path));

        struct stat st = {};
        bool full = stat(path, &st) == 0 &&
                    st.st_size >= static_cast<off_t>(CONFIG_LINELINK_SD_MAX_FILE_KB) * 1024;
        /* The no-clock file is never pruned by date, so start it over when it
         * is full: the newest lines are the ones that matter. */
        bool restart = full && strstr(path, "NOTIME") != nullptr;

        if (full && !restart) {
            /* The card works, this is not a card failure. */
            ESP_LOGW(TAG, "%s reached its size limit, log dropped", path);
            cardOk = true;
        } else {
            FILE* file = fopen(path, restart ? "w" : "a");
            if (file == nullptr) {
                ESP_LOGE(TAG, "Could not open %s", path);
            } else {
                bool wrote = true;
                if (header != nullptr) {
                    wrote = fputs(header, file) >= 0 && fputc('\n', file) != EOF;
                }
                /* Bytes [0, n) are stable: other tasks only append behind them. */
                if (wrote && n > 0) {
                    wrote = fwrite(s_buf, 1, n, file) == n;
                }
                ok = (fclose(file) == 0) && wrote;
                cardOk = ok;
                if (ok) {
                    s_written += n;
                } else {
                    ESP_LOGE(TAG, "Write to %s failed", path);
                }
            }
        }

        if (s_pruneRequested) {
            s_pruneRequested = false;
            pruneMounted(CONFIG_LINELINK_SD_KEEP_FILES);
        }

        unmountCard();
    }

    consume(n, !ok);
    s_lastFlushOk = cardOk;
    return cardOk;
}

size_t sdLogReadTail(char* out, size_t cap)
{
    if (out == nullptr || cap < 2) {
        return 0;
    }
    out[0] = '\0';

    if (!mountCard()) {
        return 0;
    }

    size_t got = 0;
    char path[48];
    currentLogPath(path, sizeof(path));

    FILE* file = fopen(path, "r");
    if (file != nullptr) {
        if (fseek(file, 0, SEEK_END) == 0) {
            long size = ftell(file);
            long want = static_cast<long>(cap - 1);
            long start = size > want ? size - want : 0;
            if (size > 0 && fseek(file, start, SEEK_SET) == 0) {
                got = fread(out, 1, cap - 1, file);
            }
            if (start > 0) {
                /* Start at a line boundary. */
                char* newline = static_cast<char*>(memchr(out, '\n', got));
                if (newline != nullptr) {
                    size_t skip = static_cast<size_t>(newline - out) + 1;
                    memmove(out, out + skip, got - skip);
                    got -= skip;
                }
            }
        }
        fclose(file);
    }
    out[got] = '\0';

    unmountCard();
    return got;
}

#else /* !CONFIG_LINELINK_SD_ENABLE */

bool sdLogFlush(const char* header)
{
    (void) header;
    portENTER_CRITICAL(&s_lock);
    size_t n = s_len;
    portEXIT_CRITICAL(&s_lock);
    consume(n, false);
    s_pruneRequested = false;
    s_lastFlushOk = false;
    return false;
}

size_t sdLogReadTail(char* out, size_t cap)
{
    if (out != nullptr && cap > 0) {
        out[0] = '\0';
    }
    return 0;
}

#endif
