#include "qilin/rt/file.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace qilin::rt {

#if !defined(_WIN32)
static void sync_parent(const std::filesystem::path& path) {
    const std::filesystem::path folder = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    const int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)sync_descriptor(fd);
        close(fd);
    }
}
#endif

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
    // cache_file's, not for a folder in its place, which no wait undoes. (One such moment failed the save.)
    // A read-only file in the way (settings copied from a disc, an archive or another PC keep the
    // attribute) is replaced as elsewhere, where a rename doesn't ask the file it replaces: here it was
    // refused for good, and every later write of that file failed. Its attribute is put back if the
    // replacement still fails.
    DWORD cleared = 0;
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
        const DWORD error = GetLastError();
        const DWORD attributes = GetFileAttributesW(to.c_str());
        if (!cleared && error == ERROR_ACCESS_DENIED && attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_READONLY) && !(attributes & FILE_ATTRIBUTE_DIRECTORY) &&
            SetFileAttributesW(to.c_str(), attributes & ~DWORD{FILE_ATTRIBUTE_READONLY})) {
            cleared = attributes;
            continue;
        }
        if (tries == 100 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) ||
            (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)))) {
            if (cleared) (void)SetFileAttributesW(to.c_str(), cleared);
            ec.assign(static_cast<int>(error), std::system_category());
            return;
        }
        Sleep(10);
    }
#else
    std::filesystem::rename(from, to, ec);
    if (!ec) sync_parent(to);
#endif
}

static void rename_exclusive_impl(const std::filesystem::path& from, const std::filesystem::path& to,
                                  std::error_code& ec, [[maybe_unused]] bool allow_fallback) {
    ec.clear();
    if (!valid_file_path(from) || !valid_file_path(to)) {
        ec = std::make_error_code(std::errc::invalid_argument);
        return;
    }
#if defined(_WIN32)
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) return;
    const DWORD error = GetLastError();
    ec = error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
             ? std::make_error_code(std::errc::file_exists)
             : std::error_code(static_cast<int>(error), std::system_category());
#else
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned dont_replace = 1;
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), dont_replace) == 0) return;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
        ec.assign(errno, std::generic_category());
        return;
    }
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) return;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) {
        ec.assign(errno, std::generic_category());
        return;
    }
#endif
    if (!allow_fallback) {
        ec = std::make_error_code(std::errc::operation_not_supported);
        return;
    }
    if (std::filesystem::exists(std::filesystem::symlink_status(to, ec))) {
        ec = std::make_error_code(std::errc::file_exists);
        return;
    }
    if (ec && ec != std::errc::no_such_file_or_directory) return;
    std::filesystem::rename(from, to, ec);
#endif
}

void rename_exclusive(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
    rename_exclusive_impl(from, to, ec, true);
}

FileLock::~FileLock() { release(); }

FileLockResult FileLock::acquire(const std::filesystem::path& path, unsigned wait_ms, std::error_code& error) {
    error.clear();
    if (!valid_file_path(path)) return FileLockResult::invalid;
    using Clock = std::chrono::steady_clock;
    const auto until = Clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
        {
            std::lock_guard lock(mutex_);
            if (handle_ == -1) {
                std::error_code ignored;
                const auto status = std::filesystem::symlink_status(path, ignored);
                if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status))
                    return FileLockResult::invalid;
#if defined(_WIN32)
                // An unshared handle holds the lock and removes the file when the process ends.
                const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    handle_ = reinterpret_cast<intptr_t>(file);
                    return FileLockResult::acquired;
                }
                const DWORD code = GetLastError();
                if (code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION && code != ERROR_DELETE_PENDING) {
                    error.assign(static_cast<int>(code), std::system_category());
                    return FileLockResult::unavailable;
                }
#else
                int fd;
                do { fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0644); }
                while (fd < 0 && errno == EINTR);
                if (fd < 0) {
                    if (errno == ELOOP || errno == EISDIR) return FileLockResult::invalid;
                    error.assign(errno, std::generic_category());
                    return FileLockResult::unavailable;
                }
                struct stat opened{};
                if (fstat(fd, &opened) != 0) {
                    error.assign(errno, std::generic_category());
                    close(fd);
                    return FileLockResult::unavailable;
                }
                if (!S_ISREG(opened.st_mode)) {
                    close(fd);
                    return FileLockResult::invalid;
                }
                int result;
                do { result = flock(fd, LOCK_EX | LOCK_NB); } while (result != 0 && errno == EINTR);
                if (result == 0) {
                    handle_ = fd;
                    return FileLockResult::acquired;
                }
                const int code = errno;
                close(fd);
                if (code != EWOULDBLOCK && code != EAGAIN) {
                    error.assign(code, std::generic_category());
                    return FileLockResult::unavailable;
                }
#endif
            }
        }
        const auto now = Clock::now();
        if (now >= until) return FileLockResult::busy;
        std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(50)));
    }
}

void FileLock::release() {
    std::lock_guard lock(mutex_);
    if (handle_ == -1) return;
#if defined(_WIN32)
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    close(static_cast<int>(handle_));
#endif
    handle_ = -1;
}

std::filesystem::path environment_path(const char* name) {
    if (!name || !*name) return {};
#if defined(_WIN32)
    const std::wstring wide_name(name, name + std::char_traits<char>::length(name));
    if (const wchar_t* value = _wgetenv(wide_name.c_str())) return std::filesystem::path(value);
#else
    if (const char* value = std::getenv(name)) return std::filesystem::path(value);
#endif
    return {};
}

