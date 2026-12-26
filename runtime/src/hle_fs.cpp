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
#include <set>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nx/guest_buffer.hpp>
#include <nx/runtime.h>
#include <nx/save/commit.hpp>
#include <nx/save/import.hpp>
#include <nx/save/players.hpp>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#endif

#include <qilin/host/writes_under_way.hpp>
#include <qilin/path.hpp>
#include <qilin/rt/file.hpp>
#include <qilin/rt/long_frame.hpp>
#include <qilin/rt/options.hpp>

#include "free_memory.hpp"
#include "fs_guest.hpp"
#include "before_end.hpp"
#include "load_order.hpp"
#include "mod_files.hpp"
#include "packed_file.hpp"
#include "platform.hpp"
#include "player_notices.hpp"
#include "process.hpp"
#include "read_ahead.hpp"

namespace nx {

// Whose save this run plays, the same from the first question to the end of the run.
int fs_player() {
    static const int player = [] {
        const std::filesystem::path data = qilin::native_path(process().data);
        const int asked = process().player;
        if (asked <= 0) return save::chosen_player(data);
        for (const save::Player& p : save::players(data))
            if (p.number == asked) return asked;
        const int chosen = save::chosen_player(data);
        log("save: there is no player %d: player %d plays", asked, chosen);
        return chosen;
    }();
    return player;
}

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
    // A read-only mount's: its size when it was opened (it doesn't change), and where it is, to open it again.
    int64_t size = -1;
    stdfs::path path{};
};

