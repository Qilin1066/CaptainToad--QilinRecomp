#pragma once
// The pure parts of nn::fs on the host (hle_fs.cpp): what a guest path's component may name and what a write may
// cover. Apart from hle_fs.cpp so the tests reach them without the runtime.
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string_view>

#include "qilin/path.hpp"

namespace nx::fs_guest {

// One component of a guest path ("save:/a/b", split at its slashes): the host name it stands for, or nothing when
// it isn't one plain name inside the folder it's added to. Not "", "." or ".."; nothing with a backslash (a
// separator on Windows: "..\\..\\x" climbed out of the mount) or a colon (a drive, "C:x", or an NTFS stream on
// Windows; the console refuses both characters in a path too); nothing Windows can't convert from UTF-8 (the
// conversion throws, and an exception out of an HLE function ends the program).
inline std::optional<std::filesystem::path> component(std::string_view part) {
    if (part.empty() || part == "." || part == ".." || part.find('\0') != part.npos ||
        part.find_first_of("\\:") != part.npos)
        return std::nullopt;
    try {
        std::filesystem::path p = qilin::native_path(part);
        if (p.has_root_path() || p.has_parent_path() || p.filename() != p) return std::nullopt;
        return p;
    } catch (const std::runtime_error&) {  // (std::system_error with Microsoft's library, runtime_error with LLVM's)
        return std::nullopt;
    }
}

// nn::fs::WriteFile(offset, size) on a file `file_size` bytes long: whether it may be written, and where it ends.
// A negative offset, or one whose end doesn't fit in 64 signed bits, is out of range; past the end of the file
// needs the file opened with AllowAppend.
inline bool write_fits(int64_t offset, uint64_t size, int64_t file_size, bool append, int64_t& end) {
    if (offset < 0 || file_size < 0 || size > uint64_t(INT64_MAX - offset)) return false;
    end = offset + int64_t(size);
    return append || end <= file_size;
}

// nn::fs::ReadFile(offset) on a file `file_size` bytes long: as the console, a negative offset or one past the end
// is ResultOutOfRange (at the end itself, 0 bytes are read).
inline bool read_fits(int64_t offset, int64_t file_size) { return offset >= 0 && offset <= file_size; }

inline size_t utf8_prefix(std::string_view name, size_t max_bytes) {
    size_t size = std::min(name.size(), max_bytes);
    while (size > 0 && size < name.size() && (static_cast<uint8_t>(name[size]) & 0xC0) == 0x80)
        --size;
    return size;
}

}  // namespace nx::fs_guest
