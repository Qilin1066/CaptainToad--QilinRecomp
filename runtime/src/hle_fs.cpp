// nn::fs for the game: its RomFS, its save data and its add-on content as host folders (process.hpp). The game
// mounts each under a name of its choosing ("rom:/...", "save:/...") and every path it opens starts with one. The
// save data is committed as on the console (runtime/save, commit.hpp): the mount is a working copy, and
// CommitSaveData makes it the save in one step.
#include <algorithm>
#include <atomic>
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

#include <qilin/host/writes_under_way.hpp>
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


struct Mount;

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

struct Mount {
    stdfs::path root;
    bool writable = false;
    bool save = false;  // the save data's working copy (CommitSaveData)
    mutable std::shared_mutex readers;
    // Its own number: the same name mounted again later is another mount (a read-only open that let go of g_lock
    // while it looked for its file checks it is still there).
    uint64_t id;
    // A read-only mount's (the RomFS's, add-on content's) open files and folders: kept here under its own lock, not in
    // g_files under g_lock, so its reads never wait for a save's work (g_lock is held through a save's mount, the
    // copy of the committed save, its writes and the removal of its working copy). Their handles carry the mount's
    // number in the upper half (read_only_handle).
    std::mutex handles;
    std::unordered_map<uint64_t, File> files;
    std::unordered_map<uint64_t, Dir> dirs;
    uint32_t next_handle = 1;

    Mount(stdfs::path folder, bool write, bool working_save, uint64_t number)
        : root(std::move(folder)), writable(write), save(working_save), id(number) {}
};

// What a path names, copied while the mount table was locked: `mount` stays valid only while g_lock is held (every
// unmount takes it), so the paths that let it go use the copies.
struct ResolvedPath {
    stdfs::path path;
    const Mount* mount;
    std::string mount_name;
    stdfs::path root;
    bool writable = false;
    bool save = false;
    uint64_t mount_id = 0;
    bool is_root() const { return path == root; }
    bool has_parent_in_mount() const {
        std::error_code ec;
        const auto canonical_root = stdfs::canonical(root, ec);
        if (ec) return false;
        const auto parent = stdfs::canonical(path.parent_path(), ec);
        return !ec && qilin::path_within(canonical_root, parent);
    }
};

std::timed_mutex g_lock;
// The writers' turn, taken before g_lock by every call that changes a writable mount (create, delete, rename, write,
// flush, size, close, the save's mounts and its commit). A commit, a write and a flush hold this one alone through
// their disk work (a commit's copies and syncs, a file's sync: 8-145 ms each on a hard disk), so the game's reads,
// its streamed sound and its loads among them, aren't stopped behind a save; they need only g_lock.
class WritersTurn {
public:
    void lock() { turn_.lock(), begin(); }
    void unlock() { writing_.reset(), turn_.unlock(); }
    template <class Time>
    bool try_lock_until(const Time& until) {
        if (!turn_.try_lock_until(until)) return false;
        begin();
        return true;
    }
    // Held on, with nothing being written (fs_hold_for_exit): a crash from here on needn't wait.
    void rest() { writing_.reset(); }

private:
    // Counted for a crash's wait (writes_under_way.hpp), which can take no lock.
    void begin() { qilin::host::write_posted(), writing_.emplace(); }
    std::timed_mutex turn_;
    std::optional<qilin::host::WriteRunning> writing_;
};
WritersTurn g_write_lock;
// The mount table's own lock, held only to look a mount up or change the table (never across host I/O). Order:
// g_write_lock, g_lock, g_files_lock, g_mounts_lock, a mount's `handles`, its `readers`. A mount is removed with g_lock,
// g_files_lock and this one held exclusively, and only once its reads are done (`readers`).
std::shared_mutex g_mounts_lock;
std::map<std::string, Mount> g_mounts;
uint64_t g_next_mount_id = 1;
// A writable mount's open files: every look-up, insertion, removal and walk of g_files holds g_files_lock (only for
// that, never across host I/O). A file is removed only with g_lock held too (CloseFile, Unmount), so a File found
// under g_lock stays there while g_lock is held. A save file opened only to read is opened, measured and read with
// this lock alone (and its mount's `readers`), so the game's save reads don't wait for a save's writes, creates,
// renames or mount, which hold g_lock through their host I/O.
std::mutex g_files_lock;
std::unordered_map<uint64_t, File> g_files;
std::unordered_map<uint64_t, Dir> g_dirs;
std::atomic<uint64_t> g_next_handle{0x1000};  // (files take it under g_files_lock, folders under g_lock)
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
    const std::shared_lock mounts(g_mounts_lock);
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
    const Mount& m = it->second;
    return ResolvedPath{std::move(out), &m, it->first, m.root, m.writable, m.save, m.id};
}

