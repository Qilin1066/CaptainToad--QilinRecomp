#include "qilin/host/cache_file.hpp"
#include "qilin/rt/file.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

namespace qilin::host::cache_file {

namespace {
std::atomic<unsigned> serial{0};
std::filesystem::path cache_target(const std::filesystem::path& path) {
    if (!rt::valid_file_path(path)) return {};
    std::error_code ec;
    auto target = std::filesystem::absolute(path, ec);
    if (ec) return {};
    const auto status = std::filesystem::symlink_status(target, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return {};
    if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status) &&
        !std::filesystem::is_symlink(status)) return {};
    return target;
}

using NativeName = std::basic_string_view<std::filesystem::path::value_type>;

// Both generations of temporary filenames end in "<process>.<number>".
unsigned long temporary_process(NativeName name, size_t max_digits) {
#ifdef _WIN32
    constexpr auto max_pid = std::numeric_limits<DWORD>::max();
#else
    constexpr auto max_pid = static_cast<unsigned long>(std::numeric_limits<pid_t>::max());
#endif
    const size_t dot = name.find('.');
    if (dot == 0 || dot > max_digits || dot + 1 == name.size()) return 0;
    unsigned long process = 0;
    for (const auto digit : name.substr(0, dot)) {
        if (digit < '0' || digit > '9') return 0;
        const auto next = static_cast<unsigned long>(digit - '0');
        if (process > (max_pid - next) / 10) return 0;
        process = process * 10 + next;
    }
    for (const auto digit : name.substr(dot + 1))
        if (digit < '0' || digit > '9') return 0;
    return process;
}

// Whether the process of that number runs still (or another has its number now).
bool process_running(unsigned long id) {
#ifdef _WIN32
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    const bool runs = !GetExitCodeProcess(process, &code) || code == STILL_ACTIVE;
    CloseHandle(process);
    return runs;
#else
    return kill(static_cast<pid_t>(id), 0) == 0 || errno == EPERM;
#endif
}

// Purge abandoned current and legacy pipeline cache temporaries in a single scan. A live process may be stalled
// in a write for longer than the age threshold. Compare native filenames to avoid failing on unrelated entries.
void remove_stale_temporaries(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path folder = path.has_parent_path() ? path.parent_path() : fs::path(".");
    const fs::path prefix(".qilin.tmp.cache."), legacy("pipelines"), marker(".tmp.");
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path filename = it->path().filename();
        const NativeName name = filename.native();
        const bool modern = name.starts_with(prefix.native());
        const size_t legacy_marker = name.starts_with(legacy.native()) ? name.find(marker.native()) : name.npos;
        if (!modern && legacy_marker == name.npos) continue;
        const size_t suffix = modern ? prefix.native().size() : legacy_marker + marker.native().size();
        const unsigned long process = temporary_process(name.substr(suffix), modern ? 10 : 9);
        if (!process) continue;
        std::error_code status;
        const auto written = fs::last_write_time(it->path(), status);
        const auto age = modern ? std::chrono::minutes(10) : std::chrono::hours(24);
        if (!status && now - written > age && fs::is_regular_file(it->symlink_status(status)) && !process_running(process))
            stale.push_back(it->path());
    }
    for (const fs::path& file : stale) fs::remove(file, ec);
}

// Write a unique sibling temporary, synced (with `flush`) and
// closed before replacing the last complete cache. No game data belongs here.
template <typename Write>
bool replace(const std::filesystem::path& path, Write write_contents, bool flush = true) {
    remove_stale_temporaries(path);
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    std::filesystem::path temporary;
    std::FILE* file = nullptr;
    for (unsigned attempt = 0; attempt < 32 && !file; ++attempt) {
        temporary = path.parent_path() / (".qilin.tmp.cache." + std::to_string(pid) + "." +
                                          std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
        file = rt::open_file(temporary, "wbx");
        if (!file && errno != EEXIST) break;
    }
    if (!file) return false;
    bool ok = write_contents(file) && (!flush || rt::sync_file(file));
    if (std::fclose(file) != 0) ok = false;
    if (ok) {
        std::error_code ec;
        rt::rename_file(temporary, path, ec);
        ok = !ec;
    }
    if (!ok) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
    }
    return ok;
}

bool put(std::FILE* file, std::string_view bytes) {
    return bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
}
}  // namespace

bool write(const std::filesystem::path& path, std::string_view bytes) {
    return write_parts(path, std::span(&bytes, 1));
}

bool write_parts(const std::filesystem::path& path, std::span<const std::string_view> parts, bool flush) {
    const auto target = cache_target(path);
    return !target.empty() && replace(target, [&](std::FILE* file) {
        for (const auto part : parts)
            if (!put(file, part)) return false;
        return true;
    }, flush);
}

// Keep a key journal whole on failure, so the producer can retry every byte
// without appending a duplicate prefix or a second header after a short write.
// The renderer's saver serializes journal updates.
bool append(const std::filesystem::path& path, std::string_view bytes) {
    const auto target = cache_target(path);
    if (target.empty()) return false;
    if (bytes.empty()) return true;
    std::error_code ec;
    const bool exists = std::filesystem::exists(target, ec);
    if (ec) return false;
    if (!exists) return replace(target, [&](std::FILE* file) { return put(file, bytes); });
    if (!std::filesystem::is_regular_file(target, ec) || ec) return false;
    return replace(target, [&](std::FILE* file) {
        std::ifstream input(target, std::ios::binary);
        if (!input) return false;
        std::array<char, 65536> block;
        for (;;) {
            input.read(block.data(), static_cast<std::streamsize>(block.size()));
            if (input.bad() || (input.fail() && !input.eof()) ||
                !put(file, {block.data(), static_cast<size_t>(input.gcount())})) return false;
            if (input.eof()) break;
        }
        // Close the original before replacing it on Windows.
        input.clear();
        input.close();
        return !input.fail() && put(file, bytes);
    });
}

}  // namespace qilin::host::cache_file
