#pragma once
// The process being run: the game's identity and where its files are. Filled by the boot (main.cpp) from the
// game folder's layout.txt (docs/runtime-interfaces.md, section 6) before anything of the guest runs.
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace nx {

inline constexpr uint64_t kAocTitleBase = 0x01009BF0072D5000ull;
inline constexpr uint32_t kAocIndexLimit = 0x1000;
inline constexpr bool valid_aoc_title(uint64_t id) { return id > kAocTitleBase && id - kAocTitleBase < kAocIndexLimit; }

// The console's mode, as nn::oe and apm answer it: the settings' (set_handheld, before the game boots), else
// TOAD_HANDHELD=1 for handheld, docked without it. set_handheld again while the game runs docks or undocks the
// console: the game gets OperationModeChanged and PerformanceModeChanged (hle_system.cpp).
void set_handheld(bool handheld);
bool handheld();

// Whether the game may enter its VR mode (goggles: a picture for each eye), as a parent allows it on the console; and
// whether it is in it now.
void set_vr_allowed(bool allowed);
bool vr_mode();

// The console's language, a Switch language code ("en-US", "en-GB", "fr", ...), as nn::settings and nn::oe answer it
// (svc_settings.cpp): set_language's (a locale name, mapped to the closest; "auto" or empty: none), else
// TOAD_LANGUAGE, else the host's locale. The region follows from it.
void set_language(const std::string& code);
std::string language();

struct Process {
    uint64_t program_id = 0x01009BF0072D4000ull;
    uint64_t system_resource_size = 0;  // main.npdm +0x14 (0 for this game)
    uint64_t main_stack_size = 0x100000;  // main.npdm +0x1C
    int main_priority = 44;               // main.npdm +0x0E
    std::string game;                    // the --game folder (layout.txt's)
    std::string exefs, romfs;            // folders
    std::string shaders;                 // optional shader pack named in layout.txt
    std::map<uint64_t, std::string> aoc;  // add-on content title id -> its RomFS folder
    std::string data;                    // saves, settings, the log (qilin/captaintoad, TOAD_SAVE_DIR or QILIN_SAVE_DIR)
    int player = 0;                      // whose save this run plays (--player, TOAD_PLAYER); 0: the one chosen last
};

Process& process();
int fs_player();  // whose save this run plays (hle_fs.cpp): `player`, or the one chosen last

// Reads `<game>/layout.txt`. Lines `key = value`; relative values are relative to the game folder. Returns "" or
// what is wrong. A failed read leaves out unchanged. A successful read replaces the layout fields and leaves the
// other process fields intact.
std::string read_layout(const std::string& game_dir, Process& out);

// What a RomFS folder lacks that the game can't start without (a copy or an extraction broken off); empty: nothing.
std::string romfs_problem(const std::string& romfs);

// On iOS the player copies one game folder with an ExeFS into the app's Documents.
std::filesystem::path find_game_in_documents(const std::filesystem::path& documents, std::string& problem);

// An explicit shader pack path takes precedence. Otherwise look beside ExeFS, then in the game folder.
std::filesystem::path shader_pack_path(const Process& p);

}  // namespace nx