// A read-only mount's file just opened, or what is there instead.
struct Found {
    std::shared_ptr<FILE> f;
    int64_t size = -1;
    bool directory = false;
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
    // The player's replacements for its files (the RomFS's and add-on content's; null: none). Never changed once made.
    std::shared_ptr<const fs_guest::ModFiles> mods;
    // The file asked about last (GetEntryType): the game opens it next, and it is open already.
    stdfs::path probed;
    Found probe;
    uint32_t add_on = 0;  // the add-on content's index; 0: not one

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
    std::shared_ptr<const fs_guest::ModFiles> mods;  // (set where the mount has any)
    std::string inside;                              // a read-only mount's: the path within the mount
    stdfs::path games;  // where `path` is a mod's file: the game's own of that name (there may be none)
    uint32_t add_on = 0;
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
    const auto& mods = it->second.mods;
    std::string inside;
    std::string_view rest = p.substr(colon + 1);
    while (!rest.empty()) {
        const size_t slash = rest.find('/');
        const std::string_view part = rest.substr(0, slash);
        if (!part.empty() && part != ".") {
            const std::optional<stdfs::path> name = fs_guest::component(part);
            if (!name) return std::nullopt;
            out /= *name;
            if (!it->second.writable) inside.append(inside.empty() ? "" : "/").append(part);
        }
        if (slash == std::string_view::npos) break;
        rest = rest.substr(slash + 1);
    }
    const Mount& m = it->second;
    stdfs::path games;
    if (mods)
        if (const auto* own = mods->find(inside)) {
            // A mod's file. Its folder only where the game has none: the game's is listed with the mod's files in it.
            std::error_code ec;
            if (!own->directory || !stdfs::is_directory(out, ec)) games = std::exchange(out, own->path);
        }
    return ResolvedPath{std::move(out), &m, it->first, m.root, m.writable, m.save, m.id, mods, std::move(inside), std::move(games), m.add_on};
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

uint32_t mount_locked(const char* name, stdfs::path root, bool writable, bool save = false,
                      std::shared_ptr<const fs_guest::ModFiles> mods = {}, uint32_t add_on = 0) {
    if (!valid_mount_name(name)) return kPathNotFound;
    const std::unique_lock mounts(g_mounts_lock);
    if (g_mounts.contains(name)) return kMountNameAlreadyExists;
    log("fs: mount %s: -> %s%s", name, qilin::utf8_path(root).c_str(), writable ? " (writable)" : "");
    Mount& made = g_mounts.try_emplace(name, std::move(root), writable, save, g_next_mount_id++).first->second;
    made.mods = std::move(mods), made.add_on = add_on;
    return 0;
}

stdfs::path data_root() { return qilin::native_path(process().data); }
// The player's, fs_player's: chosen for the next start in the settings meanwhile changes nothing here.
stdfs::path save_root() { return save::player_folder(data_root(), fs_player()); }

// ---- the game's own files (read-only mounts) -------------------------------------------------------------------

std::atomic<int> g_files_awaited{0};  // threads of the game's waiting for a drive to come back
std::atomic<int> g_game_reads{0};     // reads of the game's own files under way: nothing for later is read meanwhile
ReadAhead* g_read_ahead = nullptr;    // (set before the game's threads start; never ended: the program leaves with _Exit)

// The files opened last, for a crash's report (which can take no lock): written whole before the count goes up.
constexpr size_t kLastFiles = 4;
char g_last_files[kLastFiles][96];
std::atomic<uint32_t> g_last_files_count{0};
std::mutex g_last_files_lock;
void remember_opened(std::string_view guest) {
    const std::lock_guard hold(g_last_files_lock);
    const uint32_t n = g_last_files_count.load(std::memory_order_relaxed);
    char* const to = g_last_files[n % kLastFiles];
    const size_t size = std::min(guest.size(), sizeof g_last_files[0] - 1);
    std::memcpy(to, guest.data(), size);
    to[size] = 0;
    g_last_files_count.store(n + 1, std::memory_order_release);
}

// The drive with the game's files was pulled out, went to sleep, or its network is gone: the game would take each of its
// files for missing and stop. It waits here instead until they are back, however long that takes; the window goes on.
// False: they are there (what failed has another reason).
bool await_files(const stdfs::path& root) {
    std::error_code ec;
    if (stdfs::is_directory(root, ec)) return false;
    log("fs: the game's files can't be reached (%s): waiting for %s", ec ? ec.message().c_str() : "no such folder",
        qilin::utf8_path(root).c_str());
    ++g_files_awaited;
    for (unsigned turn = 0; !stdfs::is_directory(root, ec); ++turn) {
        if (turn % 24 == 0)  // (every six seconds: the banner stays eight)
            tell_player("The game's files can't be read. Is their drive still connected? The game goes on by itself as soon as they are back.");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    --g_files_awaited;
    log("fs: the game's files are back");
    return true;
}

// Opens a read-only mount's file in one step: what it is and how large is asked of the open file, not of the disk again.
Found open_found(const stdfs::path& path) {
    Found found;
    if (FILE* const opened = qilin::rt::open_held_file(path, "rb")) {
        found.f.reset(opened, [](FILE* x) { std::fclose(x); });
#if !defined(_WIN32)
        struct stat is {};  // (a folder can be opened here too)
        if (fstat(fileno(opened), &is) != 0 || !S_ISREG(is.st_mode)) {
            found.directory = S_ISDIR(is.st_mode);
            found.f.reset();
            return found;
        }
#endif
        found.size = plat::file_size(opened);
        if (found.size < 0) found.f.reset();
    } else {
        std::error_code ec;
        found.directory = stdfs::is_directory(path, ec);
    }
    return found;
}

// A mod's file the game can't use: gone or locked since the mods were looked through, damaged, or not packed as the game's
// is (it would stop there). The game's own takes its place, and the log says so.
const char* unusable(const Found& own, const stdfs::path& path) {
    if (!own.f) return "it can't be opened";
    char magic[4] = {};
    if (fs_guest::same_name(qilin::utf8_path(path.extension()), ".szs") &&
        (plat::read_at(own.f.get(), 0, magic, sizeof magic) != sizeof magic || std::memcmp(magic, "Yaz0", 4) != 0))
        return "it isn't packed as the game's files are (Yaz0)";
    // Whole and undamaged, looked at once: the game would stop over half a download.
    static std::mutex lock;
    static std::map<stdfs::path, const char*> known;
    if (std::memcmp(magic, "Yaz0", 4) != 0) return nullptr;
    const std::lock_guard hold(lock);
    const auto [at, fresh] = known.try_emplace(path, nullptr);
    if (fresh) {
        std::vector<uint8_t> piece(size_t(std::clamp<int64_t>(own.size, 1, 1 << 20)));
        PackedCheck check;
        for (int64_t from = 0; from < own.size;) {
            const uint64_t got = plat::read_at(own.f.get(), from, piece.data(), std::min<uint64_t>(piece.size(), uint64_t(own.size - from)));
            if (!got) break;
            check.feed({piece.data(), size_t(got)});
            from += int64_t(got);
        }
        at->second = check.problem();
    }
    return at->second;
}

// What is at `p` in a read-only mount. (Waits while the drive is gone.)
Found find_file(ResolvedPath& p) {
    for (;;) {
        {
            const std::shared_lock mounts(g_mounts_lock);
            if (Mount* m = same_mount(p.mount_name, p.mount_id)) {
                const std::lock_guard handles(m->handles);
                if (m->probe.f && m->probed == p.path) return std::exchange(m->probe, {});
            }
        }
        Found found = open_found(p.path);
        if (!p.games.empty() && !found.directory)
            if (const char* why = unusable(found, p.path)) {
                log("mods: %s is left out: %s", qilin::utf8_path(p.path).c_str(), why);
                p.path = std::exchange(p.games, {});
                continue;
            }
        if (found.f || found.directory || !await_files(p.root)) return found;
    }
}

// The bytes of a read-only mount's file: all that was asked for, or an error. A failed read is tried again with the file
// opened anew (a drive that woke up or was put back in gives the old handle nothing any more).
bool read_found(uint64_t handle, std::shared_ptr<FILE>& f, const stdfs::path& root, const stdfs::path& path, int64_t offset,
                void* to, uint64_t size) {
    for (int failed = 0;;) {
        std::error_code error;
        if (plat::read_at(f.get(), offset, to, size, &error) == size && !error) return true;
        if (await_files(root)) {
            failed = 0;
        } else if (++failed > 4) {
            log("fs: %s can't be read at %lld (%s)", qilin::utf8_path(path).c_str(), static_cast<long long>(offset),
                error ? error.message().c_str() : "it is shorter than it was");
            tell_player("{0} can't be read: the game may stop. Check the drive, then copy or extract the game's files again.",
                        qilin::utf8_path(path.filename()));
            return false;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(40 * failed));
        }
        if (Found again = open_found(path); again.f) {
            f = again.f;
            // (Only if the table is free: an unmount holding it waits for this read to end.)
            if (const std::shared_lock mounts(g_mounts_lock, std::try_to_lock); mounts)
                if (Mount* m = mount_by_id(handle >> 32)) {
                    const std::lock_guard handles(m->handles);
                    if (const auto it = m->files.find(handle); it != m->files.end()) it->second.f = std::move(again.f);
                }
        }
    }
}

// What a write that failed (errno) tells the game: a full disk as the console says it (the game then says the save
// couldn't be made, instead of believing it was), anything else as a locked target.
uint32_t write_error(int error) { return error == ENOSPC ? kUsableSpaceNotEnough : kTargetLocked; }

// Flush the working file's buffered bytes, optionally synchronizing them to storage.
int flush_error(FILE* f, bool durable = false) {
    errno = 0;
    if (durable ? qilin::rt::sync_file(f) : std::fflush(f) == 0) return 0;
    return errno ? errno : EIO;
}

// A save that failed is said on the player's screen (save::tell), and that the next one worked too (g_write_lock held).
bool g_save_failed = false;
void tell_save_failed() { g_save_failed = true, save::tell_not_saved(save_root()); }

// The save couldn't be read (not: isn't there). The game plays on from nothing then, and its next save would take the
// place of the player's: that one is put aside, or the new one kept beside it (save::Unread), and the player told.
// (Only that file, read well before the game wrote anything, says that the save is there after all: what the game reads
// back of its own new save doesn't, nor does another file of the save's.)
std::atomic<bool> g_save_unread{false};
std::mutex g_unread_lock;
std::set<std::string> g_unread_files;
bool g_unread_written = false;  // (under g_unread_lock)
void save_unread(const std::string& guest) {
    const std::lock_guard lock(g_unread_lock);
    if (!g_save_unread.exchange(true)) g_unread_written = false;
    g_unread_files.insert(guest);
}
void save_read(const std::string& guest) {
    const std::lock_guard lock(g_unread_lock);
    if (g_unread_written) return;
    g_unread_files.erase(guest);
    if (g_unread_files.empty()) g_save_unread = false;
}
void forget_unread() {
    const std::lock_guard lock(g_unread_lock);
    g_unread_files.clear(), g_unread_written = false, g_save_unread = false;
}

// Where the save that couldn't be read is, or the new one: said when it happens, and once more at the next start.
std::string g_told_unread;  // (g_write_lock held)
void tell_where_unread(bool start) {
    const save::Unread now = save::unread(save_root());
    const stdfs::path& where = now.apart.empty() ? now.aside : now.apart;
    if (where.empty() || g_told_unread == qilin::utf8_path(where)) return;
    g_told_unread = qilin::utf8_path(where);
    const std::string name = qilin::utf8_path(where.filename());
    if (!now.apart.empty()) {
        log("fs: the save there can neither be read nor moved: the game goes on with %s", g_told_unread.c_str());
        tell_player("Your old save can't be read or moved. The game goes on with the new one, kept in {0}.", name);
        return;
    }
    log("fs: the save that couldn't be read is kept in %s", g_told_unread.c_str());
    tell_player("Your old save couldn't be read. It is kept as {0}. Once it can be read, Import save in the settings brings it back.", name);
    if (start) save::forget_aside(save_root());
}

// The save is mounted, but its working copy couldn't be made (a full disk, a folder that can't be written, a file held
// too long): the game reads the committed save itself, and the copy is tried for again at each write. (Refused the
// mount, the game took the save for missing and began from nothing, and nothing was kept for the whole run.)
std::atomic<bool> g_save_uncopied{false};

// The folder the save is kept in isn't there any more: its USB drive taken out, its network share gone.
bool save_place_gone() {
    std::error_code ec;
    return !stdfs::is_directory(save_root(), ec);
}
// Said at the game's open and not only at a write or a commit: it gives the save up there, and nobody heard of it.
void tell_save_place_gone() {
    log("fs: the save's folder is gone (%s)", qilin::utf8_path(save_root()).c_str());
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
    bool made = save::open_working(save_root(), error);
    if (!made && g_save_unread) {  // (the game has gone on without it: what can't be read doesn't stop the new one)
        made = save::open_working(save_root(), error, true);
        const std::lock_guard unread(g_unread_lock);
        g_unread_written = g_unread_written || made;
    }
    if (!made) {
        log("fs: the save still can't be written: %s", error.c_str());
        tell_save_failed();
        return false;
    }
    const std::lock_guard files(g_files_lock);
    const std::unique_lock mounts(g_mounts_lock);
    for (auto& [name, m] : g_mounts)
        if (m.save) m.root = save::working_folder(save_root()), m.writable = true;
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
            tell_player("Another program is using your save. The game goes on by itself as soon as it is free.");
        }
    }
}

