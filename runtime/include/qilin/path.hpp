#pragma once
// UTF-8/native filesystem conversion, with no platform API headers.
#include <filesystem>
#include <string>
#include <string_view>

namespace qilin {
inline std::filesystem::path native_path(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
inline std::string utf8_path(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

// Paths should be absolute and normalized. Filesystem identity accounts for native aliases when they exist.
inline bool path_within(const std::filesystem::path& parent, std::filesystem::path child) {
    for (;;) {
        std::error_code ec;
        if (child == parent || std::filesystem::equivalent(parent, child, ec)) return true;
        const auto up = child.parent_path();
        if (up.empty() || up == child) return false;
        child = up;
    }
}

} // namespace qilin
