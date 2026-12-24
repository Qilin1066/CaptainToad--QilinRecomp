// The guest's tick counter over a computer's sleep (guest_clock.hpp).
#include "guest_clock.hpp"

#include <cstdio>
#include <thread>
#include <vector>

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    constexpr int64_t ms = 1'000'000, s = 1000 * ms;
    {
        nx::GuestClock c;
        check(c.read(0) == 0 && c.read(5 * ms) == 5 * ms && c.read(500 * ms) == 500 * ms, "running: the host's time");
        check(c.read(2400 * ms) == 2400 * ms, "a hold-up shorter than two seconds stays in the clock");
        const int64_t after = c.read(3600 * s);
        check(after > 2400 * ms && after < 2500 * ms, "an hour asleep is left out");
        check(c.read(3600 * s + 40 * ms) == after + 40 * ms, "and the clock goes on from there");
        check(c.read(3600 * s + 39 * ms) >= after + 39 * ms, "a read a little late doesn't undo it");
        check(c.read(3600 * s + 10 * ms) >= after + 38 * ms, "the clock doesn't go back");
    }
    {
        nx::GuestClock c;
        bool monotonic = true;
        std::vector<std::thread> threads;
        std::mutex lock;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&] {
                int64_t last = 0;
                bool good = true;
                for (int64_t at = 0; at < 20000; ++at) {
                    const int64_t now = c.read(at * 100'000);
                    good = good && now + nx::GuestClock::kNote >= last;
                    last = now;
                }
                const std::lock_guard l(lock);
                monotonic = monotonic && good;
            });
        for (auto& t : threads) t.join();
        check(monotonic, "four threads reading together");
    }
    return failures ? 1 : 0;
}
