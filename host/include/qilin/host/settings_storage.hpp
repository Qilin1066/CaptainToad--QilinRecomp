#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "qilin/rt/file.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace qilin::settings_io {

// Settings are small text files. Refuse oversized files before parsing, and
// enforce the same limit while reading in case the file is still growing.
inline constexpr size_t max_settings_bytes = 1024 * 1024;

inline bool read_text(const std::filesystem::path& file, std::string& bytes, bool& missing) {
    namespace fs = std::filesystem;
    missing = false;
    if (!rt::valid_file_path(file)) return false;
    std::error_code ec;
    const auto entry = fs::symlink_status(file, ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory ||
        (!ec && entry.type() == fs::file_type::not_found)) {
        missing = true;
        return false;
    }
    return !ec && rt::read_file(file, bytes, max_settings_bytes);
}

namespace detail {

inline bool publish_backup(const std::filesystem::path& stage, const std::filesystem::path& backup) {
#if defined(_WIN32)
    // A file just written and closed is often opened for a moment by an antivirus or the
    // search indexer: retried for up to half a second, as the file store's publication is
    // (a failure here turned saving the settings off for the whole run).
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(stage.c_str(), backup.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD error = GetLastError();
        if (attempt == 50 || (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_ACCESS_DENIED))
            return false;
        Sleep(10);
    }
#else
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned no_replace = 1;
    if (syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD, backup.c_str(), no_replace) == 0)
        return true;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return false;
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(stage.c_str(), backup.c_str(), RENAME_EXCL) == 0) return true;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) return false;
#endif
    return link(stage.c_str(), backup.c_str()) == 0;
#endif
}

}  // namespace detail

// Stage the contents before exposing a backup. An existing backup always
// owns its name, even when it appears while another process is recovering.
inline std::filesystem::path keep_bad_copy(const std::filesystem::path& file, std::string_view bytes) {
    namespace fs = std::filesystem;
    if (!rt::valid_file_path(file)) return {};
    std::error_code ec;
    auto base = fs::absolute(file, ec);
    if (ec) return {};
    const fs::path parent = base.parent_path();
    base += ".bad";
    static std::atomic<unsigned> serial{0};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path stage;
    std::FILE* out = nullptr;
    for (unsigned attempt = 0; attempt < 32 && !out; ++attempt) {
        stage = parent / (".qilin-settings-backup-" + std::to_string(tick) + "-" +
                          std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
        out = rt::open_file(stage, "wbx");
        if (!out && errno != EEXIST) return {};
    }
    if (!out) return {};
    const bool written = (bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size()) &&
                         rt::sync_file(out);
    const bool closed = std::fclose(out) == 0;
    fs::path published;
    if (written && closed) {
        for (unsigned version = 0; version < 10000; ++version) {
            auto backup = base;
            if (version) backup += "." + std::to_string(version);
            if (fs::exists(fs::symlink_status(backup, ec))) continue;
            if (ec && ec != std::errc::no_such_file_or_directory) break;
            if (detail::publish_backup(stage, backup)) {
                published = std::move(backup);
                break;
            }
            if (!fs::exists(fs::symlink_status(backup, ec))) break;
        }
    }
    std::error_code ignored;
    fs::remove(stage, ignored);  // Also remove the staging name after a hard-link publication.
#if !defined(_WIN32)
    if (!published.empty()) {
        const int dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir >= 0) {
            (void)rt::sync_descriptor(dir);
            close(dir);
        }
    }
#endif
    return published;
}

}  // namespace qilin::settings_io
