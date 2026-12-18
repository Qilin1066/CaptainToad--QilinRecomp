// The player's Captain Toad save from a Switch emulator, brought into this port's data folder.
//
// The game keeps one file, GameData.bin (up to 32 KiB), at the root of its save data, which it mounts as "save"
// (nn::fs::MountSaveData). Its header: the CRC-32 of the bytes from offset 4 to `size`, the save's version, and
// `size`. This port keeps that save data in `<data folder>/save` (runtime/src/hle_fs.cpp), the data folder being
// qilin/captaintoad, TOAD_SAVE_DIR or QILIN_SAVE_DIR (docs/runtime-interfaces.md, section 6).
//
// Emulators searched, on Windows, Linux and macOS: Citron, Eden, Yuzu, Suyu, Sudachi and Torzu (each
// `nand/user/save/0000000000000000/<user id>/<title id>/`, under their own folder or the NAND folder their
// qt-config.ini names), and Ryujinx and Ryubing (`bis/user/save/<save id>/0/`, the save id looked up in the
// emulator's save index, bis/system/save/8000000000000000/0/imkvdb.arc).
//
// Nothing here runs the game: the program asks at start, before the game mounts its save (at_startup), and the
// settings menu stages an import for the next start (the running game holds its save in memory and would write
// over one brought in under it).
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace nx::save {

inline constexpr uint64_t kTitleId = 0x01009BF0072D4000ull;
inline constexpr const char* kSaveFile = "GameData.bin";
inline constexpr uint64_t kMaxSaveSize = 0x8000;

// Where to look: the user's folders, from the environment (current()) or made up by a test.
struct Environment {
    enum class System { windows, macos, linux_like };
    System system = System::linux_like;
    std::filesystem::path appdata;     // Windows: %APPDATA%
    std::filesystem::path home;        // $HOME (Windows: %USERPROFILE%)
    std::filesystem::path xdg_data;    // $XDG_DATA_HOME, else ~/.local/share
    std::filesystem::path xdg_config;  // $XDG_CONFIG_HOME, else ~/.config
    static Environment current();
};

// One save found.
struct Found {
    std::string emulator;               // "Citron", "Ryujinx", ...
    std::string user;                   // the emulator's user id (yuzu family) or save id (Ryujinx)
    std::filesystem::path folder;       // the folder holding GameData.bin
    uint64_t size = 0;                  // GameData.bin's size in bytes
    std::filesystem::file_time_type modified{};
    bool valid = false;                 // the header's size and CRC-32 check out
    bool title_known = true;            // the emulator's own records say it's this game's (false: a Ryujinx save
                                        // found by its file alone, its index unreadable)
    std::string label() const;          // "Citron, user 8C18...C5E0, 2026-12-11 14:02"
};

// Saves of this game, best first: known to be this game's, valid, most recently written.
std::vector<Found> find_emulator_saves(const Environment& env);

// GameData.bin's header against its contents.
bool valid_save_file(const std::filesystem::path& file);
uint32_t crc32(const void* data, size_t size);

// <data>/save: the game's save data in this port.
std::filesystem::path save_folder(const std::filesystem::path& data);
bool has_save(const std::filesystem::path& data);

struct Result {
    bool ok = false;
    std::string message;                // what happened, for the log or the menu
    std::filesystem::path backup;       // where the save it replaced went (empty: there was none)
};

// Imports a complete copy through the save recovery protocol. An existing save is backed up to
// <data>/save-backup-<time> before publication. Only while the game isn't running.
Result import_save(const Found& from, const std::filesystem::path& data);

// For the settings menu ("Import save from emulator"): copies the save to <data>/save-import, which the next
// at_startup puts in place (with a backup). A second call replaces the first.
Result stage_import(const Found& from, const std::filesystem::path& data);
bool import_staged(const std::filesystem::path& data);
void cancel_staged(const std::filesystem::path& data);

// Which save to bring in: the index into `found`, or nothing; kNotAsked when no one could be asked (no message box
// on this system, a headless run without TOAD_IMPORT_SAVE), so the question waits for a start that can ask it.
inline constexpr size_t kNotAsked = size_t(-1);
using Chooser = std::function<std::optional<size_t>(const std::vector<Found>& found)>;

// TOAD_IMPORT_SAVE: "0", none; "1" (or "yes"), the first found; "<n>", the n-th (1-based); unset or not one of
// those, kNotAsked.
std::optional<size_t> choose_from_environment(const std::vector<Found>& found);

// At the program's start, before the game runs: puts a staged import in place; then, the first time this data
// folder is used with no save in it, searches the emulators and asks `choose` (once: <data>/save-import.txt
// records it was asked). TOAD_IMPORT_SAVE=0 skips the search. `message` says what was done, if anything.
Result at_startup(const std::filesystem::path& data, const Environment& env, const Chooser& choose);

}  // namespace nx::save
