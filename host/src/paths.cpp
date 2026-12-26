// Where this port keeps what it writes (paths.hpp).
#include "qilin/host/paths.hpp"

#include <SDL3/SDL.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>
#include <algorithm>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"
#include "qilin/program_name.hpp"
#include "qilin/rt/file.hpp"
#if defined(QILIN_IOS)
#include "qilin/host/ios.hpp"
#endif

namespace qilin::host {

namespace {
const char* g_folder = "qilin-game";
const char* g_title = "QilinRecomp";
std::filesystem::path g_user_folder_override;
}  // namespace

void set_app(const char* folder, const char* title) {
    g_folder = folder;
    g_program_name = folder;
    g_title = title;
}
const char* app_title() { return g_title; }
void set_user_folder_override(std::filesystem::path folder) { g_user_folder_override = std::move(folder); }

namespace {
std::filesystem::path user_data_base() {
#if defined(_WIN32)
    // Wide: a narrow getenv gives it in the ANSI code page, which can't hold
    // every user name (Japanese on an English Windows, say).
    if (const wchar_t* p = _wgetenv(L"LOCALAPPDATA"); p && *p) return p;
    // (Unset in a stripped environment, a service's or a launcher's: the profile's own Local folder.)
    if (const wchar_t* p = _wgetenv(L"USERPROFILE"); p && *p) return std::filesystem::path(p) / L"AppData" / L"Local";
#elif defined(QILIN_IOS)
    // The app's Documents, which the Files app shows (UIFileSharingEnabled):
    // the player can copy saves in and out, and backups include them.
    return ios::documents();
#elif defined(__APPLE__)
    if (const char* p = std::getenv("HOME"); p && *p) return std::filesystem::path(p) / "Library" / "Application Support";
#else
    // A relative XDG_DATA_HOME is invalid and ignored, as the XDG base directory spec says (it put the saves under
    // whatever folder the game was started from).
    if (const char* p = std::getenv("XDG_DATA_HOME"); p && *p == '/') return p;
    if (const char* p = std::getenv("HOME"); p && *p) return std::filesystem::path(p) / ".local" / "share";
#endif
    return {};
}

}  // namespace

namespace {
namespace fs = std::filesystem;

#if !defined(_WIN32)
// A folder's entries (files made or renamed in it) on the disk.
bool sync_folder(const fs::path& folder) {
    const int fd = open(folder.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = rt::sync_descriptor(fd);
    close(fd);
    return ok;
}
#endif

std::error_code last_error() { return {errno ? errno : EIO, std::generic_category()}; }

bool copy_file_synced(const fs::path& from, const fs::path& to, std::error_code& ec) {
    errno = 0;
    FILE* in = rt::open_held_file(from, "rb");
    if (!in) {
        ec = last_error();
        return false;
    }
    FILE* out = rt::open_file(to, "wb");
    if (!out) {
        ec = last_error();
        std::fclose(in);
        return false;
    }
    std::vector<char> buffer(size_t{1} << 16);
    bool ok = true;
    for (size_t n; ok && (n = std::fread(buffer.data(), 1, buffer.size(), in)) > 0;) ok = std::fwrite(buffer.data(), 1, n, out) == n;
    ok = ok && !std::ferror(in) && rt::sync_file(out);
    if (!ok) ec = last_error();
    std::fclose(in);
    if (std::fclose(out) != 0 && ok) ec = last_error(), ok = false;
    return ok;
}

// The mark a game's copy leaves in the shared old folder: copied-to-<its folder's name>.
fs::path copied_mark(const fs::path& game) { return fs::path(u8"copied-to-") += game; }

// `from` copied whole into `to` (made here), every file synced and, elsewhere than on Windows (whose
// file system journals its folders), every folder: a copy that the source is deleted after is on
// the disk first. Left out at the top: lock files (another game playing from `from` holds its own,
// unshared on Windows) and the copied-to- marks. False, with ec, at the first thing that fails.
bool copy_folder(const fs::path& from, const fs::path& to, std::error_code& ec) {
    std::vector<fs::path> folders{to};
    if (!fs::create_directory(to, ec) && !ec) ec = std::make_error_code(std::errc::file_exists);
    if (ec) return false;
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path target = to / it->path().lexically_relative(from);
        const fs::file_status status = it->symlink_status(ec);
        if (ec) return false;
        const std::string name = utf8_path(it->path().filename());
        if (it.depth() == 0 && (it->path().extension() == ".lock" || name.starts_with("copied-to-"))) {
            if (fs::is_directory(status)) it.disable_recursion_pending();
            continue;
        }
        if (fs::is_directory(status)) {
            fs::create_directory(target, ec);
            folders.push_back(target);
        } else if (fs::is_regular_file(status)) {
            copy_file_synced(it->path(), target, ec);
        } else {
            ec = std::make_error_code(std::errc::not_supported);  // (a link or a device: none is ours)
        }
        if (ec) return false;
    }
    if (ec) return false;
#if !defined(_WIN32)
    for (const fs::path& folder : folders)
        if (!sync_folder(folder)) {
            ec = last_error();
            return false;
        }
#endif
    return true;
}

int process_id() {
#if defined(_WIN32)
    return static_cast<int>(GetCurrentProcessId());
#else
    return static_cast<int>(getpid());
#endif
}
}  // namespace

std::filesystem::path move_old_folder(const std::filesystem::path& before, const std::filesystem::path& now,
                                      const std::vector<std::string>& sharers) {
    std::error_code ec;
    if (before.empty() || !fs::is_directory(before, ec)) return now;
    const auto source = fs::canonical(before, ec);
    if (ec) return before;
    const auto absolute = fs::absolute(now, ec);
    if (ec) return before;
    const auto destination = fs::weakly_canonical(absolute, ec);
    if (ec) return before;
    if (path_within(source, destination) || path_within(destination, source)) {
        std::fprintf(stderr, "%s: the old and new data folders overlap (%s and %s)\n",
                     g_program_name, utf8_path(before).c_str(), utf8_path(now).c_str());
        return before;
    }
    if (fs::is_empty(before, ec)) {
        fs::remove(before, ec);  // only SDL's own making, and its parent if that's empty too
        if (fs::is_empty(before.parent_path(), ec)) fs::remove(before.parent_path(), ec);
        return now;
    }
    if (fs::exists(now, ec)) return now;
    // The three games shared the old folder, each with its saves in its own title folder of the
    // NAND (nand.cpp). A move took all of it into the first game's folder, and the other two
    // started empty, their saves out of their sight. Each game now takes a copy, made beside its
    // folder and renamed into place once whole (a copy cut short leaves no folder, and the next
    // start makes it again), and the old folder goes once every game has its copy.
    fs::create_directories(now.parent_path(), ec);
    if (ec) return before;
    const std::string staging_prefix = utf8_path(now.filename()) + ".copying-";
    // A copy cut short before.
    for (fs::directory_iterator it(now.parent_path(), ec), end; !ec && it != end; it.increment(ec))
        if (utf8_path(it->path().filename()).starts_with(staging_prefix)) {
            std::error_code ignored;
            fs::remove_all(it->path(), ignored);
        }
    ec.clear();
    const std::string pid = std::to_string(process_id());
    const fs::path staging = now.parent_path() / native_path(staging_prefix + pid);
    if (copy_folder(before, staging, ec)) fs::rename(staging, now, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove_all(staging, ignored);
        if (fs::exists(now, ignored)) return now;  // (another copy of this game made it meanwhile)
        // A copy that fails (a file in it held open, unshared, by another program; a full disk)
        // leaves this run in the old place, and the next start tries again.
        std::fprintf(stderr, "%s: can't copy %s to %s (%s): playing from the old place; the copy is tried again at the next start\n",
                     g_program_name, utf8_path(before).c_str(), utf8_path(now).c_str(), ec.message().c_str());
        return before;
    }
#if !defined(_WIN32)
    sync_folder(now.parent_path());
#endif
    std::fprintf(stderr, "%s: copied %s to %s\n", g_program_name, utf8_path(before).c_str(), utf8_path(now).c_str());
    if (FILE* mark = rt::open_file(before / copied_mark(now.filename()), "wb")) std::fclose(mark);
    for (const std::string& game : sharers)
        if (!fs::exists(before / copied_mark(game), ec)) return now;
    fs::remove_all(before, ec);
    if (ec)
        std::fprintf(stderr, "%s: every game has its copy of %s, but it can't all be removed (%s)\n", g_program_name,
                     utf8_path(before).c_str(), ec.message().c_str());
    else
        std::fprintf(stderr, "%s: removed %s: every game has its copy\n", g_program_name, utf8_path(before).c_str());
    ec.clear();
    if (fs::is_empty(before.parent_path(), ec)) fs::remove(before.parent_path(), ec);
    return now;
}

rt::DataFolderChoice locate_user_folder(std::filesystem::path argument, std::error_code& error) {
    return rt::resolve_data_folder(std::move(argument), [] {
        const auto base = user_data_base();
        return base.empty() ? base : base / "qilin" / g_folder;
    }, error);
}

std::filesystem::path user_folder() {
    static const std::filesystem::path folder = [] {
        std::error_code ec;
        auto selected = locate_user_folder(g_user_folder_override, ec);
        if (selected.path.empty()) die("can't find a folder for saves: no LOCALAPPDATA, HOME or XDG_DATA_HOME. Set one of them, or QILIN_SAVE_DIR to a folder "
                                      "for the saves");
        if (ec) die("can't resolve %s: %s", utf8_path(selected.path).c_str(), ec.message().c_str());
        std::filesystem::create_directories(selected.path, ec);
        if (ec) die("can't create the folder for the saves and settings, %s: %s. Is its drive connected, not full, and may you write there? "
                    "QILIN_SAVE_DIR, if set, names another folder", utf8_path(selected.path).c_str(), ec.message().c_str());
        return selected.path;
    }();
    return folder;
}

FolderTrouble folder_trouble(const std::filesystem::path& folder, std::uintmax_t need) {
    FolderTrouble out;
    std::error_code ec;
    if (const auto space = fs::space(folder, ec); !ec && space.available < need) out.nearly_full = true, out.left = space.available;
    const fs::path probe = folder / (".write-test-" + std::to_string(process_id()));
    errno = 0;
    std::FILE* const file = rt::open_file(probe, "wb");
    bool written = false;
    if (file) {
        // (4 KB: a full disk still takes the name of an empty file.)
        const std::vector<char> bytes(4096, 'x');
        written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() && std::fflush(file) == 0;
        if (!written) ec = last_error();
        std::fclose(file);
        std::error_code ignored;
        fs::remove(probe, ignored);
    } else {
        ec = last_error();
    }
    if (!written) out.refused = true, out.why = ec.message();
    return out;
}

namespace {
rt::FileLock g_lock;
}  // namespace

bool lock_user_folder(unsigned wait_ms, bool* obstructed) {
    if (obstructed) *obstructed = false;
    const std::filesystem::path path = user_folder() / (std::string(g_folder) + ".lock");
    std::error_code error;
    switch (g_lock.acquire(path, wait_ms, error)) {
        case rt::FileLockResult::acquired: return true;
        case rt::FileLockResult::busy: return false;
        case rt::FileLockResult::invalid:
            std::fprintf(stderr, "%s: %s must be a regular lock file\n", g_program_name, utf8_path(path).c_str());
            if (obstructed) *obstructed = true;
            return false;
        case rt::FileLockResult::unavailable:
            std::fprintf(stderr, "%s: %s can't be locked (%s): another copy using this folder won't be noticed\n",
                         g_program_name, utf8_path(path).c_str(), error.message().c_str());
            return true;
    }
    return false;
}

void unlock_user_folder() { g_lock.release(); }

}  // namespace qilin::host
