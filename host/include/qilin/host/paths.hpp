// Where this port keeps what it writes (saves, settings, the pipeline cache).
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace qilin::rt {
struct DataFolderChoice;
}

namespace qilin::host {

// The game this program is (one project builds several): the name of its
// data folder ("wiiplay") and what the system calls it ("Wii Play": the sound
// mixer, the window's application name). Set first thing in main, before
// user_folder() is asked.
void set_app(const char* folder, const char* title);
const char* app_title();
// Set an explicit data folder before the first call to user_folder().
void set_user_folder_override(std::filesystem::path folder);
rt::DataFolderChoice locate_user_folder(std::filesystem::path argument, std::error_code& error);

// The game's data folder, as the other Qilin recomps keep theirs:
// qilin/<folder> (set_app) in the platform's per-user application data (Windows:
// %LOCALAPPDATA%; macOS: ~/Library/Application Support; iPadOS and iOS: the
// app's Documents, which the Files app shows; elsewhere $XDG_DATA_HOME or
// ~/.local/share), or the explicit override, TOAD_SAVE_DIR, or QILIN_SAVE_DIR (the
// launcher's name for it). A relative override is resolved on the first call. The folder is created
// if missing. Up to v0.17.0 it was SDL's folder for Qilin/WiiSports-WiiPlay-QilinComp,
// shared by the three games: each takes a copy of what's there, once.
std::filesystem::path user_folder();
// user_folder's copy of v0.17.0's folder `before` to `now` (given here for the test): the folder to
// play from, `now`, or `before` while the copy fails (a file in it held open, unshared), and the
// next start tries again. The copy is made beside `now` and renamed into place once whole. `before`
// is removed once each of `sharers` (the names of the data folders, beside `now`, of every game
// that shared it) has its copy. An empty `before` (SDL makes it when asked) is removed, with its
// parent if that's empty too; nothing is copied onto a `now` that is there already.
std::filesystem::path move_old_folder(const std::filesystem::path& before, const std::filesystem::path& now,
                                      const std::vector<std::string>& sharers);

// One copy of the game to a data folder: two would overwrite each other's settings, saves,
// pipeline cache and log. Takes `<folder>.lock` in user_folder() for this process (held until it
// ends, however it ends: the system drops the lock with the process); false if another process
// holds it (after waiting up to `wait_ms` for it to let go) or the lock path has a different file type.
// If the folder can't be locked at all
// (a file system without locks), says so on stderr and returns true: the lock guards, it never
// stops the game on its own account. (From Mario Kart: Double Dash!! and Billy Hatcher.)
// `obstructed`: whether it was the latter.
bool lock_user_folder(unsigned wait_ms, bool* obstructed = nullptr);
// Whether the saves can be kept in a folder: tried, with a small file in it, which goes again. `why`: the system's
// words where it can't be written; `left`: the bytes free there where that is under `need` (which a full disk is told by).
struct FolderTrouble {
    bool refused = false, nearly_full = false;
    std::string why;
    std::uintmax_t left = 0;
    explicit operator bool() const { return refused || nearly_full; }
};
FolderTrouble folder_trouble(const std::filesystem::path& folder, std::uintmax_t need);
// Lets go of it, for the program started again in its place (restart.cpp on Windows, where the
// new process starts before this one ends).
void unlock_user_folder();

}  // namespace qilin::host
