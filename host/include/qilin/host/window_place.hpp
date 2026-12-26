// Where the window goes and what it is left at, and when its mouse pointer and its screen may rest: the display's
// decisions that need no window to be made (or tested).
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace qilin::host {

// The window's place and size to come back to: as it last stood on the desktop as an ordinary window. In full screen,
// minimised or maximized it keeps what it had before, so a game that is ended there starts where it was left.
struct WindowPlace {
    int x = 0, y = 0;
    uint32_t width = 0, height = 0;
    bool maximized = false;
    bool known = false;

    enum class State { ordinary, maximized, elsewhere };  // elsewhere: full screen, minimised or hidden
    void seen(State state, int at_x, int at_y, int w, int h) {
        if (state == State::elsewhere) return;
        maximized = state == State::maximized;
        if (maximized || w <= 0 || h <= 0) return;
        x = at_x, y = at_y, width = uint32_t(w), height = uint32_t(h), known = true;
    }
};

// A window's size on a display with `free_w` x `free_h` to give: as asked for, or its shape kept in nine tenths of that.
struct WindowSize {
    uint32_t width, height;
};
inline WindowSize window_fitting(uint32_t width, uint32_t height, int free_w, int free_h) {
    if (free_w <= 0 || free_h <= 0 || !width || !height) return {width, height};
    const double fit = std::min({1.0, 0.9 * free_w / double(width), 0.9 * free_h / double(height)});
    return {uint32_t(std::max(320.0, std::floor(width * fit))), uint32_t(std::max(180.0, std::floor(height * fit)))};
}

// The mouse pointer stands in the picture while the game is played with a controller: away once the mouse has lain
// still for two seconds of that, and back at its first move. Times in nanoseconds; 0: never.
class PointerRest {
public:
    static constexpr uint64_t kStill = 2'000'000'000;
    void mouse_used(uint64_t now) { mouse_ = now, away_ = false; }
    // `controller`: when one was last used.
    bool away(uint64_t now, uint64_t controller, bool needed) {
        if (needed) return away_ = false;
        if (!away_) away_ = controller > mouse_ && now - std::min(now, mouse_) >= kStill;
        return away_;
    }

private:
    uint64_t mouse_ = 0;
    bool away_ = false;
};

// Whether the screen may go dark, and the computer to sleep, by its own settings: not while the game is played or shown;
// once it has stood paused or out of sight for a minute without a touch of any control, as over any other program (a game
// left on pause overnight kept the screen lit until the battery was empty), and where nobody has touched one for half
// an hour, longer than any of its films.
class ScreenRest {
public:
    static constexpr uint64_t kUntouched = 60'000'000'000, kLeft = 30 * kUntouched;
    bool may(uint64_t now, uint64_t last_input, bool paused) {
        if (!paused) {
            paused_ = false;
            return now > last_input && now - last_input >= kLeft;
        }
        if (!paused_) paused_ = true, since_ = now;
        const uint64_t from = std::max(since_, last_input);
        return now > from && now - from >= kUntouched;
    }

private:
    uint64_t since_ = 0;
    bool paused_ = false;
};

}  // namespace qilin::host