// ---- a save under way, and one that couldn't be kept
// (Both under g_write_lock, but for g_begun_at, which a crash reads.)
// The game asked for a commit, which failed though its working copy is whole (a full disk, a folder held by another
// program, a drive taken out): tried again every few seconds, and on the way out, until it succeeds or the game writes
// something else. It came to the disk only with the game's next save, a course later, or never if the player left.
bool g_commit_due = false;
bool g_commit_again_runs = false;  // the thread that does
std::atomic<int> g_commit_again_ms{5000};  // 0: never (tests)
// Since when the working copy holds what the game has written and not yet committed (steady ms; 0: nothing): the program
// isn't ended between a save's write and its commit, a few ms later.
std::atomic<int64_t> g_begun_at{0};
constexpr int64_t kLongestBegun = 5000;  // (a save it gave up: not waited for any longer)

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1;
}
// A working copy is about to be changed.
void save_changes() {
    if (g_save_unread && !save_place_gone()) {
        const std::lock_guard lock(g_unread_lock);
        g_unread_written = true;
    }
    if (std::exchange(g_commit_due, false)) save::forget_due(save_root());
    if (!g_begun_at.load()) g_begun_at = steady_ms();
}
void save_settled() { g_begun_at = 0; }

// Until the game has committed the save it began, `ms` at most. (Also from a signal handler: no lock, no allocation.)
void await_begun_save(int ms) {
    for (const int64_t until = steady_ms() + ms; steady_ms() < until; std::this_thread::sleep_for(std::chrono::milliseconds(5))) {
        const int64_t since = g_begun_at.load();
        if (!since || steady_ms() - since > kLongestBegun) return;
    }
}

