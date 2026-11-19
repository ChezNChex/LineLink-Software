#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Debug logging to the SD card.
 *
 * Everything written through ESP_LOGx is copied into a RAM buffer. The buffer
 * is appended to a per-day file on the SD card in one go, normally right
 * before the sign goes to sleep. The card is only mounted for that write so
 * it spends almost all of its time idle.
 *
 * Files: /sdcard/LOG/YYYYMMDD.TXT. A cycle that ends before the clock was
 * set goes to NOTIME.TXT, which starts over when it reaches the size limit.
 */

struct SdLogStats {
    bool enabled = false;       ///< SD logging compiled in.
    bool lastFlushOk = false;   ///< Result of the most recent flush.
    uint32_t droppedBytes = 0;  ///< Log bytes lost because the RAM buffer was full.
    uint32_t writtenBytes = 0;  ///< Bytes written to the card since boot.
};

/** Start capturing ESP log output. Call once, as early as possible. */
void sdLogInstall();

/**
 * Append the captured log to today's file.
 *
 * @param header Optional line written before the captured log, typically the
 * wall clock time and boot counters. May be NULL.
 * @return true when the card works. A daily file that reached its size limit
 * still counts as a working card, the log is dropped then.
 */
bool sdLogFlush(const char* header);

/**
 * Tell the logger that the cycle ended in an orderly way (call right before
 * sleeping or restarting). Without this call the last 1.5 KB of log output is
 * kept in RTC memory and written at the start of the next cycle's log, which
 * is how the log of a cycle that hung, crashed or browned out is recovered.
 */
void sdLogCycleEnded();

/** A new cycle begins without a restart (light sleep mode). */
void sdLogCycleStarted();

/**
 * Copy the most recent captured log output that is still in RAM.
 *
 * @return Number of bytes copied, the output is NUL terminated.
 */
size_t sdLogCopyRecent(char* out, size_t cap);

/** Throw the captured log away without touching the card. */
void sdLogDiscard();

/**
 * Read the end of the most recently written log file.
 *
 * @param out Receives the text, NUL terminated.
 * @param cap Size of the buffer.
 * @return Number of bytes read, 0 when unavailable.
 */
size_t sdLogReadTail(char* out, size_t cap);

/** Delete the oldest daily files, keeping CONFIG_LINELINK_SD_KEEP_FILES. */
void sdLogPrune();

SdLogStats sdLogGetStats();
