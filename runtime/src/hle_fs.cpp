// nn::fs for the game: its RomFS, its save data and its add-on content as host folders (process.hpp). The game
// mounts each under a name of its choosing ("rom:/...", "save:/...") and every path it opens starts with one. The
// save data is committed as on the console (runtime/save, commit.hpp): the mount is a working copy, and
// CommitSaveData makes it the save in one step.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nx/guest_buffer.hpp>
#include <nx/runtime.h>
#include <nx/save/commit.hpp>
#include <nx/save/import.hpp>

#include <qilin/path.hpp>
#include <qilin/rt/file.hpp>

#include "fs_guest.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace nx {

namespace {

namespace stdfs = std::filesystem;

// nn::fs results (module 2).
constexpr uint32_t kPathNotFound = 2 | (1 << 9);
constexpr uint32_t kPathAlreadyExists = 2 | (2 << 9);
constexpr uint32_t kTargetLocked = 2 | (7 << 9);
constexpr uint32_t kDirectoryNotEmpty = 2 | (8 << 9);
constexpr uint32_t kMountNameAlreadyExists = 2 | (60 << 9);
constexpr uint32_t kTargetNotFound = 2 | (1002 << 9);
constexpr uint32_t kUsableSpaceNotEnough = 2 | (30 << 9);
constexpr uint32_t kOutOfRange = 2 | (3005 << 9);
constexpr uint32_t kUnsupportedOperation = 2 | (6300 << 9);


struct Mount {
    stdfs::path root;
    bool writable = false;
    bool save = false;  // the save data's working copy (CommitSaveData)
    mutable std::shared_mutex readers;
    // Its own number: the same name mounted again later is another mount (a read-only open that let go of g_lock
    // while it looked for its file checks it is still there).
    uint64_t id;

    Mount(stdfs::path folder, bool write, bool working_save, uint64_t number)
        : root(std::move(folder)), writable(write), save(working_save), id(number) {}
};

struct ResolvedPath {
    stdfs::path path;
    const Mount* mount;
    std::string mount_name;
    bool is_root() const { return path == mount->root; }
    bool has_parent_in_mount() const {
        std::error_code ec;
        const auto root = stdfs::canonical(mount->root, ec);
        if (ec) return false;
        const auto parent = stdfs::canonical(path.parent_path(), ec);
        return !ec && qilin::path_within(root, parent);
    }
};

struct File {
    // Shared with a ReadFile in progress (it reads outside the lock): a CloseFile from another thread meanwhile lets
    // go of it, and the last one closes it, instead of closing it under the read.
    std::shared_ptr<FILE> f;
    int mode = 0;  // 1 read, 2 write, 4 append
    std::string guest;
    const Mount* mount = nullptr;
};

struct Dir {
    struct Entry {
        std::string name;
        bool directory;
        int64_t size;
    };
    std::vector<Entry> entries;
    size_t next = 0;
    const Mount* mount = nullptr;
};

std::timed_mutex g_lock;
// The writers' turn, taken before g_lock by every call that changes a writable mount (create, delete, rename, write,
// flush, size, close, the save's mounts and its commit). A commit, a write and a flush hold this one alone through
// their disk work (a commit's copies and syncs, a file's sync: 8-145 ms each on a hard disk), so the game's reads,
// its streamed sound and its loads among them, aren't stopped behind a save; they need only g_lock.
std::timed_mutex g_write_lock;
std::map<std::string, Mount> g_mounts;
uint64_t g_next_mount_id = 1;
std::unordered_map<uint64_t, File> g_files;
std::unordered_map<uint64_t, Dir> g_dirs;
uint64_t g_next_handle = 0x1000;
// A failed write can leave a partial file in the working copy: the last committed save is kept (CommitSaveData
// refused) while any file's failure stands. Per file (its guest path): a failure ends when that file is written
// whole again (from offset 0 to its end), deleted or made anew, or at a fresh mount. One lost write used to refuse
// every later commit until the game was restarted.
std::map<std::string, int> g_lost_writes;

const char* str(uint64_t guest) { return guest ? reinterpret_cast<const char*>(guest) : ""; }

bool valid_mount_name(std::string_view name) {
    return !name.empty() && name.find_first_of("/\\:") == name.npos;
}

// "name:/a/b" -> the host path, and whether the mount may be written. Nothing outside the mount's folder: each
// component one plain name (fs_guest::component).
std::optional<ResolvedPath> resolve(const char* guest) {
    if (!guest) return std::nullopt;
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
        if (!part.empty() && part != ".") {
            const std::optional<stdfs::path> name = fs_guest::component(part);
            if (!name) return std::nullopt;
            out /= *name;
        }
        if (slash == std::string_view::npos) break;
        rest = rest.substr(slash + 1);
    }
    return ResolvedPath{std::move(out), &it->second, it->first};
}

