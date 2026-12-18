#pragma once
// The process being run: the game's identity and where its files are. Filled by the boot (main.cpp) from the
// game folder's layout.txt (docs/runtime-interfaces.md, section 6) before anything of the guest runs.
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace nx {

// The console's mode, as nn::oe and apm answer it: the settings' (set_handheld, before the game boots), else
// TOAD_HANDHELD=1 for handheld, docked without it. set_handheld again while the game runs docks or undocks the
// console: the game gets OperationModeChanged and PerformanceModeChanged (hle_system.cpp).
void set_handheld(bool handheld);
bool handheld();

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
    std::map<uint64_t, std::string> aoc;  // add-on content title id -> its RomFS folder
    std::string data;                    // saves, settings, the log (qilin/captaintoad, TOAD_SAVE_DIR or QILIN_SAVE_DIR)
};

Process& process();

// Reads `<game>/layout.txt`. Lines `key = value`; relative values are relative to the game folder. Returns "" or
// what is wrong.
std::string read_layout(const std::string& game_dir, Process& out);

// The shader pack: beside the exefs (where build_shader_cache.py's README command and the launcher put it), else in
// the game folder (where the README says it goes, which is not the same folder when layout.txt names an exefs
// elsewhere). The first where there is one; beside the exefs when neither has it.
std::filesystem::path shader_pack_path(const Process& p);

}  // namespace nx