bool save_mounted();
// (g_write_lock held.) True: nothing is left to do.
bool commit_due_save() {
    if (!g_commit_due) return true;
    std::string error;
    try {
        if (!save::commit_again(save_root(), error, g_save_unread)) return false;
    } catch (const std::exception&) {  // (no memory just now)
        return false;
    }
    g_commit_due = false, g_save_failed = false;
    save::forget_due(save_root());
    forget_unread();
    log("fs: the save is kept now%s%s", error.empty() ? "" : ": ", error.c_str());
    if (!save_mounted()) {  // (the unmount left the working copy for this)
        std::error_code ec;
        stdfs::remove_all(save::working_folder(save_root()), ec);
    }
    return true;
}

void commit_again_later() {
    const int ms = g_commit_again_ms.load();
    if (!ms || g_commit_again_runs) return;
    try {
        std::thread([ms] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                const std::lock_guard<WritersTurn> wk(g_write_lock);
                const bool due = g_commit_due;
                if (commit_due_save()) {
                    if (due) tell_player("The game was saved this time.");
                    if (due) tell_where_unread(false);
                    g_commit_again_runs = false;
                    return;
                }
            }
        }).detach();
        g_commit_again_runs = true;
    } catch (const std::system_error&) {  // (no thread to be had: at the game's next save, or on the way out)
    }
}

// At the program's end. Still no room for a copy of the last save: the working copy itself, which the game has no more use for.
void keep_last_save() {
    if (commit_due_save()) return;
    std::string error;
    if (!save::keep_due(save_root(), error)) {
        log("fs: the last save can't be kept now (%s): the next start tries again", error.c_str());
        return;
    }
    g_commit_due = false;
    log("fs: the last save is kept after all");
}

// Before a stop ends the program: the save another thread is in the middle of, and one that waits to be kept.
[[maybe_unused]] const bool g_before_end_set = [] {
    g_before_end = [](bool in_signal) {
        await_begun_save(2000);
        // (Without waiting: the thread that stopped may hold the lock.)
        if (in_signal || !g_write_lock.try_lock_until(std::chrono::steady_clock::now())) return;
        keep_last_save();
        g_write_lock.unlock();
    };
    return true;
}();

// (Said here and not only at the commit: a game that gives a save up after a failed write never comes to that.)
void remember_failed_write(const std::string& guest, int error) {
    save_settled();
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

struct ModsChosen {
    std::vector<std::string> off, order;
    std::atomic<bool> known{false};
};
ModsChosen& mods_chosen() {
    static ModsChosen chosen;  // (set before the game's threads start)
    return chosen;
}

// The player's mods, looked through once: from fs_choose_mods on, while the window is made; the game's mount waits for
// what is left of it. TOAD_MODS=0 leaves them out for a run.
std::shared_ptr<const fs_guest::ModFiles> mods_in_use() {
    const auto read_them = [] {
        std::shared_ptr<const fs_guest::ModFiles> found;
        if (!qilin::rt::env_switch("TOAD_MODS", true)) return found;
        auto read = std::make_shared<fs_guest::ModFiles>(fs_guest::read_mods(data_root() / "mods", mods_chosen().off,
                                                                               qilin::native_path(process().romfs), mods_chosen().order));
        for (const std::string& name : read->packed) {
            log("mods: %s is still packed: unpack it into a folder of its own in the mods folder", name.c_str());
            tell_player("The mod {0} is still packed: unpack it into a folder of its own in the mods folder.", name);
        }
        for (const auto& mod : read->mods)
            log("mods: %s: %zu file%s, %zu of them in place of the game's%s%s", mod.name.c_str(), mod.files,
                mod.files == 1 ? "" : "s", mod.replacing,
                mod.files && !mod.replacing ? ": nothing will change (is it laid out as in the game, and for this game?)" : "",
                mod.code ? "; its changes to the program (exefs) can't be used here" : "");
        if (!read->entries.empty()) found = std::move(read);
        return found;
    };
    static const std::shared_ptr<const fs_guest::ModFiles> mods = [&]() -> std::shared_ptr<const fs_guest::ModFiles> {
        try {
            return read_them();
        } catch (const std::exception& e) {
            log("mods: they can't be read (%s): the game runs without them", e.what());
            return nullptr;
        }
    }();
    return mods;
}

// The same for an add-on content's files: a mod's folder of that title id.
std::shared_ptr<const fs_guest::ModFiles> add_on_mods(uint64_t title, const stdfs::path& root) {
    static std::mutex lock;
    static std::map<uint64_t, std::shared_ptr<const fs_guest::ModFiles>> known;
    const std::lock_guard hold(lock);
    const auto [at, fresh] = known.try_emplace(title);
    if (!fresh || !qilin::rt::env_switch("TOAD_MODS", true)) return at->second;
    std::shared_ptr<fs_guest::ModFiles> read;
    try {
        read = std::make_shared<fs_guest::ModFiles>(
            fs_guest::read_mods(data_root() / "mods", mods_chosen().off, root, mods_chosen().order, title));
    } catch (const std::exception& e) {
        log("mods: those for the add-on content can't be read (%s): the game runs without them", e.what());
        return nullptr;
    }
    for (const auto& mod : read->mods)
        log("mods: %s: %zu file%s for the add-on content %s, %zu of them in place of its own", mod.name.c_str(), mod.files,
            mod.files == 1 ? "" : "s", fs_guest::title_name(title).c_str(), mod.replacing);
    if (!read->entries.empty()) at->second = std::move(read);
    return at->second;
}

void mount_rom(CPU& c) {
    c.x[0] = mount_locked(str(c.x[0]), qilin::native_path(process().romfs), false, false, mods_in_use());
}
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
    if (!save_mounted() && !save::recover(save_root(), error)) {
        log("fs: EnsureSaveData: %s", error.c_str());
        c.x[0] = kTargetLocked;
        return;
    }
    stdfs::create_directories(save::save_folder(save_root()), ec);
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
    if (!save_mounted() && !commit_due_save()) {
        // Still not to be kept: the game reads what it wrote, not the save before it.
        log("fs: MountSaveData(%s): the last save still can't be kept: the game goes on with its working copy", name);
        c.x[0] = mount_locked(name, save::working_folder(save_root()), true, true);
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
        forget_unread();
        g_save_uncopied = false;
        if (!save::open_working(save_root(), error)) {
            log("fs: MountSaveData(%s): %s", name, error.c_str());
            tell_save_failed();
            const save::RecoveryPreview there = save::preview_recovery(save_root());
            if (there.action == save::RecoveryPreview::Action::blocked) {
                c.x[0] = kTargetLocked;
                return;
            }
            c.x[0] = mount_locked(name, there.source.empty() ? save::committed_folder(save_root()) : there.source, false, true);
            g_save_uncopied = c.x[0] == 0;
            return;
        }
        tell_where_unread(true);
    } else if (!copy_save_after_all()) {
        c.x[0] = kTargetLocked;
        return;
    }
    c.x[0] = mount_locked(name, save::working_folder(save_root()), true, true);
}
NX_HLE("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", mount_save_data);

