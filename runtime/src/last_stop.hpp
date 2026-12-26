// Why the game before this one ended, from the log it left: on Linux, a Mac or a phone a crash showed nothing (Windows has
// a box), and starting again moved the only word of it to captaintoad.log.prev.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace nx {

// The last line of `log` (its end is enough) that says a stop, without its FAULT: or FATAL:, or empty.
inline std::string stop_said_in(std::string_view log) {
    std::string_view found;
    for (size_t at = 0; at < log.size();) {
        const size_t end = std::min(log.find('\n', at), log.size());
        std::string_view line = log.substr(at, end - at);
        if (line.ends_with('\r')) line.remove_suffix(1);
        // (The end may begin inside a line; a stop's own line begins with its word.)
        if (line.starts_with("FAULT: ") || line.starts_with("FATAL: ")) found = line.substr(7);
        at = end + 1;
    }
    constexpr size_t kMost = 300;
    if (found.size() <= kMost) return std::string(found);
    size_t cut = kMost;
    while (cut && (static_cast<unsigned char>(found[cut]) & 0xC0) == 0x80) --cut;  // (not inside a letter)
    return std::string(found.substr(0, cut)) + "...";
}

// The same of the session before this one; empty if it ended well or left no log.
std::string last_stop();

}  // namespace nx
