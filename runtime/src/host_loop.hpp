#pragma once
// The program's main thread with the host layer (TOAD_HAS_HOST): opens the window, attaches the renderer, hands the
// controllers to nn::hid, calls `start` (which boots the game on a thread of its own), then polls the window and
// pumps the renderer until the player closes it, and ends the process.
#include <cstdint>
#include <functional>

namespace nx {

struct HostOptions {
    bool headless = false;            // no window (a picture of the given size, for tests)
    uint32_t width = 0, height = 0;   // 0: the Display's default
    std::function<void()> start;
};

[[noreturn]] void host_loop(const HostOptions& options);

}  // namespace nx