// The working copy becomes the committed save, in one step (commit.hpp). Files still open for writing are taken
// as they are now (the console refuses the commit; the game closes its file first).
void commit_save_data(CPU& c) {
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::save);
    const std::lock_guard<WritersTurn> wk(g_write_lock);  // (held to the end: no write, delete or unmount meanwhile)
    struct Settled {
        ~Settled() { save_settled(); }  // (kept or refused: nothing more comes of it by itself)
    } const settled;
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
    if (g_save_unread && save_place_gone()) {
        tell_save_place_gone();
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
    const bool ok = save::commit(save_root(), error, {}, g_save_unread);
    if (!error.empty()) log("fs: CommitSaveData(%s): %s", str(c.x[0]), error.c_str());
    if (ok && g_save_failed) tell_player("The game was saved this time.");
    if (ok) forget_unread(), tell_where_unread(false);
    g_save_failed = !ok;  // (save::commit has said it when it failed)
    if (ok && g_commit_due) save::forget_due(save_root());
    if (!ok) save::mark_due(save_root(), g_save_unread);
    g_commit_due = !ok;
    if (!ok) commit_again_later();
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
    const stdfs::path root = qilin::native_path(it->second);
    c.x[0] = mount_locked(str(c.x[0]), root, false, false, add_on_mods(id, root), uint32_t(id - kAocTitleBase));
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
    if (was_save && !save_mounted()) g_save_uncopied = false, save_settled();
    if (was_save && !save_mounted() && commit_due_save()) {
        std::error_code ec;
        stdfs::remove_all(save::working_folder(save_root()), ec);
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
    std::optional<ResolvedPath> p = resolve(str(c.x[1]));
    if (p && !p->writable) {
        // The game asks this of each file just before it opens it: it is opened here, and kept for that. (Three
        // questions to the disk, or to a network folder, are one so.)
        Found found = find_file(*p);
        if (!found.f && !found.directory) {
            c.x[0] = kPathNotFound;
            return;
        }
        st<uint32_t>(c.x[0], found.directory ? 0 : 1);
        c.x[0] = 0;
        // (Not the save's: open, its folder can't be moved aside for the next commit.)
        if (found.f && !p->save) {
            Found before;  // (closed after the locks)
            const std::shared_lock mounts(g_mounts_lock);
            if (Mount* m = same_mount(p->mount_name, p->mount_id)) {
                const std::lock_guard handles(m->handles);
                before = std::exchange(m->probe, std::move(found));
                m->probed = std::move(p->path);
            }
        }
        return;
    }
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
    save_changes();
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
    if (p->mount->writable) save_changes();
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
    if (p->mount->writable) save_changes();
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
    save_changes();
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
    save_changes();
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

void open_read_only(CPU& c, ResolvedPath& p, const char* guest, uint32_t mode) {
    Found found = find_file(p);
    if (!found.f) {
        // (Always said: the game looks first whether a file is there, and stops over one that it needs and isn't.)
        log("fs: the game's file %s can't be opened: %s", guest,
            found.directory ? "it is a folder" : "it isn't there, or may not be read");
        // One that is there, but another program keeps or that may not be read: the player can do something about it.
        if (std::error_code none; !found.directory && stdfs::is_regular_file(p.path, none))
            tell_player("{0} can't be read: the game may stop. Check the drive, then copy or extract the game's files again.",
                        qilin::utf8_path(p.path.filename()));
        c.x[0] = kPathNotFound;
        return;
    }
    uint64_t h = 0;
    {
        const std::shared_lock mounts(g_mounts_lock);
        if (Mount* m = same_mount(p.mount_name, p.mount_id)) {
            const std::lock_guard handles(m->handles);
            h = p.mount_id << 32 | m->next_handle++;
            if (!uint32_t(h)) h = p.mount_id << 32 | m->next_handle++;  // (0 after 4 billion opens: skipped)
            m->files[h] = File{std::move(found.f), int(mode), guest, m, found.size, std::move(p.path)};
        }
    }
    if (!h) {  // unmounted meanwhile
        c.x[0] = kPathNotFound;
        return;
    }
    remember_opened(guest);
    if (g_read_ahead) g_read_ahead->opened(load_name(p.add_on, p.inside));
    if (g_trace) log("fs: OpenFile(%s, %u) -> %llx", guest, unsigned(mode), (unsigned long long)h);
    st<uint64_t>(c.x[0], h);
    c.x[0] = 0;
}

void open_file(CPU& c) {
    stdfs::path opening;
    qilin::rt::Waiting waiting(qilin::rt::WaitFor::file, "(being opened)");
    waiting.about(opening);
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
    if (p) opening = p->path;
    if (p && p->save && !p->writable) {
        if (mode & 2) {
            const std::lock_guard<WritersTurn> wk(g_write_lock);  // (before g_lock)
            const std::lock_guard lk(g_lock);
            if (copy_save_after_all()) p = resolve(guest);
        } else if (std::error_code none; stdfs::is_regular_file(p->path, none)) {
            FILE* const f = open_save_to_read(p->path);
            if (!f) {
                save_unread(guest);
                c.x[0] = kTargetLocked;
                return;
            }
            std::fclose(f);
        }
    }
    // A read-only mount's file (the RomFS's, add-on content's) takes no g_lock at all: it goes in its mount's table.
    if (p && !p->writable) {
        if (mode & 2) {
            std::error_code none;
            c.x[0] = stdfs::is_regular_file(p->path, none) ? kUnsupportedOperation : kPathNotFound;
            return;
        }
        open_read_only(c, *p, guest, mode);
        return;
    }
    // A file opened to read is looked for and opened without g_lock: every thread's ReadFile of a save file takes
    // it, and the host's open (a cold disk, a virus scanner looking at it first: tens of ms) held them up behind it.
    // Its mount is checked again after.
    const bool unlocked = p && !(mode & 2);
    std::unique_lock lk(g_lock, std::defer_lock);
    if (!unlocked) lk.lock();
    std::error_code ec;
    const stdfs::file_status status = p ? stdfs::status(p->path, ec) : stdfs::file_status{};
    // (One that can't even be asked about isn't missing: the game would begin a new save over it.)
    const bool found = p && (stdfs::is_regular_file(status) || status.type() == stdfs::file_type::none);
    std::shared_ptr<FILE> f;
    if (found)
        if (FILE* opened = (mode & 2) ? qilin::rt::open_held_file(p->path, "r+b") : open_save_to_read(p->path))
            f.reset(opened, [](FILE* x) { std::fclose(x); });
    // A writable mount's, with the files' table locked now (and g_lock too for a file opened to write): still the
    // mount the path was resolved in (the path was resolved before the locks were taken). A file opened to read
    // goes in the table without g_lock: an unmount removes the mount and its files with g_files_lock held, so the
    // mount found here keeps until the file is in.
    std::unique_lock files(g_files_lock, std::defer_lock);
    const Mount* where = nullptr;
    if (p) {
        files.lock();
        const std::shared_lock mounts(g_mounts_lock);
        where = same_mount(p->mount_name, p->mount_id);
    }
    if (!found && where && p->save && save_place_gone()) {  // not missing: the game would begin a new save
        if (mode & 2) tell_save_place_gone();
        else save_unread(guest);
        c.x[0] = kTargetLocked;
        return;
    }
    if (!found || !where) {
        if (g_trace) log("fs: OpenFile(%s): not found", guest);
        c.x[0] = kPathNotFound;
        return;
    }
    if (!f) {
        if (!(mode & 2)) {
            save_unread(guest);
        } else if (p->save) {
            log("fs: OpenFile(%s): the save can't be opened to write", guest);
            tell_save_failed();
        }
        c.x[0] = kTargetLocked;
        return;
    }
    const uint64_t h = g_next_handle++;
    g_files[h] = File{std::move(f), int(mode), guest, where};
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

// The name the game opened a writable mount's file by.
std::string name_of(uint64_t handle) {
    const std::lock_guard files(g_files_lock);
    const auto it = g_files.find(handle);
    return it == g_files.end() ? std::string() : it->second.guest;
}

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
    int64_t known_size = -1;    // a read-only mount's: as it was opened
    stdfs::path root, path;
    std::string of_save;  // the save's file, where that matters: in a read-only mount, or some of it couldn't be read
    qilin::rt::Waiting waiting(qilin::rt::WaitFor::file);
    waiting.about(path);
    if (read_only_handle(c.x[1])) {
        // A read-only mount's file: its mount's lock only.
        unlocked = true;
        int mode = 0;
        if (!with_read_only_file(c.x[1], [&](const File& file_, const Mount& m) {
                mode = file_.mode;
                if (!(mode & 1) || (requested && !c.x[3])) return;
                reader = std::shared_lock(m.readers);
                f = file_.f;
                known_size = file_.size, root = m.root, path = file_.path;
                if (m.save) of_save = file_.guest;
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
            if (g_save_unread) of_save = it->second.guest;
            unlocked = true;
        }
    }
    if (unlocked) {
        const int64_t size = known_size >= 0 ? known_size : plat::file_size(f.get());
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
        if (g_save_unread) of_save = file_->guest;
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
    // Straight into the game's buffer, in one go. (read_at opens pages the renderer watches.)
    if (known_size >= 0) {
        const bool whole = [&] {
            const struct Reading {
                Reading() { g_game_reads.fetch_add(1, std::memory_order_relaxed); }
                ~Reading() { g_game_reads.fetch_sub(1, std::memory_order_relaxed); }
            } reading;
            return !requested || read_found(c.x[1], f, root, path, offset, reinterpret_cast<void*>(c.x[3]), requested);
        }();
        if (c.x[0]) st<uint64_t>(c.x[0], whole ? requested : 0);
        c.x[0] = whole ? 0 : kTargetLocked;
        if (!of_save.empty() && !whole) save_unread(of_save);
        else if (!of_save.empty() && requested && g_save_unread) save_read(of_save);
        return;
    }
    // (Only the save's mount can be written: this is one of its files.)
    std::error_code error;
    const uint64_t read = requested ? plat::read_at(f.get(), offset, reinterpret_cast<void*>(c.x[3]), requested, &error) : 0;
    if (error) save_unread(name_of(c.x[1]));
    else if (read && !of_save.empty()) save_read(of_save);
    if (c.x[0]) st<uint64_t>(c.x[0], read);
    c.x[0] = error ? kTargetLocked : 0;
}
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", read_file);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", read_file);

// WriteFile(FileHandle, int64 offset, const void* buffer, size_t size, const WriteOption&): bit 0 of the option
// flushes.
void write_file(CPU& c) {
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::save);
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
    save_changes();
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
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::save);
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
    if (read_only_handle(c.x[1])) {  // a read-only mount's file: its mount's lock only, its size as it was opened
        int64_t size = -1;
        if (!with_read_only_file(c.x[1], [&](const File& file_, const Mount&) { size = file_.size; })) {
            c.x[0] = kTargetNotFound;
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
    save_changes();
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
    bool there = p && stdfs::is_directory(p->path, ec);
    if (!there && unlocked && await_files(p->root)) there = stdfs::is_directory(p->path, ec);
    if (!there) {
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
        std::string name = qilin::utf8_path(it->path().filename());
        if (unlocked && fs_guest::litter(name)) continue;  // (a Mac's "._Player.szs" beside each file on a stick, say)
        d.entries.push_back({std::move(name), directory, int64_t(size)});
    }
    if (ec) {
        log("fs: OpenDirectory(%s): %s", str(c.x[1]), ec.message().c_str());
        c.x[0] = kTargetLocked;
        return;
    }
    if (p->mods)
        p->mods->each_in(p->inside, [&](std::string_view name, const fs_guest::ModFiles::Entry& entry) {
            if (entry.directory ? !(mode & 1) : !(mode & 2)) return;
            std::error_code entry_ec;
            const uintmax_t size = entry.directory || !with_sizes ? 0 : stdfs::file_size(entry.path, entry_ec);
            if (entry_ec || size > INT64_MAX) return;
            // (In place of the game's own of that name, which keeps its spelling.)
            const auto games = std::ranges::find_if(d.entries, [&](const Dir::Entry& e) { return fs_guest::same_name(e.name, name); });
            if (games != d.entries.end()) games->directory = entry.directory, games->size = int64_t(size);
            else d.entries.push_back({std::string(name), entry.directory, int64_t(size)});
        });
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

// How often a save that couldn't be kept is tried again; 0: only at the game's next save and on the way out.
void fs_commit_again_every(int ms) { g_commit_again_ms = ms; }

// A copy of the save as the game last committed it, beside it in the data folder (the settings menu's button), with no
// commit under way meanwhile. Any thread but the game's.
save::Result fs_backup_save(int ms) {
    std::unique_lock writers(g_write_lock, std::defer_lock);
    if (!writers.try_lock_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, 0))))
        return {false, "the game is busy with its files", {}};
    return save::backup_save_in_use(save::player_folder(data_root(), fs_player()), "menu");
}

// A new player (players.hpp) whose save is empty, or a copy of the one playing as the game last committed it.
std::optional<int> fs_add_player(int ms, bool copy, std::string& error) {
    std::unique_lock writers(g_write_lock, std::defer_lock);
    if (!writers.try_lock_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, 0)))) {
        error = "the game is busy with its files";
        return std::nullopt;
    }
    return save::add_player(data_root(), error, copy ? fs_player() : 0);
}

