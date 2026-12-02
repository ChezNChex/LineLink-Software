// display_adapter.cpp - TEMPORARY helper for testing. See display_adapter.h.

#include "display_adapter.h"
#include "busEntry.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"

static const char* TAG = "display";

static const char* MONTHS[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };

// Routes shown under a different name than the bus data uses. Only an exact
// match is renamed, so if the data itself starts using the display name
// ("202A"), it is shown unchanged.
struct RouteAlias { const char* data; const char* shown; };
static const RouteAlias ROUTE_ALIASES[] = {
    { "2022", "202A" },
};

static std::string routeForDisplay(const std::string& route)
{
    for (const RouteAlias& a : ROUTE_ALIASES)
    {
        if (route == a.data)
        {
            return a.shown;
        }
    }
    return route;
}

// Minute (Unix time / 60) of the previous board, for the minute-change flash.
static time_t s_prevMinute = 0;
static bool   s_havePrev = false;

// Buses due further away than this are not shown.
static const int MAX_ETA_MIN = 120;

static bool clockIsSet(time_t now)
{
    return now > 1700000000;   // after Nov 2023 = someone has set the clock
}

bool boardFromBuses(busArray& buses, DisplayBoard& out, time_t now)
{
    if (!clockIsSet(now))
    {
        ESP_LOGW(TAG, "adapter: clock not set yet, no board built");
        return false;
    }

    DisplayBoard b;
    memset(&b, 0, sizeof(b));

    // The first DISPLAY_ROWS buses due within MAX_ETA_MIN; later ones are not shown.
    int count = 0;
    for (int k = 0; k < buses.size() && count < DISPLAY_ROWS; k++)
    {
        int eta = buses.getETA(k);
        if (eta > MAX_ETA_MIN)
        {
            continue;
        }
        if (eta < 0)
        {
            eta = 0;
        }
        const int i = count++;

        // Copy as-is (no trimming): a route longer than 4 characters is left
        // too long on purpose, so the display rejects it and logs it.
        std::string route = routeForDisplay(buses.getRoute(k));
        strncpy(b.rows[i].route, route.c_str(), sizeof(b.rows[i].route));

        // Minutes from now, as a bare number: the top bar says "ETA (MIN)".
        if (eta == 0)
        {
            strcpy(b.rows[i].eta, "NOW");
        }
        else
        {
            snprintf(b.rows[i].eta, sizeof(b.rows[i].eta), "%d", eta);
        }
        b.rows[i].gpsLost = buses.getGpsLost(k);
    }
    b.rowCount = (uint8_t)count;

    // Minute-change flash: the bottom bar briefly inverted when the minute has
    // changed since the previous board, so people see the sign is live. Not on
    // the first board after start-up, nor on a second board in the same minute,
    // nor when no bus is on the board.
    b.flash = s_havePrev && now / 60 != s_prevMinute && count > 0;
    s_prevMinute = now / 60;
    s_havePrev = true;

    // Formatted into a roomy buffer first, then copied: if a value were ever
    // out of range the field would be left unterminated, which the display
    // treats as invalid and leaves blank.
    struct tm t;
    localtime_r(&now, &t);
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%s %d", MONTHS[t.tm_mon % 12], t.tm_mday);
    strncpy(b.date, tmp, sizeof(b.date));
    int hour12 = t.tm_hour % 12;
    if (hour12 == 0)
    {
        hour12 = 12;
    }
    snprintf(tmp, sizeof(tmp), "%d:%02d %s", hour12, t.tm_min, (t.tm_hour < 12) ? "AM" : "PM");
    strncpy(b.time, tmp, sizeof(b.time));

    b.validForSec = 0;   // display default; TODO tie to the fetch interval

    out = b;
    return true;
}