// The mount named `name`, if it is still the one numbered `id` (g_mounts_lock held).
Mount* same_mount(const std::string& name, uint64_t id) {
    const auto it = g_mounts.find(name);
    return it != g_mounts.end() && it->second.id == id ? &it->second : nullptr;
}

// The mount numbered `id` (g_mounts_lock held).
Mount* mount_by_id(uint64_t id) {
    for (auto& [name, m] : g_mounts)
        if (m.id == id) return &m;
    return nullptr;
}

// A read-only mount's handles: its number in the upper half (a writable mount's count up from 0x1000 in g_files).
bool read_only_handle(uint64_t handle) { return (handle >> 32) != 0; }

// `fn(entry, mount)` on a read-only mount's file or folder `handle`, with that mount's lock held; false when there is
// no such handle. The mount table's lock is held too, so the mount can't go meanwhile.
template <class Fn>
bool with_read_only_file(uint64_t handle, Fn&& fn) {
    const std::shared_lock mounts(g_mounts_lock);
    Mount* m = mount_by_id(handle >> 32);
    if (!m) return false;
    const std::lock_guard lk(m->handles);
    const auto it = m->files.find(handle);
    if (it == m->files.end()) return false;
    fn(it->second, *m);
    return true;
}
template <class Fn>
bool with_read_only_dir(uint64_t handle, Fn&& fn) {
    const std::shared_lock mounts(g_mounts_lock);
    Mount* m = mount_by_id(handle >> 32);
    if (!m) return false;
    const std::lock_guard lk(m->handles);
    const auto it = m->dirs.find(handle);
    if (it == m->dirs.end()) return false;
    fn(it->second, *m);
    return true;
}

uint32_t mount_locked(const char* name, stdfs::path root, bool writable, bool save = false) {
    if (!valid_mount_name(name)) return kPathNotFound;
    const std::unique_lock mounts(g_mounts_lock);
    if (g_mounts.contains(name)) return kMountNameAlreadyExists;
    log("fs: mount %s: -> %s%s", name, qilin::utf8_path(root).c_str(), writable ? " (writable)" : "");
    g_mounts.try_emplace(name, std::move(root), writable, save, g_next_mount_id++);
    return 0;
}

// The RomFS's and add-on content's mounts: only the table's lock (a save being written doesn't hold them up).
uint32_t mount(const char* name, stdfs::path root, bool writable) { return mount_locked(name, std::move(root), writable); }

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

void tell_save_failed() { save::tell_not_saved(data_root()); }

// The save couldn't be read (not: isn't there). The game plays on from nothing then, and its next save would take the
// place of the player's: no commit until it has been read.
std::atomic<bool> g_save_unread{false};

// The save is mounted, but its working copy couldn't be made (a full disk, a folder that can't be written, a file held
// too long): the game reads the committed save itself, and the copy is tried for again at each write. (Refused the
// mount, the game took the save for missing and began from nothing, and nothing was kept for the whole run.)
std::atomic<bool> g_save_uncopied{false};

// The folder the save is kept in isn't there any more: its USB drive taken out, its network share gone.
bool save_place_gone() {
    std::error_code ec;
    return !stdfs::is_directory(data_root(), ec);
}
// Said at the game's open and not only at a write or a commit: it gives the save up there, and nobody heard of it.
void tell_save_place_gone() {
    log("fs: the save's folder is gone (%s)", qilin::utf8_path(data_root()).c_str());
    tell_save_failed();
}