// The mods the player's settings leave out, and the order of the others, before the game starts.
void fs_choose_mods(std::vector<std::string> off, std::vector<std::string> order) {
    mods_chosen().off = std::move(off), mods_chosen().order = std::move(order);
    mods_chosen().known.store(true, std::memory_order_release);
    std::error_code ec;
    if (!stdfs::is_directory(data_root() / "mods", ec)) return;
    try {  // (many small files to look at: begun now, not when the game mounts its files)
        std::thread([] { (void)mods_in_use(); }).detach();
    } catch (const std::system_error&) {
    }
}

// The mods there are, with how many files each has (none: it isn't laid out as the game's own files are).
std::vector<fs_guest::ModFiles::Mod> fs_mods() {
    const stdfs::path folder = data_root() / "mods";
    std::vector<fs_guest::ModFiles::Mod> mods = fs_guest::read_mods(folder, {}, qilin::native_path(process().romfs)).mods;
    for (const auto& [id, dir] : process().aoc)
        if (valid_aoc_title(id))
            for (const auto& more : fs_guest::read_mods(folder, {}, qilin::native_path(dir), {}, id).mods)
                for (auto& mod : mods)
                    if (mod.name == more.name) mod.files += more.files, mod.replacing += more.replacing;
    return mods;
}

