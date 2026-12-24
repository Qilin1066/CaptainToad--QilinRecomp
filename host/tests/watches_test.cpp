// What decides something without a window or a device: a computer's sleep, frames that don't reach the window, the
// controllers Linux lists that the player may not open, a request to end.
#include "qilin/host/computer_sleep.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/host/short_memory.hpp"
#include "qilin/host/show_watch.hpp"

#include <chrono>
#include <cstdio>

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    using namespace qilin::host;
    using namespace std::chrono_literals;
    {
        SleepWatch w;
        check(!w.woke(90'000'000), "time slept before the game began isn't a sleep now");
        check(!w.woke(90'000'016) && !w.woke(90'000'000), "the clocks' own unevenness isn't one");
        check(w.woke(90'000'000 + 3'600'000), "an hour asleep");
        check(!w.woke(90'000'000 + 3'600'016), "told once");
        const int64_t now = slept_ms();
        check(slept_ms() - now < 1000, "the system's answer stands still while the computer is awake");
    }
    {
        ShowWatch w;
        const ShowWatch::Time t{std::chrono::hours(1)};
        check(w.missed(t, "x").empty() && w.missed(t + 2s, "x").empty(), "a short gap isn't said");
        check(!w.missed(t + 3s, "x").empty() && w.missed(t + 4s, "x").empty(), "three seconds without a frame: said once");
        check(w.remake(t + 5s) && !w.remake(t + 6s) && w.remake(t + 10s), "the swapchain made again after 2 s, then after longer");
        check(!w.shown(t + 11s).empty() && w.shown(t + 12s).empty(), "frames back: said once");
    }
    {
        const auto pads = listed_pads("I: Bus=0003 Vendor=045e\nN: Name=\"A Pad\"\nH: Handlers=event7 js0 \n"
                                      "B: KEY=7cdb000000000000 0 0 0 0\n\n"
                                      "I: Bus=0003 Vendor=046d\nN: Name=\"A Keyboard\"\nH: Handlers=sysrq kbd event3 js1\n"
                                      "B: KEY=1000000000007 ff9f207ac14057ff febeffdfffefffff fffffffffffffffe\n");
        check(pads.size() == 1 && pads[0].name == "A Pad" && pads[0].event == "event7", "Linux's list: the pad, not the keyboard");
    }
    {
        check(!quit_requested(), "nobody has asked to end");
        request_quit(true);
        bool soon = false;
        check(quit_requested(&soon) && soon, "a request to end, soon");
    }
    {
        take_short();
        check(wait_for_memory(), "memory refused: tried again");
        check(take_short() && !take_short(), "... and told once");
    }
    return failures ? 1 : 0;
}