// The working copy of such a mount made after all. (g_write_lock and g_lock held.)
bool copy_save_after_all() {
    if (!g_save_uncopied) return true;
    if (save_place_gone()) {  // (not made anew, empty, where its drive was)
        tell_save_place_gone();
        return false;
    }
    std::string error;
    if (!save::open_working(data_root(), error)) {
        log("fs: the save still can't be written: %s", error.c_str());
        tell_save_failed();
        return false;
    }
    const std::lock_guard files(g_files_lock);
    const std::unique_lock mounts(g_mounts_lock);
    for (auto& [name, m] : g_mounts)
        if (m.save) m.root = save::working_folder(data_root()), m.writable = true;
    g_lost_writes.clear();
    g_save_uncopied = false;
    log("fs: the save can be written now");
    return true;
}

// A file of the save opened to read. Another program that keeps it to itself is waited for, however long that takes (the
// game would begin from nothing); anything else that fails is an error at once.
FILE* open_save_to_read(const stdfs::path& path) {
    for (unsigned turn = 0;; ++turn) {
        FILE* const f = qilin::rt::open_held_file(path, "rb", 250);
        if (f || errno != EBUSY) return f;
        if (turn % 24 == 8) {
            log("fs: %s is held by another program: waiting", qilin::utf8_path(path).c_str());
            save::tell(save::Trouble::in_use);
        }
    }
}

// (Said here and not only at the commit: a game that gives a save up after a failed write never comes to that.)
void remember_failed_write(const std::string& guest, int error) {
    g_lost_writes.try_emplace(guest, error);
    tell_save_failed();
}
void forget_failed_write(const std::string& guest) { g_lost_writes.erase(guest); }

bool save_mounted() {
    const std::shared_lock mounts(g_mounts_lock);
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
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    bool taken = false;
    {
        const std::shared_lock mounts(g_mounts_lock);
        taken = g_mounts.contains(name);
    }
    if (taken) {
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
        g_save_unread = false;
        g_save_uncopied = false;
        if (!save::open_working(data_root(), error)) {
            log("fs: MountSaveData(%s): %s", name, error.c_str());
            tell_save_failed();
            const save::RecoveryPreview there = save::preview_recovery(data_root());
            if (there.action == save::RecoveryPreview::Action::blocked) {
                c.x[0] = kTargetLocked;
                return;
            }
            c.x[0] = mount_locked(name, there.source.empty() ? save::save_folder(data_root()) : there.source, false, true);
            g_save_uncopied = c.x[0] == 0;
            return;
        }
    } else if (!copy_save_after_all()) {
        c.x[0] = kTargetLocked;
        return;
    }
    c.x[0] = mount_locked(name, save::working_folder(data_root()), true, true);
}
NX_HLE("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", mount_save_data);

