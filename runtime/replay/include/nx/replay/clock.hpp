// The guest's clocks under a replay (docs/testing.md): the same readings every run, whatever the host's speed.
//
// The system tick (nn::os::GetSystemTick, CNTPCT_EL0, 19.2 MHz) starts at 0 and moves on kReadTicks at each
// reading (a loop timing itself by it ends), and at each present at least to the frame's own time, a 60th of a
// second a frame. Wall-clock time (nn::time) is a fixed date, 1 January 2026 00:00 UTC, plus the tick. While every
// guest thread waits on time (a sleep, a timeout, the vsync), the core's scheduler moves it on to the first of them.
#pragma once

#include <atomic>
#include <cstdint>

namespace nx::replay {

class Clock {
public:
    static constexpr uint64_t kHz = 19'200'000;
    static constexpr uint64_t kTicksPerFrame = kHz / 60;  // 320,000
    static constexpr uint64_t kReadTicks = 10;            // about half a microsecond a reading
    static constexpr int64_t kEpoch = 1'767'225'600;      // 2026-01-01T00:00:00Z, in POSIX seconds

    uint64_t tick() { return advance_by(ticks_, kReadTicks); }
    uint64_t peek() const { return ticks_.load(std::memory_order_relaxed); }
    // The game presented: the clock is at least at the new frame's time.
    void next_frame();
    // On to `tick` if the clock is behind it.
    void advance_to(uint64_t tick) {
        uint64_t now = ticks_.load(std::memory_order_relaxed);
        while (now < tick && !ticks_.compare_exchange_weak(now, tick, std::memory_order_relaxed)) {
        }
    }
    uint64_t frame() const { return frame_.load(std::memory_order_relaxed); }
    int64_t posix_seconds() const { return kEpoch + int64_t(peek() / kHz); }
    void reset() { ticks_ = 0, frame_ = 0; }

private:
    static uint64_t advance_by(std::atomic<uint64_t>& counter, uint64_t amount) {
        uint64_t current = counter.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t next = amount <= UINT64_MAX - current ? current + amount : UINT64_MAX;
            if (counter.compare_exchange_weak(current, next, std::memory_order_relaxed)) return next;
        }
    }
    std::atomic<uint64_t> ticks_{0};
    std::atomic<uint64_t> frame_{0};
};

}  // namespace nx::replay
