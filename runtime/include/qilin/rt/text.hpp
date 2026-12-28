#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace qilin::rt {

inline void append_utf8(std::string& text, char32_t c) {
    const auto put = [&](char32_t byte) { text += static_cast<char>(static_cast<unsigned char>(byte)); };
    if (c < 0x80) {
        put(c);
    } else if (c < 0x800) {
        put(0xC0 | (c >> 6)), put(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        put(0xE0 | (c >> 12)), put(0x80 | ((c >> 6) & 0x3F)), put(0x80 | (c & 0x3F));
    } else {
        put(0xF0 | (c >> 18)), put(0x80 | ((c >> 12) & 0x3F)), put(0x80 | ((c >> 6) & 0x3F)), put(0x80 | (c & 0x3F));
    }
}

// How many bytes of well-formed UTF-8 `text` begins with for one character; 0: none.
inline size_t utf8_character(std::string_view text) {
    const auto at = [&](size_t i) { return i < text.size() ? static_cast<unsigned char>(text[i]) : 0u; };
    const auto more = [&](size_t i) { return (at(i) & 0xC0) == 0x80; };
    const unsigned c = at(0);
    if (text.empty()) return 0;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c < 0xE0) return more(1) ? 2 : 0;
    if (c >= 0xE0 && c < 0xF0)
        return more(1) && more(2) && !(c == 0xE0 && at(1) < 0xA0) && !(c == 0xED && at(1) >= 0xA0) ? 3 : 0;
    if (c >= 0xF0 && c < 0xF5)
        return more(1) && more(2) && more(3) && !(c == 0xF0 && at(1) < 0x90) && !(c == 0xF4 && at(1) >= 0x90) ? 4 : 0;
    return 0;
}

// A small text a player may have written with any editor, as UTF-8 without a mark: Notepad's "Unicode" (UTF-16 with its
// mark), "UTF-8 with BOM", and single bytes that are no UTF-8 as the letters they are in Western Europe's old encoding.
inline std::string player_text(std::string_view raw) {
    std::string text;
    const bool le = raw.starts_with("\xFF\xFE"), be = raw.starts_with("\xFE\xFF");
    if (le || be) {
        const auto unit = [&](size_t i) -> char32_t {
            const auto a = static_cast<unsigned char>(raw[i]), b = static_cast<unsigned char>(raw[i + 1]);
            return le ? char32_t(a | (b << 8)) : char32_t((a << 8) | b);
        };
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            char32_t c = unit(i);
            if (c >= 0xD800 && c < 0xE000) {
                const char32_t low = c < 0xDC00 && i + 3 < raw.size() ? unit(i + 2) : 0;
                if (low >= 0xDC00 && low < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00), i += 2;
                else c = 0xFFFD;
            }
            append_utf8(text, c);
        }
        return text;
    }
    if (raw.starts_with("\xEF\xBB\xBF")) raw.remove_prefix(3);
    size_t start = 0;
    for (size_t at = 0; at < raw.size();) {
        if (const size_t n = utf8_character(raw.substr(at))) {
            at += n;
            continue;
        }
        text += raw.substr(start, at - start);
        append_utf8(text, static_cast<unsigned char>(raw[at]));
        start = ++at;
    }
    text += raw.substr(start);
    return text;
}

inline void skip_utf8_bom(std::string_view& text) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
}

// Consume one line, accepting Unix, Windows and classic Mac line endings.
inline std::string_view take_line(std::string_view& text) {
    const auto end = text.find_first_of("\r\n");
    const auto line = text.substr(0, end);
    if (end == text.npos) text = {};
    else text.remove_prefix(end + (text.substr(end, 2) == "\r\n" ? 2 : 1));
    return line;
}

}  // namespace qilin::rt