// The working copy becomes the committed save, in one step (commit.hpp). Files still open for writing are taken
// as they are now (the console refuses the commit; the game closes its file first).
void commit_save_data(CPU& c) {
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (held to the end: no write, delete or unmount meanwhile)
    std::unique_lock lk(g_lock);
    int found = 0;  // 0 none, 1 not the save's, 2 the save's
    {
        const std::shared_lock mounts(g_mounts_lock);
        const auto it = g_mounts.find(str(c.x[0]));
        found = it == g_mounts.end() ? 0 : it->second.save ? 2 : 1;
    }
    if (!found) {
        c.x[0] = kTargetNotFound;
        return;
    }
    if (found == 1) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (g_save_unread) {
        log("fs: CommitSaveData(%s): the save there couldn't be read: it is left as it is", str(c.x[0]));
        tell_save_failed();
        c.x[0] = kTargetLocked;
        return;
    }
    if (!copy_save_after_all()) {
        c.x[0] = kTargetLocked;
        return;
    }
    // A file whose last writes can't reach the disk (a full disk) isn't committed half written: the save as it was
    // is kept, and the game told.
    if (!g_lost_writes.empty()) {
        const auto first = g_lost_writes.begin();  // (named: a reference into *begin() would bind a temporary's)
        const auto& [lost, error] = *first;
        log("fs: CommitSaveData(%s): an earlier write or flush of %s failed (%s): the save is left as it was",
            str(c.x[0]), lost.c_str(), std::strerror(error));
        tell_save_failed();
        c.x[0] = write_error(error);
        return;
    }
    // The files open for writing, taken from the table first (their flushes are host I/O: not under g_files_lock).
    std::vector<std::pair<std::shared_ptr<FILE>, std::string>> writing;
    {
        const std::lock_guard files(g_files_lock);
        for (const auto& [handle, file_] : g_files)
            if (file_.mode & 2) writing.emplace_back(file_.f, file_.guest);
    }
    for (const auto& [kept, guest] : writing)
        if (const int e = flush_error(kept.get())) {
            remember_failed_write(guest, e);
            log("fs: CommitSaveData(%s): %s can't be written (%s): the save is left as it was", str(c.x[0]),
                guest.c_str(), std::strerror(e));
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
    // Taken out of the table: closed after the table's lock (a read-only mount's files after g_lock too).
    decltype(g_mounts)::node_type gone;
    std::vector<File> closing;
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    {
        const std::lock_guard files(g_files_lock);
        const std::unique_lock mounts(g_mounts_lock);
        auto it = g_mounts.find(str(c.x[0]));
        if (it == g_mounts.end()) return;
        const Mount* mount = &it->second;
        {
            // Finish reads that already own a file, then close handles before dropping the working copy.
            const std::unique_lock readers(mount->readers);
            std::erase_if(g_files, [&](auto& pair) {
                if (pair.second.mount != mount) return false;
                closing.push_back(std::move(pair.second));
                return true;
            });
            std::erase_if(g_dirs, [&](const auto& pair) { return pair.second.mount == mount; });
        }
        gone = g_mounts.extract(it);
    }
    closing.clear();  // (its files closed before its working copy is removed: Windows won't remove an open file)
    const bool was_save = gone.mapped().save;
    if (was_save && !save_mounted()) {
        g_save_uncopied = false;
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
    // The host's look at the entry without g_lock (only the host path is used: resolve copies it from the table).
    const std::optional<ResolvedPath> p = resolve(str(c.x[1]));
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
    // The host's query without g_lock (the table's copies of the mount's folder and kind are used).
    const auto p = resolve(str(c.x[1]));
    if (!p) {
        c.x[0] = kPathNotFound;
        return;
    }
    uintmax_t bytes = 0;
    if (total || p->writable) {
        std::error_code ec;
        const auto space = stdfs::space(p->root, ec);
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
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    auto p = resolve(str(c.x[0]));
    if (p && p->save && !p->writable && copy_save_after_all()) p = resolve(str(c.x[0]));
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
        if (p->save && save_place_gone()) tell_save_place_gone();
        c.x[0] = kPathNotFound;
        return;
    }
    errno = 0;
    FILE* f = qilin::rt::open_file(p->path, "wbx");
    if (!f) {
        const int error = errno;
        if (p->save && error != EEXIST) {  // (the game gives the save up here, and never comes to a commit)
            log("fs: CreateFile(%s): %s", str(c.x[0]), std::strerror(error));
            tell_save_failed();
        }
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
        else if (p->save) tell_save_failed();
        log("fs: CreateFile(%s, %lld): %s", str(c.x[0]), static_cast<long long>(c.x[1]), ec.message().c_str());
        c.x[0] = ec == std::errc::no_space_on_device ? kUsableSpaceNotEnough : kTargetLocked;
        return;
    }
    forget_failed_write(str(c.x[0]));  // a new file: whatever an old one of the name lost is gone with it
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs10CreateFileEPKcl", create_file);

void delete_file(CPU& c) {
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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

// A writable mount's file (g_lock held: it stays in the table while that is held).
File* file(uint64_t handle) {
    const std::lock_guard files(g_files_lock);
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
    const char* guest = str(c.x[1]);
    const uint32_t mode = uint32_t(c.x[2]);
    if ((mode & ~7u) || !(mode & 3u) || ((mode & 4u) && !(mode & 2u))) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    auto p = resolve(guest);
    if (p && p->save && !p->writable) {
        if (mode & 2) {
            const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
            const std::lock_guard lk(g_lock);
            if (copy_save_after_all()) p = resolve(guest);
        } else if (std::error_code none; stdfs::is_regular_file(p->path, none)) {
            FILE* const f = open_save_to_read(p->path);
            if (!f) {
                g_save_unread = true;
                c.x[0] = kTargetLocked;
                return;
            }
            std::fclose(f);
        }
    }
    // A read-only mount's file (the RomFS's, add-on content's) takes no g_lock at all: it goes in its mount's table.
    const bool read_only = p && !p->writable;
    // A file opened to read is looked for and opened without g_lock: every thread's ReadFile of a save file takes
    // it, and the host's open (a cold disk, a virus scanner looking at it first: tens of ms) held them up behind it.
    // Its mount is checked again after.
    const bool unlocked = p && !(mode & 2);
    std::unique_lock lk(g_lock, std::defer_lock);
    if (!read_only && !unlocked) lk.lock();
    std::error_code ec;
    const stdfs::file_status status = p ? stdfs::status(p->path, ec) : stdfs::file_status{};
    // (One of the save's that can't even be asked about isn't missing: the game would begin a new save over it.)
    const bool found = p && (stdfs::is_regular_file(status) || (p->save && status.type() == stdfs::file_type::none));
    const bool allowed = found && (!(mode & 2) || p->writable);
    std::shared_ptr<FILE> f;
    if (allowed)
        if (FILE* opened = (mode & 2) ? qilin::rt::open_held_file(p->path, "r+b")
                           : p->save  ? open_save_to_read(p->path)
                                      : qilin::rt::open_file(p->path, "rb"))
            f.reset(opened, [](FILE* x) { std::fclose(x); });
    if (read_only && found && f) {
        uint64_t h = 0;
        {
            const std::shared_lock mounts(g_mounts_lock);
            if (Mount* m = same_mount(p->mount_name, p->mount_id)) {
                const std::lock_guard handles(m->handles);
                h = p->mount_id << 32 | m->next_handle++;
                if (!uint32_t(h)) h = p->mount_id << 32 | m->next_handle++;  // (0 after 4 billion opens: skipped)
                m->files[h] = File{std::move(f), int(mode), guest, m};
            }
        }
        if (!h) {  // unmounted meanwhile
            c.x[0] = kPathNotFound;
            return;
        }
        if (g_trace) log("fs: OpenFile(%s, %u) -> %llx", guest, unsigned(mode), (unsigned long long)h);
        st<uint64_t>(c.x[0], h);
        c.x[0] = 0;
        return;
    }
    // A writable mount's, with the files' table locked now (and g_lock too for a file opened to write): still the
    // mount the path was resolved in (the path was resolved before the locks were taken). A file opened to read
    // goes in the table without g_lock: an unmount removes the mount and its files with g_files_lock held, so the
    // mount found here keeps until the file is in. (A read-only mount's file comes here only refused or not opened.)
    std::unique_lock files(g_files_lock, std::defer_lock);
    const Mount* where = nullptr;
    if (p && !read_only) {
        files.lock();
        const std::shared_lock mounts(g_mounts_lock);
        where = same_mount(p->mount_name, p->mount_id);
    }
    if (!found && where && p->save && save_place_gone()) {  // not missing: the game would begin a new save
        if (mode & 2) tell_save_place_gone();
        else g_save_unread = true;
        c.x[0] = kTargetLocked;
        return;
    }
    if (!found || (!read_only && !where)) {
        if (g_trace) log("fs: OpenFile(%s): not found", guest);
        c.x[0] = kPathNotFound;
        return;
    }
    if (!allowed) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    if (!f) {
        if (p->save && !(mode & 2)) {
            g_save_unread = true;
        } else if (p->save) {
            log("fs: OpenFile(%s): the save can't be opened to write", guest);
            tell_save_failed();
        }
        c.x[0] = kTargetLocked;
        return;
    }
    const uint64_t h = g_next_handle++;
    g_files[h] = {std::move(f), int(mode), guest, where};
    files.unlock();
    if (g_trace) log("fs: OpenFile(%s, %u) -> %llx", guest, unsigned(mode), (unsigned long long)h);
    st<uint64_t>(c.x[0], h);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", open_file);

void close_file(CPU& c) {
    // The host file is closed after the locks are let go (a scanner may look at it as it closes): kept here, and
    // a ReadFile still going holds its own reference.
    std::shared_ptr<FILE> closing;
    if (read_only_handle(c.x[0])) {  // a read-only mount's: its own lock only
        const std::shared_lock mounts(g_mounts_lock);
        if (Mount* m = mount_by_id(c.x[0] >> 32)) {
            const std::lock_guard handles(m->handles);
            if (const auto it = m->files.find(c.x[0]); it != m->files.end()) {
                closing = std::move(it->second.f);
                m->files.erase(it);
            }
        }
        return;
    }
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
    std::lock_guard lk(g_lock);
    if (File* f = file(c.x[0])) {
        // Its last writes, said now: a closed file isn't among those a commit checks.
        if (const int e = (f->mode & 2) ? flush_error(f->f.get()) : 0) {
            log("fs: CloseFile(%s): its last writes can't be written (%s)", f->guest.c_str(), std::strerror(e));
            remember_failed_write(f->guest, e);
        }
        closing = std::move(f->f);
        const std::lock_guard files(g_files_lock);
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
    bool unlocked = false;  // the file taken without g_lock: its size asked of the host after
    if (read_only_handle(c.x[1])) {
        // A read-only mount's file: its mount's lock only, and the size asked of the host after it.
        unlocked = true;
        int mode = 0;
        if (!with_read_only_file(c.x[1], [&](const File& file_, const Mount& m) {
                mode = file_.mode;
                if (!(mode & 1) || (requested && !c.x[3])) return;
                reader = std::shared_lock(m.readers);
                f = file_.f;
            })) {
            c.x[0] = kTargetNotFound;
            return;
        }
        if (!f) {
            if (c.x[0]) st<uint64_t>(c.x[0], 0);
            c.x[0] = kUnsupportedOperation;
            return;
        }
    } else {
        // A save file opened only to read: the files' table and its mount's `readers` only, so a save being written
        // (g_lock held through its host I/O) doesn't hold the read up. Nothing of its own to flush first.
        const std::lock_guard files(g_files_lock);
        const auto it = g_files.find(c.x[1]);
        if (it != g_files.end() && !(it->second.mode & 2) && (it->second.mode & 1) && (!requested || c.x[3])) {
            reader = std::shared_lock(it->second.mount->readers);
            f = it->second.f;
            unlocked = true;
        }
    }
    if (unlocked) {
        const int64_t size = plat::file_size(f.get());
        if (size < 0 || !fs_guest::read_fits(offset, size)) {
            if (c.x[0]) st<uint64_t>(c.x[0], 0);
            c.x[0] = size < 0 ? kTargetLocked : kOutOfRange;
            return;
        }
        requested = std::min(requested, uint64_t(size - offset));
    } else {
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
    // (Only the save's mount can be written: this is one of its files.)
    if (!read_only_handle(c.x[1]) && (error || read)) g_save_unread = bool(error);
    if (c.x[0]) st<uint64_t>(c.x[0], read);
    c.x[0] = error ? kTargetLocked : 0;
}
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", read_file);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", read_file);

// WriteFile(FileHandle, int64 offset, const void* buffer, size_t size, const WriteOption&): bit 0 of the option
// flushes.
void write_file(CPU& c) {
    if (read_only_handle(c.x[0])) {  // a read-only mount's file (or none): no writers' lock to wait for
        c.x[0] = kUnsupportedOperation;
        return;
    }
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    if (read_only_handle(c.x[0])) {  // a read-only mount's file has nothing to flush (and waits for no writer)
        c.x[0] = with_read_only_file(c.x[0], [](const File&, const Mount&) {}) ? 0 : kTargetNotFound;
        return;
    }
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    if (read_only_handle(c.x[1])) {  // a read-only mount's file: its mount's lock only, the host asked after it
        std::shared_ptr<FILE> kept;
        if (!with_read_only_file(c.x[1], [&](const File& file_, const Mount&) { kept = file_.f; })) {
            c.x[0] = kTargetNotFound;
            return;
        }
        const int64_t size = plat::file_size(kept.get());
        if (size < 0) {
            c.x[0] = kTargetLocked;
            return;
        }
        st<int64_t>(c.x[0], size);
        c.x[0] = 0;
        return;
    }
    {
        // A save file opened only to read: measured without g_lock (nothing of its own to flush first).
        std::shared_ptr<FILE> kept;
        {
            const std::lock_guard files(g_files_lock);
            const auto it = g_files.find(c.x[1]);
            if (it != g_files.end() && !(it->second.mode & 2)) kept = it->second.f;
        }
        if (kept) {
            const int64_t size = plat::file_size(kept.get());
            if (size < 0) {
                c.x[0] = kTargetLocked;
                return;
            }
            st<int64_t>(c.x[0], size);
            c.x[0] = 0;
            return;
        }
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
    if (read_only_handle(c.x[0])) {
        c.x[0] = kUnsupportedOperation;
        return;
    }
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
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
    auto p = resolve(str(c.x[1]));
    // A read-only mount's folder (the game's RomFS, its add-on content) is listed without g_lock: a folder of many
    // files is a long host walk. It is kept in its mount's table, its mount checked again then. A writable mount's
    // stays under the lock, beside the writers.
    const bool unlocked = p && !p->writable;
    std::unique_lock lk(g_lock, std::defer_lock);
    if (!unlocked) lk.lock();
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
    if (unlocked) {
        uint64_t h = 0;
        {
            const std::shared_lock mounts(g_mounts_lock);
            if (Mount* m = same_mount(p->mount_name, p->mount_id)) {
                const std::lock_guard handles(m->handles);
                h = p->mount_id << 32 | m->next_handle++;
                if (!uint32_t(h)) h = p->mount_id << 32 | m->next_handle++;
                d.mount = m;
                m->dirs[h] = std::move(d);
            }
        }
        if (!h) {  // unmounted meanwhile
            c.x[0] = kPathNotFound;
            return;
        }
        st<uint64_t>(c.x[0], h);
        c.x[0] = 0;
        return;
    }
    {
        const std::shared_lock mounts(g_mounts_lock);
        d.mount = same_mount(p->mount_name, p->mount_id);  // (resolved before g_lock was taken)
    }
    if (!d.mount) {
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
    if (read_only_handle(c.x[1])) {
        int64_t count = 0;
        const bool known = with_read_only_dir(c.x[1], [&](const Dir& d, const Mount&) { count = int64_t(d.entries.size()); });
        if (known) st<int64_t>(c.x[0], count);
        c.x[0] = known ? 0 : kTargetNotFound;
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
void read_entries(CPU& c, Dir& d);

void read_directory(CPU& c) {
    if (int64_t(c.x[3]) < 0) {
        c.x[0] = kOutOfRange;
        return;
    }
    if (read_only_handle(c.x[2])) {  // a read-only mount's folder: its mount's lock only
        if (!with_read_only_dir(c.x[2], [&](Dir& d, const Mount&) { read_entries(c, d); })) c.x[0] = kTargetNotFound;
        return;
    }
    std::lock_guard lk(g_lock);
    auto it = g_dirs.find(c.x[2]);
    if (it == g_dirs.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    read_entries(c, it->second);
}
NX_HLE("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", read_directory);

// The next entries of `d` to the guest (its table's lock held).
void read_entries(CPU& c, Dir& d) {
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

void close_directory(CPU& c) {
    if (read_only_handle(c.x[0])) {
        Dir closing;  // (freed after the lock)
        const std::shared_lock mounts(g_mounts_lock);
        if (Mount* m = mount_by_id(c.x[0] >> 32)) {
            const std::lock_guard handles(m->handles);
            if (const auto it = m->dirs.find(c.x[0]); it != m->dirs.end()) {
                closing = std::move(it->second);
                m->dirs.erase(it);
            }
        }
        return;
    }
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
    g_write_lock.rest();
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
