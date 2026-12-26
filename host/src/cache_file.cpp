#include "qilin/host/cache_file.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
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

// Whether a file's name is one replace() gives a temporary: ".qilin.tmp.cache.<process>.<number>".
bool is_temporary_name(std::string_view name) {
    constexpr std::string_view prefix = ".qilin.tmp.cache.";
    if (!name.starts_with(prefix)) return false;
    name.remove_prefix(prefix.size());
    const size_t dot = name.find('.');
    if (dot == 0 || dot == name.npos || dot + 1 == name.size()) return false;
    for (size_t k = 0; k < name.size(); ++k)
        if (k != dot && (name[k] < '0' || name[k] > '9')) return false;
    return true;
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

// The process that wrote a cache's temporary as the versions before 14 December 2026 named it,
// "pipelines<...>.tmp.<process>.<number>", or 0: another file. (Compared as the system has the name:
// u8string() throws at half a UTF-16 pair, which Windows allows in one.)
unsigned long old_temporary(const std::filesystem::path& path) {
    const std::filesystem::path file = path.filename(), begins("pipelines"), mark(".tmp.");
    const auto& name = file.native();
    const size_t at = name.find(mark.native());
    if (!name.starts_with(begins.native()) || at == name.npos) return 0;
    size_t k = at + mark.native().size();
    unsigned long process = 0;
    const size_t first = k;
    for (; k < name.size() && name[k] >= '0' && name[k] <= '9'; ++k) {
        if (k - first == 9) return 0;  // (no process's number)
        process = process * 10 + static_cast<unsigned long>(name[k] - '0');
    }
    if (k == name.size() || name[k] != '.' || ++k == name.size()) return 0;
    for (; k < name.size(); ++k)
        if (name[k] < '0' || name[k] > '9') return 0;
    return process;
}

// Those of programs that ended while they wrote one: nothing has taken them away since the name changed
// (249 MB of them were found in one data folder). Once a day old, and that program not running.
void remove_old_temporaries(const std::filesystem::path& folder) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(folder.empty() ? fs::path(".") : folder, ec), end; !ec && it != end; it.increment(ec)) {
        const unsigned long process = old_temporary(it->path());
        std::error_code each;
        if (!process || !fs::is_regular_file(it->symlink_status(each)) || each) continue;
        const auto written = fs::last_write_time(it->path(), each);
        if (!each && now - written > std::chrono::hours(24) && !process_running(process)) fs::remove(it->path(), each);
    }
}

// The temporaries a crash or a power cut left beside `path` (a pipeline cache's can be tens of
// megabytes, and nothing else ever took them away): removed once they are ten minutes old, so a
// second copy of the game writing one now keeps its own.
void remove_stale_temporaries(const std::filesystem::path& path) {
    remove_old_temporaries(path.parent_path());
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path folder = path.has_parent_path() ? path.parent_path() : fs::path(".");
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (!is_temporary_name(utf8_path(it->path().filename()))) continue;
        std::error_code status;
        const auto written = fs::last_write_time(it->path(), status);
        if (!status && fs::is_regular_file(it->symlink_status(status)) && now - written > std::chrono::minutes(10))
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
