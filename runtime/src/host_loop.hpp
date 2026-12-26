#pragma once
// The program's main thread with the host layer (TOAD_HAS_HOST): opens the window, attaches the renderer, hands the
// controllers to nn::hid, calls `prepare` (what can be done while the window and the graphics device are made) and `start` (which boots the game on a thread of its own), then polls the window and
// pumps the renderer until the player closes it, and ends the process.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace nx {

struct HostOptions {
    bool headless = false;            // no window (a picture of the given size, for tests)
    uint32_t width = 0, height = 0;   // 0: the Display's default
    std::string data;                 // the data folder (UTF-8): captaintoad.ini
    std::string timing;               // the renderer's timing destination or switch (UTF-8)
    std::filesystem::path screenshot_directory;
    std::vector<std::string> args;    // the command line after the program's name: the settings' overrides
    std::function<void()> prepare;    // once the settings are read, before the window opens
    std::function<void()> start;
};

[[noreturn]] void host_loop(const HostOptions& options);

}  // namespace nx
