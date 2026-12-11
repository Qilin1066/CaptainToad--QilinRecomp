#pragma once
// The process being run: the game's identity and where its files are. Filled by the boot (main.cpp) from the
// game folder's layout.txt (docs/runtime-interfaces.md, section 6) before anything of the guest runs.
#include <cstdint>
#include <map>
#include <string>

namespace nx {

// The console's mode, as nn::oe and apm answer it: the settings' (set_handheld, before the game boots), else
// TOAD_HANDHELD=1 for handheld, docked without it.
void set_handheld(bool handheld);
bool handheld();

struct Process {
    uint64_t program_id = 0x01009BF0072D4000ull;
    uint64_t system_resource_size = 0;  // main.npdm +0x14 (0 for this game)
    uint64_t main_stack_size = 0x100000;  // main.npdm +0x1C
    int main_priority = 44;               // main.npdm +0x0E
    std::string exefs, romfs;            // folders
    std::map<uint64_t, std::string> aoc;  // add-on content title id -> its RomFS folder
    std::string data;                    // saves, settings, the log (qilin/captaintoad or TOAD_SAVE_DIR)
};

Process& process();

// Reads `<game>/layout.txt`. Lines `key = value`; relative values are relative to the game folder. Returns "" or
// what is wrong.
std::string read_layout(const std::string& game_dir, Process& out);

}  // namespace nx
