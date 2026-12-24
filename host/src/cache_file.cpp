#include "qilin/host/cache_file.hpp"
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
#include <process.h>
#else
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
bool is_temporary_name(std::u8string_view name) {
    constexpr std::u8string_view prefix = u8".qilin.tmp.cache.";
    if (!name.starts_with(prefix)) return false;
    name.remove_prefix(prefix.size());
    const size_t dot = name.find(u8'.');
    if (dot == 0 || dot == name.npos || dot + 1 == name.size()) return false;
    for (size_t k = 0; k < name.size(); ++k)
        if (k != dot && (name[k] < u8'0' || name[k] > u8'9')) return false;
    return true;
}

// The temporaries a crash or a power cut left beside `path` (a pipeline cache's can be tens of
// megabytes, and nothing else ever took them away): removed once they are ten minutes old, so a
// second copy of the game writing one now keeps its own.
void remove_stale_temporaries(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path folder = path.has_parent_path() ? path.parent_path() : fs::path(".");
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (!is_temporary_name(it->path().filename().u8string())) continue;
        std::error_code status;
        const auto written = fs::last_write_time(it->path(), status);
        if (!status && fs::is_regular_file(it->symlink_status(status)) && now - written > std::chrono::minutes(10))
            stale.push_back(it->path());
    }
    for (const fs::path& file : stale) fs::remove(file, ec);
}

// Write a unique sibling temporary, synced and
// closed before replacing the last complete cache. No game data belongs here.
template <typename Write>
bool replace(const std::filesystem::path& path, Write write_contents) {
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
    bool ok = write_contents(file) && rt::sync_file(file);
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

bool write_parts(const std::filesystem::path& path, std::span<const std::string_view> parts) {
    const auto target = cache_target(path);
    return !target.empty() && replace(target, [&](std::FILE* file) {
        for (const auto part : parts)
            if (!put(file, part)) return false;
        return true;
    });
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
