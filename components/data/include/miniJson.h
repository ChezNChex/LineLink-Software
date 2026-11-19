#pragma once

#include <cstddef>
#include <string_view>

/**
 * Minimal JSON helpers for the small, flat documents exchanged with the
 * LineLink gateway. Keys are looked up anywhere in the document, so every key
 * must be unique across nesting levels. No ESP-IDF dependencies.
 */

/** Find `"key": <integer>`. Returns false when missing or not an integer. */
bool jsonGetInt(std::string_view json, std::string_view key, long& out);

/**
 * Find `"key": "<string>"` and copy the unescaped value into `out`.
 * Returns false when missing, not a string, or it does not fit.
 */
bool jsonGetString(std::string_view json, std::string_view key, char* out, size_t cap);

/**
 * Append `text` to `out` escaped for use inside a JSON string, always leaving
 * the result NUL terminated.
 *
 * @param out Destination buffer.
 * @param cap Size of the destination buffer.
 * @param[in,out] len Current length of the string in `out`.
 * @return Number of characters consumed from `text`. This is less than
 * text.size() when the buffer filled up.
 */
size_t jsonAppendEscaped(char* out, size_t cap, size_t& len, std::string_view text);
