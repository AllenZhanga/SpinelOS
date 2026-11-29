#pragma once

#include "dictionary.hpp"
#include <glib.h>
#include <algorithm>
#include <string>
#include <string_view>

namespace spinel::ime {

// Transient, bounded context used only to recognize application acknowledgments.
// It never supplies text to an application, a log, or the learning dictionary.
struct TextState {
    std::string text;
    std::size_t cursor = 0, anchor = 0;
    bool known = false, windowed = false;

    void clear() { std::fill(text.begin(), text.end(), '\0'); text.clear(); cursor = anchor = 0; known = windowed = false; }
    void assign(std::string_view value, std::size_t next_cursor, std::size_t next_anchor) {
        const auto boundary = [&](std::size_t offset) {
            return offset <= value.size() && (offset == value.size() || (static_cast<unsigned char>(value[offset]) & 0xc0) != 0x80);
        };
        if (value.size() > max_text_bytes || !boundary(next_cursor) || !boundary(next_anchor) ||
            !g_utf8_validate(value.data(), static_cast<gssize>(value.size()), nullptr)) { clear(); return; }
        text = value; cursor = next_cursor; anchor = next_anchor; known = true;
        windowed = value.size() >= max_text_bytes - 4;
    }
    bool matches(const TextState &other) const {
        return known && other.known && cursor == other.cursor && anchor == other.anchor && text == other.text;
    }
    bool matches_edit(const TextState &other) const {
        if (matches(other)) return true;
        // After Backspace at the end of a large field, toolkits replenish the
        // left side of their 4 KiB context window. Compare the unchanged suffix,
        // never a short fragment or a context with a selection/interior cursor.
        return known && other.known && (windowed || other.windowed) &&
            text.size() >= 64 && other.text.size() >= 64 && cursor == text.size() && anchor == cursor &&
            other.cursor == other.text.size() && other.anchor == other.cursor &&
            (text.ends_with(other.text) || other.text.ends_with(text));
    }
    void insert(std::string_view value) {
        if (!known) return;
        const auto first = std::min(cursor, anchor), last = std::max(cursor, anchor);
        if (text.size() - (last - first) + value.size() > max_text_bytes) { clear(); return; }
        text.replace(first, last - first, value);
        cursor = anchor = first + value.size();
    }
    std::size_t previous() const {
        return cursor ? static_cast<std::size_t>(g_utf8_find_prev_char(text.data(), text.data() + cursor) - text.data()) : 0;
    }
    std::size_t next() const {
        return cursor < text.size() ? static_cast<std::size_t>(g_utf8_next_char(text.data() + cursor) - text.data()) : text.size();
    }
};


}  // namespace spinel::ime
