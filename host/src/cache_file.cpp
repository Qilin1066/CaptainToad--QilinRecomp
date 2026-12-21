#include "qilin/host/cache_file.hpp"
#include "qilin/rt/file.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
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

// Write a unique sibling temporary, synced and
// closed before replacing the last complete cache. No game data belongs here.
template <typename Write>
bool replace(const std::filesystem::path& path, Write write_contents) {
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
