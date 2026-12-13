// Flush a complete write to the backing file before replacing the previous copy.
#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {
inline bool valid_file_path(const std::filesystem::path& path) {
    return !path.empty() &&
           path.native().find(std::filesystem::path::value_type{}) == std::filesystem::path::string_type::npos;
}

// std::fopen on a path: through its UTF-16 name on Windows, where a narrow
// name is read in the ANSI code page (a folder named in Japanese, say).
inline FILE* open_file(const std::filesystem::path& path, const char* mode) {
    if (!valid_file_path(path)) {
        errno = EINVAL;
        return nullptr;
    }
#if defined(_WIN32)
    const std::wstring wide_mode(mode, mode + std::char_traits<char>::length(mode));
    return _wfopen(path.c_str(), wide_mode.c_str());
#else
    // Not kept across an exec: the reset (restart.cpp) starts the game again in this process, and
    // each file open then (the log, a save) stayed open, unseen, in the new copy, one more a reset.
    std::FILE* file = std::fopen(path.c_str(), mode);
    if (file) (void)fcntl(fileno(file), F_SETFD, FD_CLOEXEC);
    return file;
#endif
}
inline bool seek_file(FILE* file, int64_t offset, int whence) {
#if defined(_WIN32)
    return _fseeki64(file, offset, whence) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), whence) == 0;
#endif
}
inline int64_t tell_file(FILE* file) {
#if defined(_WIN32)
    return _ftelli64(file);
#else
    return static_cast<int64_t>(ftello(file));
#endif
}
// std::fread of `bytes` into guest memory at `out`, through a buffer of the host's a megabyte at a
// time: what fread returns (std::ferror tells an error from the end). Guest memory may be
// write-protected (the texture cache's page watch, texture.hpp), and a read straight into a
// protected page fails in the kernel (ReadFile's ERROR_NOACCESS, read's EFAULT) instead of
// faulting where the watch would see the write; a copy from the host's buffer faults as the
// guest's own stores do.
inline size_t read_file_to_guest(FILE* file, void* out, size_t bytes) {
    constexpr size_t kChunk = size_t(1) << 20;
    thread_local std::unique_ptr<unsigned char[]> buffer;
    if (!buffer) buffer = std::make_unique<unsigned char[]>(kChunk);
    size_t done = 0;
    while (done < bytes) {
        const size_t want = (std::min)(kChunk, bytes - done);  // (parenthesised: windows.h's min macro)
        const size_t got = std::fread(buffer.get(), 1, want, file);
        std::memcpy(static_cast<unsigned char*>(out) + done, buffer.get(), got);
        done += got;
        if (got < want) break;
    }
    return done;
}
// `from` renamed over `to`, the rename itself on the disk before it returns (MoveFileEx's write
// through on Windows, the folder synced elsewhere): a file synced and swapped in this way is the
// new one after a power cut that follows, not the one it replaced. ec as std::filesystem::rename's.
void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec);
// Read a complete file, changing bytes only on success.
bool read_file(const std::filesystem::path& path, std::string& bytes);
// Read an environment variable as a native filesystem path.
std::filesystem::path environment_path(const char* name);
// Store a complete file through an exclusive sibling temporary, preserving an old copy on failure.
bool write_file_atomically(const std::filesystem::path& path, std::string_view bytes, std::error_code* error = nullptr);
#if !defined(_WIN32)
// fsync, but on macOS and iOS F_FULLFSYNC first: their fsync only hands the data to the drive, whose
// own cache can still lose it at a power cut (Apple's fsync(2)); F_FULLFSYNC has the drive write it
// out. A file system that doesn't take it (some network or FAT ones) gets the fsync.
inline bool sync_descriptor(int fd) {
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    if (fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
    return fsync(fd) == 0;
}
#endif
inline bool sync_file(FILE* file) {
    if (std::fflush(file) != 0) return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    return sync_descriptor(fileno(file));
#endif
}
}  // namespace qilin::rt
