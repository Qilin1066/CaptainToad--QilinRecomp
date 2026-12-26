#pragma once
// Presses kept until they have been read. The host samples the controllers at its own pace and the game reads them at
// its own: a tap that was down and up again between two of the game's reads (a slow moment, a step of a mouse wheel)
// was never seen. A new press now stays held until the game has read it; one still held is as it is.
#include <cstdint>

namespace qilin::host {

class PressLatch {
public:
    // The buttons as they are now, `now` a steady clock's milliseconds.
    void sample(uint32_t held, uint64_t now) {
        // (Several reads of one moment, a frame's, all see it: let go a little after the first.)
        if (read_ && now - read_at_ >= kKeep) kept_ = 0, read_ = false;
        const uint32_t pressed = held & ~held_;
        if (pressed) read_ = false;
        kept_ |= pressed;
        held_ = held;
    }
    // What the game reads.
    uint32_t read(uint64_t now) {
        if (kept_ && !read_) read_ = true, read_at_ = now;
        return held_ | kept_;
    }
    // No input now: what was kept is dropped.
    void clear() { *this = {}; }

private:
    static constexpr uint64_t kKeep = 8;
    uint32_t held_ = 0, kept_ = 0;
    uint64_t read_at_ = 0;
    bool read_ = false;
};

}  // namespace qilin::host