DataFolderChoice resolve_data_folder(std::filesystem::path argument, std::filesystem::path (*fallback)(),
                                     std::error_code& error) {
    DataFolderChoice result{std::move(argument)};
    for (const auto& [variable, source] : {
        std::pair{"TOAD_SAVE_DIR", DataFolderSource::toad_environment},
        std::pair{"QILIN_SAVE_DIR", DataFolderSource::launcher_environment},
    }) {
        if (!result.path.empty()) break;
        result.path = environment_path(variable);
        result.source = source;
    }
    if (result.path.empty()) {
        result.path = fallback();
        result.source = DataFolderSource::fallback;
    }
    if (!valid_file_path(result.path)) {
        error = result.path.empty() ? std::make_error_code(std::errc::no_such_file_or_directory)
                                    : std::make_error_code(std::errc::invalid_argument);
        return result;
    }
    auto absolute = std::filesystem::absolute(result.path, error);
    if (!error) result.path = std::move(absolute);
    return result;
}

FILE* open_held_file(const std::filesystem::path& path, const char* mode, unsigned wait_ms) {
    FILE* file = open_file(path, mode);
#if defined(_WIN32)
    for (unsigned waited = 0; !file && errno != EINVAL; waited += 10) {
        const unsigned long why = _doserrno;
        if (why != ERROR_SHARING_VIOLATION && why != ERROR_LOCK_VIOLATION) break;
        if (waited >= wait_ms) {
            errno = EBUSY;
            break;
        }
        Sleep(10);
        file = open_file(path, mode);
    }
#else
    static_cast<void>(wait_ms);
#endif
    return file;
}

bool read_file(const std::filesystem::path& path, std::string& bytes) {
    return read_file(path, bytes, SIZE_MAX);
}

bool read_file(const std::filesystem::path& path, std::string& bytes, size_t max_bytes) {
    std::error_code ec;
    if (!valid_file_path(path) || !std::filesystem::is_regular_file(path, ec)) return false;
    const auto close_file = [](std::FILE* file) { std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(close_file)> in(nullptr, close_file);
    uint64_t size = 0;
#if defined(_WIN32)
    // (Waited for: the settings, or who plays, came back as though they weren't there, for a whole run.)
    in.reset(open_held_file(path, "rb", 1000));
    if (!in) return false;
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(in.get())));
    LARGE_INTEGER length{};
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileSizeEx(handle, &length) || length.QuadPart < 0) return false;
    size = uint64_t(length.QuadPart);
#else
    const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat status{};
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
        close(fd);
        return false;
    }
    in.reset(fdopen(fd, "rb"));
    if (!in) {
        close(fd);
        return false;
    }
    size = uint64_t(status.st_size);
#endif
    std::string text;
    max_bytes = std::min(max_bytes, text.max_size());
    if (size > max_bytes) return false;
    try {
        if (size) {
            text.resize_and_overwrite(size_t(size), [&](char* data, size_t length) noexcept {
                return std::fread(data, 1, length, in.get());
            });
        }
        // The file may have grown since its length was measured, or may report zero length despite having data.
        char buffer[16 * 1024];
        while (!std::feof(in.get()) && !std::ferror(in.get())) {
            const size_t remaining = max_bytes - text.size();
            const size_t requested = remaining < sizeof buffer ? remaining + 1 : sizeof buffer;
            const size_t count = std::fread(buffer, 1, requested, in.get());
            if (count > remaining) return false;
            text.append(buffer, count);
            if (count < requested) break;
        }
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
    if (std::ferror(in.get()) || !std::feof(in.get())) return false;
    if (std::fclose(in.release()) != 0) return false;
    bytes.swap(text);
    return true;
}

static bool write_file_impl(const std::filesystem::path& path, std::string_view bytes,
                            std::error_code* error, bool create_new) {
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
    for (int hop = 0;; ++hop) {
        const auto status = std::filesystem::symlink_status(destination, ec);
        if (ec == std::errc::no_such_file_or_directory) {
            ec.clear();
            break;
        }
        if (ec) return finish(ec);
        if (create_new && std::filesystem::exists(status))
            return finish(std::make_error_code(std::errc::file_exists));
        if (!std::filesystem::is_symlink(status)) {
            if (std::filesystem::is_directory(status))
                return finish(std::make_error_code(std::errc::is_a_directory));
            if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status))
                return finish(std::make_error_code(std::errc::invalid_argument));
            break;
        }
        if (hop == 16) return finish(std::make_error_code(std::errc::too_many_symbolic_link_levels));
        const auto target = std::filesystem::read_symlink(destination, ec);
        if (ec) return finish(ec);
        if (!valid_file_path(target)) return finish(std::make_error_code(std::errc::invalid_argument));
        // The filesystem must resolve ".." after following any directory symlink before it.
        destination = target.is_absolute() ? target : destination.parent_path() / target;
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
    if (!ec) {
        if (create_new) {
            rename_exclusive_impl(tmp, destination, ec, false);
#if !defined(_WIN32)
            if (ec == std::errc::operation_not_supported) {
                // Linking the staged file also publishes bytes without replacing a concurrently created target.
                std::filesystem::create_hard_link(tmp, destination, ec);
                if (!ec) {
                    std::error_code ignored;
                    std::filesystem::remove(tmp, ignored);
                }
            }
            if (!ec) sync_parent(destination);
#endif
        } else {
            rename_file(tmp, destination, ec);
        }
    }
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
    }
    return finish(ec);
}

bool write_file_atomically(const std::filesystem::path& path, std::string_view bytes, std::error_code* error) {
    return write_file_impl(path, bytes, error, false);
}

bool write_new_file_atomically(const std::filesystem::path& path, std::string_view bytes, std::error_code* error) {
    return write_file_impl(path, bytes, error, true);
}

}  // namespace qilin::rt
