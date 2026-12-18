#include "qilin/rt/file.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <memory>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {

void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
    if (!valid_file_path(from) || !valid_file_path(to)) {
        ec = std::make_error_code(std::errc::invalid_argument);
        return;
    }
#if defined(_WIN32)
    ec.clear();
    // A replacement fails for a moment with ACCESS_DENIED or SHARING_VIOLATION while the file it
    // replaces is held: by a virus scanner or the search indexer reading the save just written, a
    // sync client, or another program's rename to the same name. Tried again for up to a second, as
    // cache_file's, not for a folder or a read-only file in its place, which no wait undoes. (One such
    // moment failed the save.)
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
        const DWORD error = GetLastError();
        const DWORD attributes = GetFileAttributesW(to.c_str());
        if (tries == 100 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) ||
            (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)))) {
            ec.assign(static_cast<int>(error), std::system_category());
            return;
        }
        Sleep(10);
    }
#else
    std::filesystem::rename(from, to, ec);
    if (ec) return;
    // The new name is an entry in the folder: on the disk once the folder is.
    const std::filesystem::path folder = to.has_parent_path() ? to.parent_path() : std::filesystem::path(".");
    const int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)sync_descriptor(fd);
        close(fd);
    }
#endif
}

std::filesystem::path environment_path(const char* name) {
#if defined(_WIN32)
    const std::wstring wide_name(name, name + std::char_traits<char>::length(name));
    if (const wchar_t* value = _wgetenv(wide_name.c_str())) return std::filesystem::path(value);
#else
    if (const char* value = std::getenv(name)) return std::filesystem::path(value);
#endif
    return {};
}

bool read_file(const std::filesystem::path& path, std::string& bytes) {
    const auto close_file = [](std::FILE* file) { std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(close_file)> in(open_file(path, "rb"), close_file);
    if (!in) return false;
    std::string text;
    char buffer[4096];
    std::size_t count = 0;
    do {
        count = std::fread(buffer, 1, sizeof buffer, in.get());
        text.append(buffer, count);
    } while (count == sizeof buffer);
    if (std::ferror(in.get()) || !std::feof(in.get())) return false;
    if (std::fclose(in.release()) != 0) return false;
    bytes.swap(text);
    return true;
}

bool write_file_atomically(const std::filesystem::path& path, std::string_view bytes,
                           std::error_code* error) {
    const auto finish = [error](std::error_code ec) {
        if (error) *error = ec;
        return !ec;
    };
    if (!valid_file_path(path)) return finish(std::make_error_code(std::errc::invalid_argument));
    std::error_code ec;
    auto destination = std::filesystem::absolute(path, ec);
    if (ec) return finish(ec);
    // A file that is a symbolic link (a settings file kept with the player's other ones, linked here) is written
    // where it points: renaming over the link would replace it with a file of its own and cut off the original.
    for (int hop = 0; hop < 16; ++hop) {
        std::error_code link_ec;
        if (!std::filesystem::is_symlink(std::filesystem::symlink_status(destination, link_ec)) || link_ec) break;
        const auto target = std::filesystem::read_symlink(destination, link_ec);
        if (link_ec || target.empty()) break;
        destination = (target.is_absolute() ? target : destination.parent_path() / target).lexically_normal();
    }
    static std::atomic<unsigned> serial{0};
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    std::filesystem::path tmp;
    std::FILE* out = nullptr;
    for (int attempt = 0; attempt < 32 && !out; ++attempt) {
        tmp = destination.parent_path() /
              (".qilin.tmp.write." + std::to_string(pid) + "." +
               std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
        out = open_file(tmp, "wbx");
        if (!out && errno != EEXIST) break;
    }
    if (!out) return finish(std::error_code(errno ? errno : EIO, std::generic_category()));
    errno = 0;
    if ((!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), out) != bytes.size()) || !sync_file(out))
        ec = std::error_code(errno ? errno : EIO, std::generic_category());
    errno = 0;
    if (std::fclose(out) != 0 && !ec) ec = std::error_code(errno ? errno : EIO, std::generic_category());
    if (!ec) rename_file(tmp, destination, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
    }
    return finish(ec);
}

}  // namespace qilin::rt
