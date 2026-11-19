#include "departureParser.h"

#include <algorithm>
#include <string>
#include <vector>

namespace {

constexpr std::string_view kRouteMarker = "class=\"route-abbr";
constexpr std::string_view kEdtMarker = "class=\"edt-cell";
constexpr std::string_view kStatusMarker = "class=\"status-cell";
constexpr size_t kMaxRouteLen = 12;
/** Upper bound on rows considered, far above what fits the receive buffer. */
constexpr size_t kMaxRows = 96;

struct Candidate {
    std::string_view route;
    int eta;
};

/** Route labels are short printable text such as "21" or "2022". */
bool validRoute(std::string_view route)
{
    if (route.empty() || route.size() > kMaxRouteLen) {
        return false;
    }
    for (char c : route) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u >= 0x7f || c == '<' || c == '>') {
            return false;
        }
    }
    return true;
}

bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && isSpace(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isSpace(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

/**
 * Text between the '>' that closes the tag containing `markerPos` and the
 * next '<', both within `row`. Returns false when the element is not
 * complete inside the row.
 */
bool elementText(std::string_view row, size_t markerPos, std::string_view& text)
{
    size_t open = row.find('>', markerPos);
    if (open == std::string_view::npos) {
        return false;
    }
    size_t close = row.find('<', open + 1);
    if (close == std::string_view::npos) {
        return false;
    }
    text = trim(row.substr(open + 1, close - open - 1));
    return true;
}

/** The bus will not serve this stop (detour). */
bool isSkipped(std::string_view row)
{
    size_t status = row.find(kStatusMarker);
    if (status == std::string_view::npos) {
        return false;
    }
    size_t tagEnd = row.find('>', status);
    if (tagEnd == std::string_view::npos) {
        return false;
    }
    if (row.substr(status, tagEnd - status).find("skipped") != std::string_view::npos) {
        return true;
    }
    std::string_view text;
    return elementText(row, status, text) && text == "Skipped";
}

} // namespace

bool parseClockTime(std::string_view text, int& minuteOfDay)
{
    text = trim(text);
    size_t i = 0;

    int hour = 0;
    size_t digits = 0;
    while (i < text.size() && isDigit(text[i]) && digits < 2) {
        hour = hour * 10 + (text[i] - '0');
        ++i;
        ++digits;
    }
    if (digits == 0 || i >= text.size() || text[i] != ':') {
        return false;
    }
    ++i;

    int minute = 0;
    digits = 0;
    while (i < text.size() && isDigit(text[i]) && digits < 2) {
        minute = minute * 10 + (text[i] - '0');
        ++i;
        ++digits;
    }
    if (digits != 2) {
        return false;
    }

    /* Optional ":SS" which is ignored. */
    if (i + 2 < text.size() && text[i] == ':' && isDigit(text[i + 1]) && isDigit(text[i + 2])) {
        i += 3;
    }

    while (i < text.size() && isSpace(text[i])) {
        ++i;
    }
    if (i + 1 >= text.size()) {
        return false;
    }
    char meridiem = text[i];
    char m = text[i + 1];
    if (m != 'M' && m != 'm') {
        return false;
    }
    bool pm;
    if (meridiem == 'P' || meridiem == 'p') {
        pm = true;
    } else if (meridiem == 'A' || meridiem == 'a') {
        pm = false;
    } else {
        return false;
    }
    if (i + 2 != text.size()) {
        return false;
    }

    if (hour < 1 || hour > 12 || minute > 59) {
        return false;
    }

    /* 12 AM is hour 0 and 12 PM is hour 12. */
    int hour24 = hour % 12;
    if (pm) {
        hour24 += 12;
    }
    minuteOfDay = hour24 * 60 + minute;
    return true;
}

int etaMinutes(int departureMinuteOfDay, int nowMinuteOfDay)
{
    int diff = departureMinuteOfDay - nowMinuteOfDay;
    /* The page only carries a time of day. Anything more than half a day
     * away is assumed to be on the other side of midnight. */
    if (diff < -720) {
        diff += 1440;
    } else if (diff > 720) {
        diff -= 1440;
    }
    return diff;
}

bool looksLikeStopPage(std::string_view html)
{
    size_t start = html.find("id=\"StopID\"");
    if (start == std::string_view::npos) {
        return false;
    }
    /* Every page ends with this container after the departure tables; a
     * response cut short on the way does not have it. */
    return html.find("class=\"left-container\"", start) != std::string_view::npos;
}

ParseStats parseDepartures(std::string_view html, int nowMinuteOfDay, busArray& out,
                           size_t maxEntries)
{
    ParseStats stats;
    out.clear();

    std::vector<Candidate> upcoming;

    size_t pos = html.find(kRouteMarker);
    while (pos != std::string_view::npos && static_cast<size_t>(stats.rows) < kMaxRows) {
        size_t next = html.find(kRouteMarker, pos + kRouteMarker.size());
        size_t rowEnd = (next == std::string_view::npos) ? html.size() : next;
        /* Everything is looked up inside the row, so a row without a time can
         * never borrow the time of the next one. */
        std::string_view row = html.substr(pos, rowEnd - pos);
        ++stats.rows;

        std::string_view routeText;
        std::string_view timeText;
        int departure = 0;

        size_t edt = row.find(kEdtMarker);
        bool haveCells = elementText(row, 0, routeText) && validRoute(routeText) &&
                         edt != std::string_view::npos && elementText(row, edt, timeText);

        if (!haveCells) {
            ++stats.malformed;
        } else if (timeText.empty()) {
            ++stats.done;
        } else if (!parseClockTime(timeText, departure)) {
            ++stats.malformed;
        } else if (isSkipped(row)) {
            ++stats.skipped;
        } else {
            int eta = etaMinutes(departure, nowMinuteOfDay);
            if (eta < 0) {
                ++stats.departed;
            } else {
                upcoming.push_back(Candidate { routeText, eta });
            }
        }

        pos = next;
    }

    /* The page is grouped by route, so sort before cutting: the cap must
     * never drop the soonest bus. */
    std::stable_sort(upcoming.begin(), upcoming.end(),
                     [](const Candidate& a, const Candidate& b) { return a.eta < b.eta; });
    if (upcoming.size() > maxEntries) {
        upcoming.resize(maxEntries);
    }
    for (const Candidate& c : upcoming) {
        out.setEntry(std::string(c.route), c.eta);
    }
    stats.kept = static_cast<int>(upcoming.size());

    return stats;
}
