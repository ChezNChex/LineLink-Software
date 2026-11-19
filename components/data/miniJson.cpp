#include "miniJson.h"

namespace {

bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/**
 * Locate the first character of the value belonging to `key`.
 * Occurrences of the quoted key that are not followed by ':' are skipped, so
 * a string value that happens to equal a key name is not mistaken for it.
 */
bool findValue(std::string_view json, std::string_view key, size_t& valuePos)
{
    size_t pos = 0;
    while (pos < json.size()) {
        size_t q = json.find('"', pos);
        if (q == std::string_view::npos) {
            return false;
        }
        size_t keyStart = q + 1;
        if (json.compare(keyStart, key.size(), key) == 0 && keyStart + key.size() < json.size() &&
            json[keyStart + key.size()] == '"') {
            size_t i = keyStart + key.size() + 1;
            while (i < json.size() && isSpace(json[i])) {
                ++i;
            }
            if (i < json.size() && json[i] == ':') {
                ++i;
                while (i < json.size() && isSpace(json[i])) {
                    ++i;
                }
                if (i < json.size()) {
                    valuePos = i;
                    return true;
                }
                return false;
            }
        }
        pos = q + 1;
    }
    return false;
}

} // namespace

bool jsonGetInt(std::string_view json, std::string_view key, long& out)
{
    size_t i = 0;
    if (!findValue(json, key, i)) {
        return false;
    }

    bool negative = false;
    if (json[i] == '-') {
        negative = true;
        ++i;
    }

    long value = 0;
    size_t digits = 0;
    while (i < json.size() && json[i] >= '0' && json[i] <= '9') {
        if (digits >= 9) {
            return false; /* Would not fit a 32-bit value, reject. */
        }
        value = value * 10 + (json[i] - '0');
        ++i;
        ++digits;
    }
    if (digits == 0) {
        return false;
    }
    /* The number must be followed by a delimiter. This rejects fractions,
     * exponents and garbage, and also a number at the very end of the text,
     * which is what an answer that was cut off in transit looks like. */
    if (i >= json.size()) {
        return false;
    }
    char after = json[i];
    if (after != ',' && after != '}' && after != ']' && !isSpace(after)) {
        return false;
    }

    out = negative ? -value : value;
    return true;
}

bool jsonGetString(std::string_view json, std::string_view key, char* out, size_t cap)
{
    if (out == nullptr || cap == 0) {
        return false;
    }
    out[0] = '\0';

    size_t i = 0;
    if (!findValue(json, key, i) || json[i] != '"') {
        return false;
    }
    ++i;

    size_t n = 0;
    while (i < json.size()) {
        char c = json[i];
        if (c == '"') {
            out[n] = '\0';
            return true;
        }
        if (c == '\\') {
            ++i;
            if (i >= json.size()) {
                break;
            }
            switch (json[i]) {
            case 'n':
                c = '\n';
                break;
            case 't':
                c = '\t';
                break;
            case 'r':
                c = '\r';
                break;
            case '"':
            case '\\':
            case '/':
                c = json[i];
                break;
            default:
                c = '?'; /* \uXXXX and friends are not needed here. */
                break;
            }
        }
        if (n + 1 >= cap) {
            break;
        }
        out[n++] = c;
        ++i;
    }

    out[0] = '\0';
    return false;
}

size_t jsonAppendEscaped(char* out, size_t cap, size_t& len, std::string_view text)
{
    if (out == nullptr || cap == 0 || len >= cap) {
        return 0;
    }

    size_t consumed = 0;
    for (char c : text) {
        const char* esc = nullptr;
        char single[2] = { c, '\0' };

        switch (c) {
        case '"':
            esc = "\\\"";
            break;
        case '\\':
            esc = "\\\\";
            break;
        case '\n':
            esc = "\\n";
            break;
        case '\r':
            esc = "";
            break;
        case '\t':
            esc = " ";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7f) {
                esc = "?"; /* Keep the payload plain ASCII. */
            } else {
                esc = single;
            }
            break;
        }

        size_t need = 0;
        while (esc[need] != '\0') {
            ++need;
        }
        if (len + need + 1 > cap) {
            break;
        }
        for (size_t k = 0; k < need; ++k) {
            out[len++] = esc[k];
        }
        ++consumed;
    }

    out[len] = '\0';
    return consumed;
}
