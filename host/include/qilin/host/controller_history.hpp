#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "qilin/path.hpp"

namespace qilin::host {

using ControllerPaths = std::map<std::string, std::string>;

inline std::string controller_fingerprint(std::string_view text, bool fold_case = false) {
    uint64_t value = 14695981039346656037ull;
    for (unsigned char c : text) {
        if (fold_case && c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        value = (value ^ c) * 1099511628211ull;
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string result(16, '0');
    for (auto it = result.rbegin(); it != result.rend(); ++it, value >>= 4) *it = hex[value & 15];
    return result;
}

inline std::string controller_path_fingerprint(std::string_view path) {
#if defined(_WIN32)
    return controller_fingerprint(path, true);
#else
    return controller_fingerprint(path);
#endif
}

namespace controller_history_detail {
inline constexpr std::size_t max_key_size = 768;

inline bool valid_key(std::string_view key) {
    return !key.empty() && key.size() <= max_key_size &&
        key.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ:") == std::string_view::npos;
}

inline bool valid_fingerprint(std::string_view token) {
    return token.size() == 16 && token.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

inline std::optional<std::pair<std::string, std::string>> read_entry(const std::filesystem::path& file) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) return std::nullopt;
    std::ifstream input(file, std::ios::binary);
    char bytes[max_key_size + 19];
    input.read(bytes, sizeof bytes);
    if (input.bad() || !input.eof()) return std::nullopt;
    const std::string_view text(bytes, static_cast<std::size_t>(input.gcount()));
    const auto newline = text.find('\n');
    if (!text.ends_with('\n') || newline == text.size() - 1) return std::nullopt;
    const auto key = text.substr(0, newline);
    const auto token = text.substr(newline + 1, text.size() - newline - 2);
    if (!valid_key(key) || !valid_fingerprint(token) || file.stem() != controller_fingerprint(key)) return std::nullopt;
    return std::pair{std::string(key), std::string(token)};
}

inline bool write_entry(const std::filesystem::path& file, std::string_view text) {
    namespace fs = std::filesystem;
    static std::atomic<uint64_t> sequence{0};
    fs::path temporary;
    std::FILE* out = nullptr;
    for (unsigned attempt = 0; attempt < 16 && !out; ++attempt) {
        temporary = file.parent_path() / (".pending-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                    "-" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
#if defined(_WIN32)
        out = _wfopen(temporary.c_str(), L"wbx");
#else
        out = std::fopen(temporary.c_str(), "wbx");
#endif
        if (!out && errno != EEXIST) return false;
    }
    if (!out) return false;
    const bool written = std::fwrite(text.data(), 1, text.size(), out) == text.size();
    const bool closed = std::fclose(out) == 0;
    std::error_code ec;
    if (written && closed) {
        fs::rename(temporary, file, ec);
        if (!ec) return true;
    }
    fs::remove(temporary, ec);
    return false;
}
} // namespace controller_history_detail

// One record per explicitly assigned controller. Independent records let
// two windows remember different controllers without replacing each other's entries.
inline ControllerPaths load_controller_paths(const std::filesystem::path& directory) {
    ControllerPaths paths;
    if (directory.empty()) return paths;
    std::error_code ec;
    // Leftover staging files and invalid records do not occupy history slots. A staging file of days ago is one whose
    // program ended while writing it, and goes.
    for (std::filesystem::directory_iterator it(directory, ec), end;
         !ec && it != end && paths.size() < 1024; it.increment(ec)) {
        if (utf8_path(it->path().filename()).starts_with(".pending-")) {
            std::error_code gone;
            const auto written = it->last_write_time(gone);
            if (!gone && std::filesystem::file_time_type::clock::now() - written > std::chrono::hours(48))
                std::filesystem::remove(it->path(), gone);
            continue;
        }
        if (it->path().extension() != ".txt") continue;
        if (auto entry = controller_history_detail::read_entry(it->path()))
            paths.insert(std::move(*entry));
    }
    return paths;
}

inline bool remember_controller_path(const std::filesystem::path& directory, const std::string& key, const std::string& token) {
    using namespace controller_history_detail;
    if (directory.empty() || !valid_key(key) || !valid_fingerprint(token)) return false;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) return false;
    const auto file = directory / (controller_fingerprint(key) + ".txt");
    if (auto old = read_entry(file)) {
        if (old->first != key) return false;
        if (old->second == token) return true;
    }
    return write_entry(file, key + "\n" + token + "\n");
}

} // namespace qilin::host
