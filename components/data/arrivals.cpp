// arrivals.cpp - see arrivals.h.
//
// Page layout this reads (one of these per bus):
//   <div class="route-abbr" style="...">
//       21
//   </div>
//   ...
//   <div class="edt-cell ontime">
//   7:51 PM
//   </div>

#include "arrivals.h"

#include <cstring>
#include <string>

static const char* ROUTE_MARK = "<div class=\"route-abbr";
static const char* EDT_MARK   = "<div class=\"edt-cell";
static const char* PAGE_MARK  = "map_stop_popup";    // outermost element of the stop page

static bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

int parseClockTime(const char* text, int len)
{
    int i = 0;
    while (i < len && isSpace(text[i])) i++;

    int hour = 0, digits = 0;
    while (i < len && isDigit(text[i]) && digits < 2) { hour = hour * 10 + (text[i] - '0'); i++; digits++; }
    if (digits == 0 || i >= len || text[i] != ':') return -1;
    i++;

    int minute = 0;
    digits = 0;
    while (i < len && isDigit(text[i]) && digits < 2) { minute = minute * 10 + (text[i] - '0'); i++; digits++; }
    if (digits != 2 || minute > 59) return -1;

    while (i < len && isSpace(text[i])) i++;
    if (i + 1 >= len) return -1;
    char half = text[i];
    char m = text[i + 1];
    if (m != 'M' && m != 'm') return -1;
    bool pm;
    if (half == 'P' || half == 'p') pm = true;
    else if (half == 'A' || half == 'a') pm = false;
    else return -1;
    if (hour < 1 || hour > 12) return -1;

    // 12 AM is hour 0 and 12 PM is hour 12.
    if (hour == 12) hour = 0;
    if (pm) hour += 12;
    return hour * 60 + minute;
}

// Finds the text between the '>' that closes the tag at `tag` and the next '<'.
// Returns false if the page ends first.
static bool tagText(const char* tag, const char*& begin, const char*& end)
{
    const char* open = strchr(tag, '>');
    if (open == nullptr) return false;
    const char* close = strchr(open + 1, '<');
    if (close == nullptr) return false;
    begin = open + 1;
    end = close;
    while (begin < end && isSpace(*begin)) begin++;
    while (end > begin && isSpace(end[-1])) end--;
    return true;
}

int parseArrivals(const char* html, int nowMinuteOfDay, busArray& out)
{
    out.clear();
    if (html == nullptr) return -1;
    if (strstr(html, PAGE_MARK) == nullptr && strstr(html, ROUTE_MARK) == nullptr) return -1;

    int rows = 0;
    const char* pos = html;
    while (true) {
        const char* routeTag = strstr(pos, ROUTE_MARK);
        if (routeTag == nullptr) break;
        const char* edtTag = strstr(routeTag, EDT_MARK);
        if (edtTag == nullptr) break;           // page cut off in the middle of a row
        pos = edtTag + strlen(EDT_MARK);

        // A row with no time cell of its own would otherwise borrow the next row's.
        const char* nextRoute = strstr(routeTag + strlen(ROUTE_MARK), ROUTE_MARK);
        if (nextRoute != nullptr && nextRoute < edtTag) {
            pos = nextRoute;
            continue;
        }

        const char *routeBegin, *routeEnd, *timeBegin, *timeEnd;
        if (!tagText(routeTag, routeBegin, routeEnd)) break;
        if (!tagText(edtTag, timeBegin, timeEnd)) break;
        rows++;

        int routeLen = static_cast<int>(routeEnd - routeBegin);
        int clock = parseClockTime(timeBegin, static_cast<int>(timeEnd - timeBegin));
        if (routeLen <= 0 || routeLen > 16 || clock < 0) continue;

        // Minutes from now, across midnight in either direction.
        int eta = clock - nowMinuteOfDay;
        if (eta < -720) eta += 1440;
        if (eta > 720) eta -= 1440;
        if (eta < 0) continue;                  // already left

        out.setEntry(std::string(routeBegin, routeLen), eta);
    }
    return rows;
}
