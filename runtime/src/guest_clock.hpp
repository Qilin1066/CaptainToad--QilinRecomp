// The guest's tick counter in nanoseconds, from the host's steady clock less the time the game didn't run: the
// computer asleep (Windows' steady clock counts on through sleep) or the process stopped. The running game reads the
// counter many times a second, so where one read follows the last by more than kGap nothing ran in between, and the
// clock carries on from the last read. Without that the counter leapt by hours, and what times itself by it saw one
// enormous step. Shorter hold-ups stay in the clock, as they would on the console.
//
// Reads are lock-free but for one a millisecond, which notes how far the clock has come.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace nx {

class GuestClock {
public:
    static constexpr int64_t kNote = 1'000'000;     // 1 ms: how stale seen_ may be
    static constexpr int64_t kGap = 2'000'000'000;  // 2 s with no read: the host stopped

    // `host_ns`: the host's clock now, from its own start. (Read by the caller before the call: one read there and
    // handed over late is a little behind, never ahead.)
    int64_t read(int64_t host_ns) {
        const int64_t offset = offset_.load(std::memory_order_acquire);
        const int64_t guest_ns = host_ns - offset;
        const int64_t seen = seen_.load(std::memory_order_relaxed);
        if (guest_ns - seen < kNote && offset == offset_.load(std::memory_order_acquire)) return std::max(guest_ns, seen);
        const std::lock_guard l(lock_);
        return advance(host_ns);
    }

private:
    int64_t advance(int64_t host_ns) {
        const int64_t seen = seen_.load(std::memory_order_relaxed);
        int64_t guest_ns = std::max(host_ns - offset_.load(std::memory_order_relaxed), seen);
        if (guest_ns - seen >= kGap) {
            guest_ns = seen + 2 * kNote;
            offset_.store(host_ns - guest_ns, std::memory_order_release);
        }
        if (guest_ns > seen) seen_.store(guest_ns, std::memory_order_relaxed);
        return guest_ns;
    }

    std::atomic<int64_t> offset_{0};  // the host's reading less the guest's
    std::atomic<int64_t> seen_{0};    // the newest reading handed out, to within kNote
    std::mutex lock_;
};

}  // namespace nx
