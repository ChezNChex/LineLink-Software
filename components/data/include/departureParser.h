#pragma once

#include <cstddef>
#include <string_view>

#include "busEntry.h"

/**
 * Parsing of the Wichita Transit InfoPoint "Stops/Detail" HTML fragment.
 *
 * This file has no ESP-IDF dependencies so it can be unit tested on a PC
 * (see tests/host).
 */

struct ParseStats {
    int rows = 0;      ///< Departure rows found on the page.
    int kept = 0;      ///< Rows stored in the output array.
    int departed = 0;  ///< Rows left out because the bus has already left.
    int skipped = 0;   ///< Rows left out because the bus will not serve the stop ("Skipped").
    int done = 0;      ///< Rows left out because they carry no time (finished trips).
    int malformed = 0; ///< Rows left out because they could not be parsed.
};

/**
 * Parse a 12 hour clock time such as "12:53 PM" or "1:21 AM".
 *
 * @param text Text containing the time, surrounding whitespace is ignored.
 * @param[out] minuteOfDay Minutes since local midnight, 0..1439.
 * @return true when the text was a valid time.
 */
bool parseClockTime(std::string_view text, int& minuteOfDay);

/**
 * Minutes from now until a departure, both given as minutes since local
 * midnight. Handles departures that fall after midnight. A negative result
 * means the departure is in the past.
 */
int etaMinutes(int departureMinuteOfDay, int nowMinuteOfDay);

/**
 * True when the body is a complete stop detail page (start and end both
 * present), which tells a page with no departures apart from an error page
 * or a truncated response. Note that the transit site answers with a valid
 * "No Service Today" page for stop ids that do not exist.
 */
bool looksLikeStopPage(std::string_view html);

/**
 * Extract upcoming departures from the page.
 *
 * The output array is cleared first and filled soonest-first. Buses that
 * already left or that skip the stop are not stored. When the page lists
 * more than maxEntries upcoming departures the soonest ones are kept.
 *
 * @param html The response body.
 * @param nowMinuteOfDay Current local time in minutes since midnight.
 * @param[out] out Receives one entry per upcoming departure.
 * @param maxEntries Upper bound on stored entries.
 */
ParseStats parseDepartures(std::string_view html, int nowMinuteOfDay, busArray& out,
                           size_t maxEntries = 16);