// What the last start loaded is read from the disk from now on, while the window and the graphics device are made
// (read_ahead.hpp). Once, before the game starts. TOAD_READ_AHEAD=0: not in this run.
void fs_read_ahead() {
    if (g_read_ahead || !qilin::rt::env_switch("TOAD_READ_AHEAD", true)) return;
    ReadAhead::Uses uses;
    uses.order = data_root() / "loading-order.txt";
    uses.log = [](const std::string& line) { log("%s", line.c_str()); };
    uses.damaged = [](const stdfs::path& file, const char* problem) {
        // (A mod's: the game gets its own file instead, and the log names the mod's: unusable().)
        const auto mods = data_root() / "mods";
        if (std::ranges::mismatch(mods, file).in1 == mods.end()) return;
        log("fs: %s is damaged: %s. Copy or extract the game's files again.",
            qilin::utf8_path(file).c_str(), problem);
        tell_player("{0} is damaged: the game may stop. Copy or extract the game's files again.", qilin::utf8_path(file.filename()));
    };
    uses.find = [](std::string_view name) -> std::optional<stdfs::path> {
        const size_t colon = name.find(':');
        if (colon == name.npos) return std::nullopt;
        const std::string_view inside = name.substr(colon + 1);
        // Which mods there are is known only once the settings are read (fs_choose_mods). Not known in time: this file
        // isn't read ahead. (Looked through before, the mods would be those of no choice for the whole run.)
        static const bool any = [] {
            std::error_code ec;
            return stdfs::is_directory(data_root() / "mods", ec);
        }();
        if (any) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!mods_chosen().known.load(std::memory_order_acquire)) {
                if (std::chrono::steady_clock::now() >= until) return std::nullopt;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        stdfs::path root;
        std::shared_ptr<const fs_guest::ModFiles> mods;
        if (name.starts_with("rom:")) {
            root = qilin::native_path(process().romfs);
            if (any) mods = mods_in_use();
        } else {
            const auto at = process().aoc.find(kAocTitleBase + uint64_t(std::strtoul(std::string(name.substr(3, colon - 3)).c_str(), nullptr, 10)));
            if (at == process().aoc.end()) return std::nullopt;
            root = qilin::native_path(at->second);
            if (any) mods = add_on_mods(at->first, root);
        }
        if (mods)
            if (const auto* own = mods->find(inside); own && !own->directory) return own->path;
        return root / qilin::native_path(inside).make_preferred();  // (after \\?\ a / is no separator: qilin::deep_path)
    };
    // The next course is read while this one is played. (With half a gigabyte still free after it: on a small device the
    // memory is the game's and the graphics driver's.)
    uses.busy = [] { return g_game_reads.load(std::memory_order_relaxed) > 0; };
    uses.room = [](uint64_t bytes) { return free_memory().value_or(0) >= bytes + (uint64_t{512} << 20); };
    // The driver's own pipeline cache (tens of MB, one for each graphics device: the last used) and what the renderer noted:
    // the graphics device is no sooner made than the window waits for them.
    std::error_code ec;
    stdfs::path cache;
    stdfs::file_time_type newest{};
    for (stdfs::directory_iterator it(data_root() / "pipelines", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code none;
        if (const auto date = it->last_write_time(none); !none && it->path().extension() == ".cache" && (cache.empty() || date > newest))
            cache = it->path(), newest = date;
    }
    if (!cache.empty()) uses.first = {cache, stdfs::path(cache).replace_extension(".keys"), data_root() / "pipelines" / "shaders.index"};
    g_read_ahead = ReadAhead::start(std::move(uses));
}

// Whether a thread of the game's waits for its files' drive to come back: no picture comes meanwhile, so the window
// shows the last one again with what the player is told.
bool fs_files_awaited() { return g_files_awaited.load(std::memory_order_relaxed) > 0; }

// The files the game opened last, the newest first, for a crash's report. Takes no lock.
const char* fs_last_files() {
    static char text[kLastFiles * 100];
    const uint32_t n = g_last_files_count.load(std::memory_order_acquire);
    size_t at = 0;
    for (uint32_t k = 0; k < std::min<uint32_t>(n, kLastFiles); ++k) {
        const char* name = g_last_files[(n - 1 - k) % kLastFiles];
        if (k) text[at++] = ',', text[at++] = ' ';
        for (size_t i = 0; i < sizeof g_last_files[0] - 1 && name[i]; ++i) text[at++] = name[i];
    }
    text[at] = 0;
    return text;
}

// fs_wait_idle for the way out: the lock is kept (never let go: the program ends with _Exit), so that no save begins
// in the moment between the wait and the end and is cut short there.
bool fs_hold_for_exit(int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, 0));
    await_begun_save(std::min(ms, 1000));
    if (!g_write_lock.try_lock_until(until)) return false;
    keep_last_save();
    g_write_lock.rest();
    return g_lock.try_lock_until(until);
}

// Add-on content installed, as nn::aoc indexes it, for hle_system.cpp.
std::vector<int32_t> installed_aoc() {
    std::vector<int32_t> out;
    for (const auto& [id, dir] : process().aoc) {
        if (!valid_aoc_title(id)) continue;
        std::error_code ec;
        if (stdfs::is_directory(qilin::native_path(dir), ec)) {
            out.push_back(int32_t(id - kAocTitleBase));
            continue;
        }
        static std::mutex lock;
        static std::set<uint64_t> told;
        const std::lock_guard hold(lock);
        if (told.insert(id).second)
            log("fs: the add-on content %s is left out: there is no folder %s (layout.txt)", fs_guest::title_name(id).c_str(), dir.c_str());
    }
    return out;
}

}  // namespace nx
