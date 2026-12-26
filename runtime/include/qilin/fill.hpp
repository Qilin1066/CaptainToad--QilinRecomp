// A text with {0} and {1} in it, filled in: what is said to a player in several languages can't be put together from
// pieces (each has its own order).
#pragma once

#include <string>
#include <string_view>

namespace qilin {

inline std::string fill(std::string_view text, std::string_view first, std::string_view second = {}) {
    std::string out;
    out.reserve(text.size() + first.size() + second.size());
    while (!text.empty()) {
        if (text.starts_with("{0}") || text.starts_with("{1}")) {
            out += text[1] == '0' ? first : second;
            text.remove_prefix(3);
        } else {
            out += text.front();
            text.remove_prefix(1);
        }
    }
    return out;
}

}  // namespace qilin
