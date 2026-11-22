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

    int count = buses.size();
    if (count > DISPLAY_ROWS)
    {
        count = DISPLAY_ROWS;
    }
    for (int i = 0; i < count; i++)
    {
        // Copy as-is (no trimming): a route longer than 4 characters is left
        // too long on purpose, so the display rejects it and logs it.
        std::string route = buses.getRoute(i);
        strncpy(b.rows[i].route, route.c_str(), sizeof(b.rows[i].route));

        int eta = buses.getETA(i);   // minutes from now
        if (eta <= 0)
        {
            strcpy(b.rows[i].eta, "NOW");
        }
        else if (eta <= 99)
        {
            snprintf(b.rows[i].eta, sizeof(b.rows[i].eta), "%d MIN", eta);
        }
        else
        {
            strcpy(b.rows[i].eta, "1+ HR");   // TODO: hour format not decided yet
        }
        b.rows[i].flash = false;
        b.rows[i].gpsLost = buses.getGpsLost(i);
    }
    b.rowCount = (uint8_t)count;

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
