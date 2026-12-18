// Where this port keeps what it writes (paths.hpp).
#include "qilin/host/paths.hpp"

#include <SDL3/SDL.h>

#include <cerrno>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <string>
#include <system_error>
#include <algorithm>
#include <mutex>
#include <thread>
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
#include <sys/file.h>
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
}  // namespace

void set_app(const char* folder, const char* title) {
    g_folder = folder;
    g_program_name = folder;
    g_title = title;
}
const char* app_title() { return g_title; }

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
    FILE* in = rt::open_file(from, "rb");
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
        const std::u8string name = it->path().filename().u8string();
        if (it.depth() == 0 && (it->path().extension() == ".lock" || name.starts_with(u8"copied-to-"))) {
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
    const std::u8string staging_prefix = now.filename().u8string() + u8".copying-";
    for (const auto& e : fs::directory_iterator(now.parent_path(), ec))  // a copy cut short before
        if (e.path().filename().u8string().starts_with(staging_prefix)) {
            std::error_code ignored;
            fs::remove_all(e.path(), ignored);
        }
    ec.clear();
    const std::string pid = std::to_string(process_id());
    const fs::path staging = now.parent_path() / (staging_prefix + std::u8string(pid.begin(), pid.end()));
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

std::filesystem::path user_folder() {
    static const std::filesystem::path folder = [] {
        std::filesystem::path p;
        std::error_code ec;
        // TOAD_SAVE_DIR, or QILIN_SAVE_DIR, which the player kit's launcher takes for the same folder
        // (tools/player-kit/launcher/kit.hpp: its own state and build cache beside the saves) and passes
        // to the game as the game's own folder. (As Punch-Out!!, Mario Kart: Double Dash!! and Billy
        // Hatcher QilinRecomp's.)
#if defined(_WIN32)
        const wchar_t* env = _wgetenv(L"TOAD_SAVE_DIR");  // (wide, as LOCALAPPDATA above)
        if (!env || !*env) env = _wgetenv(L"QILIN_SAVE_DIR");
#else
        const char* env = std::getenv("TOAD_SAVE_DIR");
        if (!env || !*env) env = std::getenv("QILIN_SAVE_DIR");
#endif
        if (env && *env) {
            p = env;
        } else {
            const std::filesystem::path base = user_data_base();
            if (base.empty()) die("can't find a folder for saves: no LOCALAPPDATA, HOME or XDG_DATA_HOME");
            // (No folder of an earlier release to move: Wii Party's started in qilin/<exe>.)
            p = base / "qilin" / g_folder;
        }
        std::filesystem::create_directories(p, ec);
        if (ec) die("can't create %s: %s", utf8_path(p).c_str(), ec.message().c_str());
        return p;
    }();
    return folder;
}

namespace {
#if defined(_WIN32)
HANDLE g_lock = INVALID_HANDLE_VALUE;  // the data folder's lock, opened unshared
#else
int g_lock = -1;  // the data folder's lock, under flock (closed on exec: restart.cpp's execvp takes it again)
#endif
std::mutex g_lock_mutex;
}  // namespace

bool lock_user_folder(unsigned wait_ms) {
    const std::filesystem::path path = user_folder() / (std::string(g_folder) + ".lock");
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
        std::unique_lock lock(g_lock_mutex);
#if defined(_WIN32)
        // No sharing: a second open fails with a sharing violation while this handle lives.
        // Deleted when the handle closes (on unlock, or by Windows when the process ends, however it ends), so
        // no .lock is left in the folder after the game for a player to take as a sign it didn't close properly.
        const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            g_lock = h;
            return true;
        }
        const DWORD error = GetLastError();
        // (ERROR_DELETE_PENDING: the last copy's .lock, still held open by another program, an antivirus, as it
        // closed. Busy and asked again, not run unlocked beside the next copy.)
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_DELETE_PENDING) {
            std::fprintf(stderr, "%s: %s can't be opened (error %lu): another copy of the game on this folder won't be noticed\n", g_program_name,
                         utf8_path(path).c_str(), static_cast<unsigned long>(error));
            return true;
        }
#else
        int fd;
        do { fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644); } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            std::fprintf(stderr, "%s: %s can't be opened (%s): another copy of the game on this folder won't be noticed\n", g_program_name,
                         path.c_str(), std::strerror(errno));
            return true;
        }
        int result;
        do { result = flock(fd, LOCK_EX | LOCK_NB); } while (result != 0 && errno == EINTR);
        if (result == 0) {
            g_lock = fd;
            return true;
        }
        const int error = errno;
        close(fd);
        if (error != EWOULDBLOCK && error != EAGAIN) {
            std::fprintf(stderr, "%s: %s can't be locked (%s): another copy of the game on this folder won't be noticed\n", g_program_name,
                         path.c_str(), std::strerror(error));
            return true;
        }
#endif
        lock.unlock();
        const auto now = std::chrono::steady_clock::now();
        if (now >= until) return false;
        std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(50)));
    }
}

void unlock_user_folder() {
    const std::lock_guard lock(g_lock_mutex);
#if defined(_WIN32)
    if (g_lock != INVALID_HANDLE_VALUE) CloseHandle(g_lock), g_lock = INVALID_HANDLE_VALUE;
#else
    if (g_lock >= 0) close(g_lock), g_lock = -1;
#endif
}

}  // namespace qilin::host