// The mount named `name`, if it is still the one numbered `id` (g_lock held).
const Mount* same_mount(const std::string& name, uint64_t id) {
    const auto it = g_mounts.find(name);
    return it != g_mounts.end() && it->second.id == id ? &it->second : nullptr;
}

uint32_t mount_locked(const char* name, stdfs::path root, bool writable, bool save = false) {
    if (!valid_mount_name(name)) return kPathNotFound;
    if (g_mounts.contains(name)) return kMountNameAlreadyExists;
    log("fs: mount %s: -> %s%s", name, qilin::utf8_path(root).c_str(), writable ? " (writable)" : "");
    g_mounts.try_emplace(name, std::move(root), writable, save, g_next_mount_id++);
    return 0;
}

uint32_t mount(const char* name, stdfs::path root, bool writable) {
    std::lock_guard lk(g_lock);
    return mount_locked(name, std::move(root), writable);
}

stdfs::path data_root() { return qilin::native_path(process().data); }

// What a write that failed (errno) tells the game: a full disk as the console says it (the game then says the save
// couldn't be made, instead of believing it was), anything else as a locked target.
uint32_t write_error(int error) { return error == ENOSPC ? kUsableSpaceNotEnough : kTargetLocked; }

// Flush the working file's buffered bytes, optionally synchronizing them to storage.
int flush_error(FILE* f, bool durable = false) {
    errno = 0;
    if (durable ? qilin::rt::sync_file(f) : std::fflush(f) == 0) return 0;
    return errno ? errno : EIO;
}

void remember_failed_write(const std::string& guest, int error) { g_lost_writes.try_emplace(guest, error); }
void forget_failed_write(const std::string& guest) { g_lost_writes.erase(guest); }

bool save_mounted() {
    for (const auto& [name, m] : g_mounts)
        if (m.save) return true;
    return false;
}

// ---- mounts ---------------------------------------------------------------------------------------------------

