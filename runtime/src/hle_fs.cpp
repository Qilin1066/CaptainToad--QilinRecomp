// nn::fs for the game: its RomFS, its save data and its add-on content as host folders (process.hpp). The game
// mounts each under a name of its choosing ("rom:/...", "save:/...") and every path it opens starts with one.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <nx/runtime.h>

#include <qilin/path.hpp>

#include "platform.hpp"
#include "process.hpp"

namespace nx {

namespace {

namespace stdfs = std::filesystem;

// nn::fs results (module 2).
constexpr uint32_t kPathNotFound = 2 | (1 << 9);
constexpr uint32_t kPathAlreadyExists = 2 | (2 << 9);
constexpr uint32_t kTargetLocked = 2 | (7 << 9);
constexpr uint32_t kMountNameAlreadyExists = 2 | (60 << 9);
constexpr uint32_t kTargetNotFound = 2 | (1002 << 9);
constexpr uint32_t kUnsupportedOperation = 2 | (6300 << 9);

constexpr uint64_t kAocBase = 0x01009BF0072D5000ull;  // add-on content title id = this + index

struct Mount {
    stdfs::path root;
    bool writable = false;
};

struct File {
    FILE* f = nullptr;
    int mode = 0;  // 1 read, 2 write, 4 append
    std::string guest;
};

struct Dir {
    struct Entry {
        std::string name;
        bool directory;
        int64_t size;
    };
    std::vector<Entry> entries;
    size_t next = 0;
};

std::mutex g_lock;
std::map<std::string, Mount> g_mounts;
std::unordered_map<uint64_t, File> g_files;
std::unordered_map<uint64_t, Dir> g_dirs;
uint64_t g_next_handle = 0x1000;

const char* str(uint64_t guest) { return reinterpret_cast<const char*>(guest); }

// "name:/a/b" -> the host path, and whether the mount may be written. Nothing outside the mount's folder.
std::optional<std::pair<stdfs::path, bool>> resolve(const char* guest) {
    const std::string_view p(guest);
    const size_t colon = p.find(':');
    if (colon == std::string_view::npos) return std::nullopt;
    auto it = g_mounts.find(std::string(p.substr(0, colon)));
    if (it == g_mounts.end()) return std::nullopt;
    stdfs::path out = it->second.root;
    std::string_view rest = p.substr(colon + 1);
    while (!rest.empty()) {
        const size_t slash = rest.find('/');
        const std::string_view part = rest.substr(0, slash);
        if (part == "..") return std::nullopt;
        if (!part.empty() && part != ".") out /= qilin::native_path(part);
        if (slash == std::string_view::npos) break;
        rest = rest.substr(slash + 1);
    }
    return std::pair{out, it->second.writable};
}

uint32_t mount(const char* name, stdfs::path root, bool writable) {
    std::lock_guard lk(g_lock);
    if (g_mounts.contains(name)) return kMountNameAlreadyExists;
    log("fs: mount %s: -> %s%s", name, qilin::utf8_path(root).c_str(), writable ? " (writable)" : "");
    g_mounts[name] = {std::move(root), writable};
    return 0;
}

stdfs::path save_root() { return qilin::native_path(process().data) / "save"; }

// ---- mounts ---------------------------------------------------------------------------------------------------

void query_mount_rom_cache_size(CPU& c) {
    st<uint64_t>(c.x[0], 0x1000);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs22QueryMountRomCacheSizeEPm", query_mount_rom_cache_size);

void mount_rom(CPU& c) { c.x[0] = mount(str(c.x[0]), qilin::native_path(process().romfs), false); }
NX_HLE("_ZN2nn2fs8MountRomEPKcPvm", mount_rom);

void ensure_save_data(CPU& c) {
    std::error_code ec;
    stdfs::create_directories(save_root(), ec);
    c.x[0] = ec ? kTargetLocked : 0;
}
NX_HLE("_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE", ensure_save_data);

void mount_save_data(CPU& c) {
    std::error_code ec;
    stdfs::create_directories(save_root(), ec);
    c.x[0] = mount(str(c.x[0]), save_root(), true);
}
NX_HLE("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", mount_save_data);

// Writes go straight to the files; committing only makes sure they reached the disk.
void commit_save_data(CPU& c) {
    std::lock_guard lk(g_lock);
    for (auto& [handle, file] : g_files) std::fflush(file.f);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs14CommitSaveDataEPKc", commit_save_data);

void query_mount_aoc_cache_size(CPU& c) {
    st<uint64_t>(c.x[0], 0x1000);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi", query_mount_aoc_cache_size);

void mount_aoc(CPU& c) {
    const uint64_t id = kAocBase + uint32_t(c.x[1]);
    auto it = process().aoc.find(id);
    if (it == process().aoc.end()) {
        log("fs: MountAddOnContent(%s, %u): not installed", str(c.x[0]), uint32_t(c.x[1]));
        c.x[0] = kTargetNotFound;
        return;
    }
    c.x[0] = mount(str(c.x[0]), qilin::native_path(it->second), false);
}
NX_HLE("_ZN2nn2fs17MountAddOnContentEPKciPvm", mount_aoc);

void unmount(CPU& c) {
    std::lock_guard lk(g_lock);
    g_mounts.erase(str(c.x[0]));
}
NX_HLE("_ZN2nn2fs7UnmountEPKc", unmount);

void set_priority(CPU&) {}
NX_HLE("_ZN2nn2fs26SetPriorityOnCurrentThreadENS0_8PriorityE", set_priority);

// ---- entries --------------------------------------------------------------------------------------------------

void get_entry_type(CPU& c) {
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[1]));
    std::error_code ec;
    const stdfs::file_status s = p ? stdfs::status(p->first, ec) : stdfs::file_status{};
    if (!p || !stdfs::exists(s)) {
        c.x[0] = kPathNotFound;
        return;
    }
    st<uint32_t>(c.x[0], stdfs::is_directory(s) ? 0 : 1);  // DirectoryEntryType: 0 directory, 1 file
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", get_entry_type);

void create_file(CPU& c) {
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    if (!p) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (!p->second) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    std::error_code ec;
    if (stdfs::exists(p->first, ec)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    if (!stdfs::is_directory(p->first.parent_path(), ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    FILE* f = plat::fopen_utf8(qilin::utf8_path(p->first), "wb");
    if (!f) {
        c.x[0] = kTargetLocked;
        return;
    }
    std::fclose(f);
    stdfs::resize_file(p->first, uintmax_t(c.x[1]), ec);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs10CreateFileEPKcl", create_file);

void delete_file(CPU& c) {
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    std::error_code ec;
    if (!p || !stdfs::is_regular_file(p->first, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    c.x[0] = !p->second ? kUnsupportedOperation : stdfs::remove(p->first, ec) ? 0 : kTargetLocked;
}
NX_HLE("_ZN2nn2fs10DeleteFileEPKc", delete_file);

void create_directory(CPU& c) {
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    std::error_code ec;
    if (!p || !stdfs::is_directory(p->first.parent_path(), ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (stdfs::exists(p->first, ec)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    c.x[0] = !p->second ? kUnsupportedOperation : stdfs::create_directory(p->first, ec) ? 0 : kTargetLocked;
}
NX_HLE("_ZN2nn2fs15CreateDirectoryEPKc", create_directory);

// ---- files ----------------------------------------------------------------------------------------------------

File* file(uint64_t handle) {
    auto it = g_files.find(handle);
    return it == g_files.end() ? nullptr : &it->second;
}

void open_file(CPU& c) {
    std::lock_guard lk(g_lock);
    const char* guest = str(c.x[1]);
    const int mode = int(c.x[2]);
    auto p = resolve(guest);
    std::error_code ec;
    if (!p || !stdfs::is_regular_file(p->first, ec)) {
        if (g_trace) log("fs: OpenFile(%s): not found", guest);
        c.x[0] = kPathNotFound;
        return;
    }
    if ((mode & 2) && !p->second) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    FILE* f = plat::fopen_utf8(qilin::utf8_path(p->first), (mode & 2) ? "r+b" : "rb");
    if (!f) {
        c.x[0] = kTargetLocked;
        return;
    }
    const uint64_t h = g_next_handle++;
    g_files[h] = {f, mode, guest};
    if (g_trace) log("fs: OpenFile(%s, %d) -> %llx", guest, mode, (unsigned long long)h);
    st<uint64_t>(c.x[0], h);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", open_file);

void close_file(CPU& c) {
    std::lock_guard lk(g_lock);
    if (File* f = file(c.x[0])) {
        std::fclose(f->f);
        g_files.erase(c.x[0]);
    }
}
NX_HLE("_ZN2nn2fs9CloseFileENS0_10FileHandleE", close_file);

// ReadFile(size_t* read, FileHandle, int64 offset, void* buffer, size_t size[, const ReadOption&])
void read_file(CPU& c) {
    FILE* f = nullptr;
    {
        std::lock_guard lk(g_lock);
        File* file_ = file(c.x[1]);
        if (!file_) {
            c.x[0] = kTargetNotFound;
            return;
        }
        f = file_->f;
        if (file_->mode & 2) std::fflush(f);
    }
    const uint64_t got = plat::read_at(f, int64_t(c.x[2]), reinterpret_cast<void*>(c.x[3]), c.x[4]);
    if (c.x[0]) st<uint64_t>(c.x[0], got);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", read_file);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", read_file);

// WriteFile(FileHandle, int64 offset, const void* buffer, size_t size, const WriteOption&): bit 0 of the option
// flushes.
void write_file(CPU& c) {
    std::lock_guard lk(g_lock);
    File* f = file(c.x[0]);
    if (!f || !(f->mode & 2)) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    const int64_t size = plat::file_size(f->f), end = int64_t(c.x[1] + c.x[3]);
    if (end > size && !(f->mode & 4)) {
        c.x[0] = 2 | (3005 << 9);  // OutOfRange: writing past the end needs AllowAppend
        return;
    }
    std::fflush(f->f);
    if (std::fseek(f->f, long(c.x[1]), SEEK_SET) != 0 ||
        std::fwrite(reinterpret_cast<const void*>(c.x[2]), 1, c.x[3], f->f) != c.x[3]) {
        c.x[0] = kTargetLocked;
        return;
    }
    if (c.x[4] && (ld<uint32_t>(c.x[4]) & 1)) std::fflush(f->f);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", write_file);

void flush_file(CPU& c) {
    std::lock_guard lk(g_lock);
    if (File* f = file(c.x[0])) std::fflush(f->f);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs9FlushFileENS0_10FileHandleE", flush_file);

void get_file_size(CPU& c) {
    std::lock_guard lk(g_lock);
    File* f = file(c.x[1]);
    if (!f) {
        c.x[0] = kTargetNotFound;
        return;
    }
    std::fflush(f->f);
    st<int64_t>(c.x[0], plat::file_size(f->f));
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE", get_file_size);

void set_file_size(CPU& c) {
    std::lock_guard lk(g_lock);
    File* f = file(c.x[0]);
    if (!f || !(f->mode & 2)) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    std::fflush(f->f);
    auto p = resolve(f->guest.c_str());
    std::error_code ec;
    if (p) stdfs::resize_file(p->first, uintmax_t(c.x[1]), ec);
    c.x[0] = p && !ec ? 0 : kTargetLocked;
}
NX_HLE("_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl", set_file_size);

// ---- directories ----------------------------------------------------------------------------------------------

// OpenDirectory(DirectoryHandle*, const char* path, int mode): mode bit 0 lists directories, bit 1 files.
void open_directory(CPU& c) {
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[1]));
    std::error_code ec;
    if (!p || !stdfs::is_directory(p->first, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    const int mode = int(c.x[2]);
    Dir d;
    for (const auto& e : stdfs::directory_iterator(p->first, ec)) {
        const bool directory = e.is_directory(ec);
        if (directory ? !(mode & 1) : !(mode & 2)) continue;
        d.entries.push_back({qilin::utf8_path(e.path().filename()), directory,
                             directory ? 0 : int64_t(e.file_size(ec))});
    }
    const uint64_t h = g_next_handle++;
    g_dirs[h] = std::move(d);
    st<uint64_t>(c.x[0], h);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", open_directory);

// ReadDirectory(int64* count, DirectoryEntry* entries, DirectoryHandle, int64 max). An entry is 0x310 bytes: the
// name (0x301), the type at 0x304, the size at 0x308.
void read_directory(CPU& c) {
    std::lock_guard lk(g_lock);
    auto it = g_dirs.find(c.x[2]);
    if (it == g_dirs.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    Dir& d = it->second;
    int64_t n = 0;
    for (; n < int64_t(c.x[3]) && d.next < d.entries.size(); n++, d.next++) {
        const Dir::Entry& e = d.entries[d.next];
        const uint64_t out = c.x[1] + uint64_t(n) * 0x310;
        std::memset(reinterpret_cast<void*>(out), 0, 0x310);
        std::memcpy(reinterpret_cast<void*>(out), e.name.data(), std::min<size_t>(e.name.size(), 0x300));
        st<uint8_t>(out + 0x304, e.directory ? 0 : 1);
        st<int64_t>(out + 0x308, e.size);
    }
    st<int64_t>(c.x[0], n);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", read_directory);

void close_directory(CPU& c) {
    std::lock_guard lk(g_lock);
    g_dirs.erase(c.x[0]);
}
NX_HLE("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", close_directory);

}  // namespace

// Add-on content installed, as nn::aoc indexes it (title id - kAocBase), for hle_system.cpp.
std::vector<int32_t> installed_aoc() {
    std::vector<int32_t> out;
    for (const auto& [id, dir] : process().aoc)
        if (id > kAocBase && id - kAocBase < 0x1000) out.push_back(int32_t(id - kAocBase));
    return out;
}

}  // namespace nx
