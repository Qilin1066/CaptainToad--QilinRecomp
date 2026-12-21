#pragma once

#include <string_view>

namespace qilin::rt {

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
