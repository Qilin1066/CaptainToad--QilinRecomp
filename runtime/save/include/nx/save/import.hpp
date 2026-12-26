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

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace nx::save {

inline constexpr uint64_t kTitleId = 0x01009BF0072D4000ull;
inline constexpr const char* kSaveFile = "GameData.bin";
// The game's buffer of 0x8000 bytes and the header it puts before it (al::SaveDataDirector adds the 12 bytes itself):
// every save the game writes is exactly this long, and declares all of it.
inline constexpr uint32_t kSaveHeaderSize = 12;
inline constexpr uint64_t kMaxSaveSize = 0x8000 + kSaveHeaderSize;

enum class SaveIssue { none, missing, not_file, unreadable, too_large, short_header, invalid_size, truncated, checksum };
std::string_view save_issue_code(SaveIssue issue);
std::string_view save_issue_text(SaveIssue issue);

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
    std::string emulator;               // source label, such as "Citron" or "Local backup"
    std::string user;                   // the emulator's user id (yuzu family) or save id (Ryujinx)
    std::filesystem::path folder;       // the folder holding GameData.bin
    uint64_t size = 0;                  // GameData.bin's size in bytes
    std::filesystem::file_time_type modified{};
    bool valid = false;                 // the header's size and CRC-32 check out
    bool title_known = true;            // the emulator's own records say it's this game's (false: a Ryujinx save
                                        // found by its file alone, its index unreadable)
    std::string backup_label{};         // optional name of a local backup
    SaveIssue issue = SaveIssue::none;
    // "Citron, user 8C18...C5E0, 2026-12-11 14:02"; `say` puts its words into another language (null: English).
    std::string label(const char* (*say)(const char* text) = nullptr) const;
};

// Saves of this game, best first: known to be this game's, valid, most recently written.
std::vector<Found> find_emulator_saves(const Environment& env);

// GameData.bin's header against its contents.
struct SaveInfo {
    uint32_t version = 0;
    size_t data_size = 0, stored_size = 0;
};

struct SaveFileCheck {
    SaveIssue issue = SaveIssue::none;
    std::optional<SaveInfo> header;
    std::optional<uintmax_t> stored_size;
    bool ok() const { return issue == SaveIssue::none; }
};

SaveFileCheck check_save_file(const std::filesystem::path& file);
std::optional<SaveInfo> inspect_save_file(const std::filesystem::path& file);
bool valid_save_file(const std::filesystem::path& file);
uint32_t crc32(const void* data, size_t size);

struct SaveComparison {
    enum class Result { same_file_bytes, same_data, different_data, bad_left, bad_right };
    Result result;
    size_t first_difference = 0;
    SaveInfo left{}, right{};
    size_t changed_bytes = 0, header_changes = 0, changed_ranges = 0;
    struct Range { size_t offset, length; };
    std::vector<Range> ranges{};
    SaveFileCheck invalid_file{};
};

SaveComparison compare_save_files(const std::filesystem::path& left, const std::filesystem::path& right,
                                  size_t range_limit = 0);

// <data>/save: the game's save data in this port.
std::filesystem::path save_folder(const std::filesystem::path& data);
bool has_save(const std::filesystem::path& data);

struct Result {
    bool ok = false;
    std::string message;                // what happened, for the log or the menu
    std::filesystem::path backup;       // where the save it replaced went (empty: there was none)
};

// Make another copy of the committed save while the game is closed.
Result backup_current_save(const std::filesystem::path& data, std::string_view label = {});
// The same while the game runs: the committed save alone, its working copy left as it is. The caller keeps the game
// from committing meanwhile (runtime/src's fs_backup_save).
Result backup_save_in_use(const std::filesystem::path& data, std::string_view label = {});
// At a start, before the game runs: a copy of the committed save, where it isn't the newest backup's already, as a
// local backup labelled "auto" the import menu offers. The newest `keep` of those stay, and the last one of each of the
// `older_days` days of play before them; other backups are never
// removed. Nothing to do (no save yet, or no change) is ok, with no message.
inline constexpr size_t kStartBackups = 10;
Result keep_start_backup(const std::filesystem::path& data, size_t keep = kStartBackups, size_t older_days = 7);
// Copy the validated committed save to a new file. The caller holds the data folder lock.
Result export_current_save(const std::filesystem::path& data, const std::filesystem::path& destination);
std::vector<std::filesystem::path> list_save_backups(const std::filesystem::path& data, std::error_code& error);
std::vector<Found> find_save_backups(const std::filesystem::path& data, std::error_code& error);

// When the save in the data folder was last written ("2026-12-11 14:02", the computer's time); empty: there is none.
std::string current_save_time(const std::filesystem::path& data);

// Imports a complete copy through the save recovery protocol. An existing save is backed up to
// <data>/save-backup-<time> before publication. Only while the game isn't running.
Result import_save(const Found& from, const std::filesystem::path& data);

// For the settings menu ("Import save from emulator"): copies the save to <data>/save-import, which the next
// at_startup puts in place (with a backup). A second call replaces the first.
Result stage_import(const Found& from, const std::filesystem::path& data);
// Queue a single, explicitly selected save. The size cap also bounds reads from native document providers.
inline constexpr size_t kSaveReadLimit = size_t{1} << 20;
Result stage_save_file(const std::filesystem::path& file, const std::filesystem::path& data);
Result stage_save_contents(std::string_view bytes, std::string_view label, const std::filesystem::path& data);
enum class ImportQueue { empty, ready, incomplete };
enum class ImportEntry { missing, directory, redirected, obstructed, unreadable };
struct ImportCandidate {
    std::filesystem::path folder;
    ImportEntry entry = ImportEntry::missing;
    std::optional<SaveFileCheck> save;
};
struct ImportQueueInfo {
    ImportQueue state = ImportQueue::empty;
    std::filesystem::path selected;
    std::array<ImportCandidate, 3> candidates;  // queued, previous, incoming
};
ImportQueueInfo inspect_import_queue(const std::filesystem::path& data);
ImportQueue import_queue(const std::filesystem::path& data);
bool import_staged(const std::filesystem::path& data);
bool cancel_staged(const std::filesystem::path& data, std::string& error);
void cancel_staged(const std::filesystem::path& data);

// Which save to bring in: the index into `found`, or nothing; kNotAsked when no one could be asked (no message box
// on this system, a headless run without TOAD_IMPORT_SAVE), so the question waits for a start that can ask it.
inline constexpr size_t kNotAsked = size_t(-1);
using Chooser = std::function<std::optional<size_t>(const std::vector<Found>& found)>;

// TOAD_IMPORT_SAVE: "0", none; "1" (or "yes"), the first found; "<n>", the n-th (1-based); unset or not one of
// those, kNotAsked.
std::optional<size_t> choose_from_environment(const std::vector<Found>& found);

// At the program's start, before the game runs: puts a staged import in place; or, with a save that is damaged, the
// newest backup that isn't (the damaged one becomes a backup); then, the first time this data
// folder is used with no save in it, searches the emulators and asks `choose` (once: <data>/save-import.txt
// records it was asked). TOAD_IMPORT_SAVE=0 skips the search. `message` says what was done, if anything.
Result at_startup(const std::filesystem::path& data, const Environment& env, const Chooser& choose);

}  // namespace nx::save