void query_mount_cache_size(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(uint64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    st<uint64_t>(c.x[0], 0x1000);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs22QueryMountRomCacheSizeEPm", query_mount_cache_size);

void mount_rom(CPU& c) { c.x[0] = mount(str(c.x[0]), qilin::native_path(process().romfs), false); }
NX_HLE("_ZN2nn2fs8MountRomEPKcPvm", mount_rom);

// Makes the (empty) save data if there's none, after finishing or dropping a commit a crash cut short.
void ensure_save_data(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    std::error_code ec;
    stdfs::create_directories(data_root(), ec);
    if (ec) {
        c.x[0] = kTargetLocked;
        return;
    }
    std::string error;
    if (!save_mounted() && !save::recover(data_root(), error)) {
        log("fs: EnsureSaveData: %s", error.c_str());
        c.x[0] = kTargetLocked;
        return;
    }
    stdfs::create_directories(save::save_folder(data_root()), ec);
    c.x[0] = ec ? kTargetLocked : 0;
}
NX_HLE("_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE", ensure_save_data);

// The mount is a fresh working copy of the committed save: what was written and never committed, before this
// mount, is gone (as on the console, where it's dropped at unmount or a restart).
void mount_save_data(CPU& c) {
    const char* name = str(c.x[0]);
    if (!valid_mount_name(name)) {
        c.x[0] = kPathNotFound;
        return;
    }
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    if (g_mounts.contains(name)) {
        c.x[0] = kMountNameAlreadyExists;
        return;
    }
    if (!save_mounted()) {
        std::error_code ec;
        stdfs::create_directories(data_root(), ec);
        if (ec) {
            log("fs: MountSaveData(%s): %s", name, ec.message().c_str());
            c.x[0] = kTargetLocked;
            return;
        }
        std::string error;
        g_lost_writes.clear();  // (a fresh working copy: what was lost went with the old one)
        if (!save::open_working(data_root(), error)) {
            log("fs: MountSaveData(%s): %s", name, error.c_str());
            c.x[0] = kTargetLocked;
            return;
        }
    }
    c.x[0] = mount_locked(name, save::working_folder(data_root()), true, true);
}
NX_HLE("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", mount_save_data);

// The working copy becomes the committed save, in one step (commit.hpp). Files still open for writing are taken
// as they are now (the console refuses the commit; the game closes its file first).
void commit_save_data(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (held to the end: no write, delete or unmount meanwhile)
    std::unique_lock lk(g_lock);
    auto it = g_mounts.find(str(c.x[0]));
    if (it == g_mounts.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    if (!it->second.save) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    // A file whose last writes can't reach the disk (a full disk) isn't committed half written: the save as it was
    // is kept, and the game told.
    if (!g_lost_writes.empty()) {
        const auto first = g_lost_writes.begin();  // (named: a reference into *begin() would bind a temporary's)
        const auto& [lost, error] = *first;
        log("fs: CommitSaveData(%s): an earlier write or flush of %s failed (%s): the save is left as it was",
            str(c.x[0]), lost.c_str(), std::strerror(error));
        c.x[0] = write_error(error);
        return;
    }
    for (auto& [handle, file] : g_files)
        if (const int e = (file.mode & 2) ? flush_error(file.f.get()) : 0) {
            remember_failed_write(file.guest, e);
            log("fs: CommitSaveData(%s): %s can't be written (%s): the save is left as it was", str(c.x[0]),
                file.guest.c_str(), std::strerror(e));
            c.x[0] = write_error(e);
            return;
        }
    // The copy and its syncs without g_lock: other threads' reads go on (the writers wait for g_write_lock).
    lk.unlock();
    std::string error;
    const bool ok = save::commit(data_root(), error);
    if (!error.empty()) log("fs: CommitSaveData(%s): %s", str(c.x[0]), error.c_str());
    c.x[0] = ok ? 0 : kTargetLocked;
}
NX_HLE("_ZN2nn2fs14CommitSaveDataEPKc", commit_save_data);

NX_HLE("_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi", query_mount_cache_size);

void mount_aoc(CPU& c) {
    const uint64_t id = kAocTitleBase + uint32_t(c.x[1]);
    auto it = process().aoc.find(id);
    if (!valid_aoc_title(id) || it == process().aoc.end()) {
        log("fs: MountAddOnContent(%s, %u): not installed", str(c.x[0]), uint32_t(c.x[1]));
        c.x[0] = kTargetNotFound;
        return;
    }
    c.x[0] = mount(str(c.x[0]), qilin::native_path(it->second), false);
}
NX_HLE("_ZN2nn2fs17MountAddOnContentEPKciPvm", mount_aoc);

// The save's working copy goes with its last mount: what wasn't committed is dropped.
void unmount(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    auto it = g_mounts.find(str(c.x[0]));
    if (it == g_mounts.end()) return;
    const Mount* mount = &it->second;
    const bool was_save = mount->save;
    {
        // Finish reads that already own a file, then close handles before dropping the working copy.
        const std::unique_lock readers(mount->readers);
        std::erase_if(g_files, [&](const auto& pair) { return pair.second.mount == mount; });
        std::erase_if(g_dirs, [&](const auto& pair) { return pair.second.mount == mount; });
    }
    g_mounts.erase(it);
    if (was_save && !save_mounted()) {
        std::error_code ec;
        stdfs::remove_all(save::working_folder(data_root()), ec);
        if (ec) log("fs: Unmount(%s): could not remove the working copy: %s", str(c.x[0]), ec.message().c_str());
    }
}
NX_HLE("_ZN2nn2fs7UnmountEPKc", unmount);

void set_priority(CPU&) {}
NX_HLE("_ZN2nn2fs26SetPriorityOnCurrentThreadENS0_8PriorityE", set_priority);

// ---- entries --------------------------------------------------------------------------------------------------

void get_entry_type(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(uint32_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    std::optional<ResolvedPath> p;
    {
        std::lock_guard lk(g_lock);
        p = resolve(str(c.x[1]));
    }
    // The host's look at the entry without g_lock, which every read takes (only the host path is used from here).
    std::error_code ec;
    const stdfs::file_status s = p ? stdfs::status(p->path, ec) : stdfs::file_status{};
    if (!p || (!stdfs::is_regular_file(s) && !stdfs::is_directory(s))) {
        c.x[0] = kPathNotFound;
        return;
    }
    st<uint32_t>(c.x[0], stdfs::is_directory(s) ? 0 : 1);  // DirectoryEntryType: 0 directory, 1 file
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", get_entry_type);

void get_space_size(CPU& c, bool total) {
    if (!guest_buffer_fits(c.x[0], sizeof(int64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    const std::lock_guard lk(g_lock);
    const auto p = resolve(str(c.x[1]));
    if (!p) {
        c.x[0] = kPathNotFound;
        return;
    }
    uintmax_t bytes = 0;
    if (total || p->mount->writable) {
        std::error_code ec;
        const auto space = stdfs::space(p->mount->root, ec);
        bytes = total ? space.capacity : space.available;
        if (ec || bytes == UINTMAX_MAX) {
            c.x[0] = kTargetLocked;
            return;
        }
    }
    st<int64_t>(c.x[0], static_cast<int64_t>(std::min(bytes, uintmax_t(INT64_MAX))));
    c.x[0] = 0;
}

void get_free_space_size(CPU& c) { get_space_size(c, false); }
void get_total_space_size(CPU& c) { get_space_size(c, true); }
NX_HLE("_ZN2nn2fs16GetFreeSpaceSizeEPlPKc", get_free_space_size);
NX_HLE("_ZN2nn2fs17GetTotalSpaceSizeEPlPKc", get_total_space_size);

void create_file(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    if (!p) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (!p->mount->writable) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (int64_t(c.x[1]) < 0) {  // CreateFile(path, int64 size)
        c.x[0] = kOutOfRange;
        return;
    }
    std::error_code ec;
    if (stdfs::exists(p->path, ec)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    if (!stdfs::is_directory(p->path.parent_path(), ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    errno = 0;
    FILE* f = qilin::rt::open_file(p->path, "wbx");
    if (!f) {
        const int error = errno;
        c.x[0] = error == EEXIST ? kPathAlreadyExists : write_error(error);
        return;
    }
    // A file that couldn't be given its size (a full disk) isn't made: the game is told, as the console tells it,
    // instead of writing into a shorter file than it asked for (each write past its end refused).
    ec = qilin::rt::truncate_file(f, int64_t(c.x[1]));
    errno = 0;
    if (std::fclose(f) != 0 && !ec) ec = {errno ? errno : EIO, std::generic_category()};
    if (ec) {
        std::error_code cleanup;
        stdfs::remove(p->path, cleanup);
        if (cleanup) remember_failed_write(str(c.x[0]), EIO);
        log("fs: CreateFile(%s, %lld): %s", str(c.x[0]), static_cast<long long>(c.x[1]), ec.message().c_str());
        c.x[0] = ec == std::errc::no_space_on_device ? kUsableSpaceNotEnough : kTargetLocked;
        return;
    }
    forget_failed_write(str(c.x[0]));  // a new file: whatever an old one of the name lost is gone with it
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs10CreateFileEPKcl", create_file);

void delete_file(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    std::error_code ec;
    if (!p || !stdfs::is_regular_file(p->path, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    const std::string guest = str(c.x[0]);
    c.x[0] = !p->mount->writable ? kUnsupportedOperation : stdfs::remove(p->path, ec) ? 0 : kTargetLocked;
    if (c.x[0] == 0) forget_failed_write(guest);
}
NX_HLE("_ZN2nn2fs10DeleteFileEPKc", delete_file);

void create_directory(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    std::error_code ec;
    if (!p || !stdfs::is_directory(p->path.parent_path(), ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (stdfs::exists(p->path, ec)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    c.x[0] = !p->mount->writable ? kUnsupportedOperation : stdfs::create_directory(p->path, ec) ? 0 : kTargetLocked;
}
NX_HLE("_ZN2nn2fs15CreateDirectoryEPKc", create_directory);

void delete_directory(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    const std::lock_guard lk(g_lock);
    const auto p = resolve(str(c.x[0]));
    std::error_code ec;
    if (!p || !stdfs::is_directory(stdfs::symlink_status(p->path, ec))) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (!p->mount->writable || p->is_root() || !p->has_parent_in_mount()) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    // A folder with something in it: DirectoryNotEmpty, as the console says it (not "locked").
    // (POSIX lets rmdir say EEXIST for it too.)
    if (stdfs::remove(p->path, ec)) {
        c.x[0] = 0;
        return;
    }
    const bool not_empty = ec == std::errc::directory_not_empty || ec == std::errc::file_exists;
    c.x[0] = not_empty ? kDirectoryNotEmpty : kTargetLocked;
}
NX_HLE("_ZN2nn2fs15DeleteDirectoryEPKc", delete_directory);

void rename_entry(CPU& c, stdfs::file_type type) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    const std::lock_guard lk(g_lock);
    const auto source = resolve(str(c.x[0]));
    const auto target = resolve(str(c.x[1]));
    std::error_code ec;
    if (!source || !target || stdfs::symlink_status(source->path, ec).type() != type) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (!source->mount->writable || source->mount != target->mount || source->is_root() || target->is_root()) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (!stdfs::is_directory(target->path.parent_path(), ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (!source->has_parent_in_mount() || !target->has_parent_in_mount()) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (stdfs::exists(stdfs::symlink_status(target->path, ec))) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        c.x[0] = kTargetLocked;
        return;
    }
    qilin::rt::rename_exclusive(source->path, target->path, ec);
    c.x[0] = !ec ? 0 : ec == std::errc::file_exists ? kPathAlreadyExists : kTargetLocked;
}

void rename_file(CPU& c) { rename_entry(c, stdfs::file_type::regular); }
void rename_directory(CPU& c) { rename_entry(c, stdfs::file_type::directory); }
NX_HLE("_ZN2nn2fs10RenameFileEPKcS2_", rename_file);
NX_HLE("_ZN2nn2fs15RenameDirectoryEPKcS2_", rename_directory);

// ---- files ----------------------------------------------------------------------------------------------------

File* file(uint64_t handle) {
    auto it = g_files.find(handle);
    return it == g_files.end() ? nullptr : &it->second;
}

void open_file(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(uint64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    if (!c.x[1]) {
        c.x[0] = kPathNotFound;
        return;
    }
    std::unique_lock lk(g_lock);
    const char* guest = str(c.x[1]);
    const uint32_t mode = uint32_t(c.x[2]);
    if ((mode & ~7u) || !(mode & 3u) || ((mode & 4u) && !(mode & 2u))) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    auto p = resolve(guest);
    // A file opened to read is looked for and opened without g_lock: every thread's ReadFile takes it, and the
    // host's open of a game file (a cold disk, a virus scanner looking at it first: tens of ms) held the streamed
    // sound and the other loads up behind it. Its mount is checked again after.
    const bool unlocked = p && !(mode & 2);
    const uint64_t mount_id = p ? p->mount->id : 0;
    if (unlocked) lk.unlock();
    std::error_code ec;
    const bool found = p && stdfs::is_regular_file(p->path, ec);
    const bool allowed = found && (!(mode & 2) || p->mount->writable);  // (to write: g_lock is held)
    std::shared_ptr<FILE> f;
    if (allowed)
        if (FILE* opened = qilin::rt::open_file(p->path, (mode & 2) ? "r+b" : "rb"))
            f.reset(opened, [](FILE* x) { std::fclose(x); });
    if (unlocked) lk.lock();
    const Mount* where = !p ? nullptr : unlocked ? same_mount(p->mount_name, mount_id) : p->mount;
    if (!found || !where) {
        if (g_trace) log("fs: OpenFile(%s): not found", guest);
        c.x[0] = kPathNotFound;
        return;
    }
    if (!allowed) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (!f) {
        c.x[0] = kTargetLocked;
        return;
    }
    const uint64_t h = g_next_handle++;
    g_files[h] = {std::move(f), int(mode), guest, where};
    if (g_trace) log("fs: OpenFile(%s, %u) -> %llx", guest, unsigned(mode), (unsigned long long)h);
    st<uint64_t>(c.x[0], h);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", open_file);

void close_file(CPU& c) {
    // The host file is closed after the locks are let go (a scanner may look at it as it closes): kept here, and
    // a ReadFile still going holds its own reference.
    std::shared_ptr<FILE> closing;
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    if (File* f = file(c.x[0])) {
        // Its last writes, said now: a closed file isn't among those a commit checks.
        if (const int e = (f->mode & 2) ? flush_error(f->f.get()) : 0) {
            log("fs: CloseFile(%s): its last writes can't be written (%s)", f->guest.c_str(), std::strerror(e));
            remember_failed_write(f->guest, e);
        }
        closing = std::move(f->f);
        g_files.erase(c.x[0]);
    }
}
NX_HLE("_ZN2nn2fs9CloseFileENS0_10FileHandleE", close_file);

// ReadFile(size_t* read, FileHandle, int64 offset, void* buffer, size_t size[, const ReadOption&])
void read_file(CPU& c) {
    std::shared_lock<std::shared_mutex> reader;
    std::shared_ptr<FILE> f;
    uint64_t requested = c.x[4];
    if (c.x[0] && !guest_buffer_fits(c.x[0], sizeof(uint64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    const int64_t offset = int64_t(c.x[2]);
    {
        std::lock_guard lk(g_lock);
        File* file_ = file(c.x[1]);
        if (!file_) {
            c.x[0] = kTargetNotFound;
            return;
        }
        if (!(file_->mode & 1) || (requested && !c.x[3])) {
            if (c.x[0]) st<uint64_t>(c.x[0], 0);
            c.x[0] = kUnsupportedOperation;
            return;
        }
        reader = std::shared_lock(file_->mount->readers);
        f = file_->f;
        if (const int e = (file_->mode & 2) ? flush_error(f.get()) : 0) {
            remember_failed_write(file_->guest, e);
            if (c.x[0]) st<uint64_t>(c.x[0], 0);
            c.x[0] = write_error(e);
            return;
        }
        const int64_t size = plat::file_size(f.get());
        if (size < 0 || !fs_guest::read_fits(offset, size)) {
            if (c.x[0]) st<uint64_t>(c.x[0], 0);
            c.x[0] = size < 0 ? kTargetLocked : kOutOfRange;
            return;
        }
        requested = std::min(requested, uint64_t(size - offset));
    }
    if (!guest_buffer_fits(c.x[3], requested)) {
        if (c.x[0]) st<uint64_t>(c.x[0], 0);
        c.x[0] = kOutOfRange;
        return;
    }
    // Read to host storage first. Copying into watched guest memory then reaches the texture change tracker.
    constexpr size_t kReadChunk = 65536;
    uint64_t read = 0;
    std::error_code error;
    if (requested) {
        thread_local std::vector<uint8_t> scratch;
        scratch.resize(static_cast<size_t>(std::min<uint64_t>(requested, kReadChunk)));
        auto* target = reinterpret_cast<uint8_t*>(c.x[3]);
        while (read < requested) {
            const uint64_t count = std::min<uint64_t>(requested - read, scratch.size());
            const uint64_t got = plat::read_at(f.get(), offset + static_cast<int64_t>(read), scratch.data(), count, &error);
            std::memcpy(target + read, scratch.data(), static_cast<size_t>(got));
            read += got;
            if (got < count || error) break;
        }
    }
    if (c.x[0]) st<uint64_t>(c.x[0], read);
    c.x[0] = error ? kTargetLocked : 0;
}
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", read_file);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", read_file);

// WriteFile(FileHandle, int64 offset, const void* buffer, size_t size, const WriteOption&): bit 0 of the option
// flushes.
void write_file(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::unique_lock lk(g_lock);
    File* f = file(c.x[0]);
    if (!f || !(f->mode & 2)) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    const int64_t size = plat::file_size(f->f.get());
    if (size < 0) {
        c.x[0] = kTargetLocked;
        return;
    }
    int64_t end = 0;
    if (!guest_buffer_fits(c.x[2], c.x[3]) ||
        (c.x[4] && !guest_buffer_fits(c.x[4], sizeof(uint32_t))) ||
        !fs_guest::write_fits(int64_t(c.x[1]), c.x[3], size, (f->mode & 4) != 0, end)) {
        c.x[0] = kOutOfRange;  // a negative offset, or past the end without AllowAppend
        return;
    }
    // (64-bit: a long is 32 bits on Windows)
    int e = flush_error(f->f.get());
    if (!e && c.x[3]) {
        errno = 0;
        if (!qilin::rt::seek_file(f->f.get(), int64_t(c.x[1]), SEEK_SET) ||
            std::fwrite(reinterpret_cast<const void*>(c.x[2]), 1, c.x[3], f->f.get()) != c.x[3])
            e = errno ? errno : EIO;
    }
    // The file and its name kept: with the flush option the sync is made without g_lock (reads go on), and the
    // table may change meanwhile (another thread's open), so `f` isn't used after it.
    const std::shared_ptr<FILE> kept = f->f;
    const std::string guest = f->guest;
    if (!e) {
        if (c.x[4] && (ld<uint32_t>(c.x[4]) & 1)) {
            lk.unlock();
            e = flush_error(kept.get(), true);
            lk.lock();
        } else {
            e = flush_error(kept.get());
        }
    }
    if (e) {
        remember_failed_write(guest, e);
        log("fs: WriteFile(%s, %llu bytes at %lld): %s", guest.c_str(), static_cast<unsigned long long>(c.x[3]),
            static_cast<long long>(c.x[1]), std::strerror(e));
        c.x[0] = write_error(e);
        return;
    }
    // The whole file written again (from 0 to its end): what an earlier failed write left half done is replaced.
    if (c.x[1] == 0 && int64_t(c.x[3]) >= plat::file_size(kept.get())) forget_failed_write(guest);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", write_file);

void flush_file(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::unique_lock lk(g_lock);
    File* f = file(c.x[0]);
    if (!f) {
        c.x[0] = kTargetNotFound;
        return;
    }
    if (!(f->mode & 2)) {
        c.x[0] = 0;
        return;
    }
    // The sync without g_lock, as a write's (reads go on); the file and its name kept for after it.
    const std::shared_ptr<FILE> kept = f->f;
    const std::string guest = f->guest;
    lk.unlock();
    const int e = flush_error(kept.get(), true);
    lk.lock();
    if (e) {
        remember_failed_write(guest, e);
        log("fs: FlushFile(%s): %s", guest.c_str(), std::strerror(e));
    }
    c.x[0] = e ? write_error(e) : 0;
}
NX_HLE("_ZN2nn2fs9FlushFileENS0_10FileHandleE", flush_file);

void get_file_size(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(int64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    std::lock_guard lk(g_lock);
    File* f = file(c.x[1]);
    if (!f) {
        c.x[0] = kTargetNotFound;
        return;
    }
    if (const int e = (f->mode & 2) ? flush_error(f->f.get()) : 0) {
        remember_failed_write(f->guest, e);
        c.x[0] = write_error(e);
        return;
    }
    const int64_t size = plat::file_size(f->f.get());
    if (size < 0) {
        c.x[0] = kTargetLocked;
        return;
    }
    st<int64_t>(c.x[0], size);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE", get_file_size);

void set_file_size(CPU& c) {
    const std::lock_guard wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    File* f = file(c.x[0]);
    if (!f || !(f->mode & 2)) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (int64_t(c.x[1]) < 0) {  // SetFileSize(handle, int64 size)
        c.x[0] = kOutOfRange;
        return;
    }
    if (const int e = flush_error(f->f.get())) {
        remember_failed_write(f->guest, e);
        c.x[0] = write_error(e);
        return;
    }
    const auto ec = qilin::rt::truncate_file(f->f.get(), int64_t(c.x[1]));
    if (ec) log("fs: SetFileSize(%s, %lld): %s", f->guest.c_str(), static_cast<long long>(c.x[1]), ec.message().c_str());
    c.x[0] = !ec ? 0 : ec == std::errc::no_space_on_device ? kUsableSpaceNotEnough : kTargetLocked;
}
NX_HLE("_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl", set_file_size);

// ---- directories ----------------------------------------------------------------------------------------------

// OpenDirectory(DirectoryHandle*, const char* path, int mode): bit 0 lists directories, bit 1 files.
// Bit 31 requests names and types without measuring file sizes.
void open_directory(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(uint64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    std::unique_lock lk(g_lock);
    auto p = resolve(str(c.x[1]));
    // A read-only mount's folder (the game's RomFS, its add-on content) is listed without g_lock, which every read
    // takes: a folder of many files is a long host walk. Its mount is checked again after. A writable mount's stays
    // under the lock, beside the writers.
    const bool unlocked = p && !p->mount->writable;
    const uint64_t mount_id = p ? p->mount->id : 0;
    if (unlocked) lk.unlock();
    std::error_code ec;
    if (!p || !stdfs::is_directory(p->path, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    const uint32_t mode = uint32_t(c.x[2]);
    constexpr uint32_t no_file_size = 1u << 31;
    if ((mode & ~(no_file_size | 3u)) || !(mode & 3u)) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    const bool with_sizes = (mode & no_file_size) == 0;
    Dir d;
    // increment(ec), not a range-for: its operator++ throws on a failed read, and an exception out of an HLE
    // function ends the program.
    for (stdfs::directory_iterator it(p->path, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        const bool directory = it->is_directory(entry_ec);
        if (entry_ec) continue;
        if (directory ? !(mode & 1) : !(mode & 2)) continue;
        if (!directory && !with_sizes && !it->is_regular_file(entry_ec)) continue;
        const uintmax_t size = directory || !with_sizes ? 0 : it->file_size(entry_ec);
        if (entry_ec || size > INT64_MAX) continue;
        d.entries.push_back({qilin::utf8_path(it->path().filename()), directory, int64_t(size)});
    }
    if (ec) {
        log("fs: OpenDirectory(%s): %s", str(c.x[1]), ec.message().c_str());
        c.x[0] = kTargetLocked;
        return;
    }
    std::ranges::sort(d.entries, {}, &Dir::Entry::name);
    if (unlocked) lk.lock();
    d.mount = unlocked ? same_mount(p->mount_name, mount_id) : p->mount;
    if (!d.mount) {  // unmounted meanwhile
        c.x[0] = kPathNotFound;
        return;
    }
    const uint64_t h = g_next_handle++;
    g_dirs[h] = std::move(d);
    st<uint64_t>(c.x[0], h);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", open_directory);

void get_directory_entry_count(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(int64_t))) {
        c.x[0] = kOutOfRange;
        return;
    }
    const std::lock_guard lk(g_lock);
    const auto it = g_dirs.find(c.x[1]);
    if (it == g_dirs.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    st<int64_t>(c.x[0], static_cast<int64_t>(it->second.entries.size()));
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE", get_directory_entry_count);

// ReadDirectory(int64* count, DirectoryEntry* entries, DirectoryHandle, int64 max). An entry is 0x310 bytes: the
// name (0x301), the type at 0x304, the size at 0x308.
void read_directory(CPU& c) {
    std::lock_guard lk(g_lock);
    if (int64_t(c.x[3]) < 0) {
        c.x[0] = kOutOfRange;
        return;
    }
    auto it = g_dirs.find(c.x[2]);
    if (it == g_dirs.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    Dir& d = it->second;
    constexpr uint64_t record_size = 0x310;
    const uint64_t count = std::min<uint64_t>(c.x[3], d.entries.size() - d.next);
    if (count > UINT64_MAX / record_size || !guest_buffer_fits(c.x[1], count * record_size) ||
        (c.x[0] && !guest_buffer_fits(c.x[0], sizeof(int64_t)))) {
        c.x[0] = kOutOfRange;
        return;
    }
    for (uint64_t i = 0; i < count; ++i) {
        const Dir::Entry& e = d.entries[d.next + i];
        const uint64_t out = c.x[1] + i * record_size;
        std::memset(reinterpret_cast<void*>(out), 0, record_size);
        std::memcpy(reinterpret_cast<void*>(out), e.name.data(), fs_guest::utf8_prefix(e.name, 0x300));
        st<uint8_t>(out + 0x304, e.directory ? 0 : 1);
        st<int64_t>(out + 0x308, e.size);
    }
    d.next += static_cast<size_t>(count);
    if (c.x[0]) st<int64_t>(c.x[0], static_cast<int64_t>(count));
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", read_directory);

void close_directory(CPU& c) {
    std::lock_guard lk(g_lock);
    g_dirs.erase(c.x[0]);
}
NX_HLE("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", close_directory);

}  // namespace

// Waits up to `ms` for a file call in progress, a save being committed above all, to end, so that closing the window
// right after the game began a save doesn't cut it (the commit is safe either way, but cut short it is dropped and
// the save before it kept). False when it didn't end in time. The lock is left free: the game's threads go on.
bool fs_wait_idle(int ms) {
    // A commit or a sync holds only g_write_lock through its disk work: both are waited for, in their order.
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, 0));
    std::unique_lock writers(g_write_lock, std::defer_lock);
    if (!writers.try_lock_until(until)) return false;
    std::unique_lock lock(g_lock, std::defer_lock);
    return lock.try_lock_until(until);
}

// fs_wait_idle for the way out: the lock is kept (never let go: the program ends with _Exit), so that no save begins
// in the moment between the wait and the end and is cut short there.
bool fs_hold_for_exit(int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, 0));
    if (!g_write_lock.try_lock_until(until)) return false;
    return g_lock.try_lock_until(until);
}

// Add-on content installed, as nn::aoc indexes it, for hle_system.cpp.
std::vector<int32_t> installed_aoc() {
    std::vector<int32_t> out;
    for (const auto& [id, dir] : process().aoc) {
        if (!valid_aoc_title(id)) continue;
        std::error_code ec;
        if (stdfs::is_directory(qilin::native_path(dir), ec)) out.push_back(int32_t(id - kAocTitleBase));
    }
    return out;
}

}  // namespace nx
