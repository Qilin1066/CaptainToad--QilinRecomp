#include "qilin/rt/file.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {

void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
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

}  // namespace qilin::rt
