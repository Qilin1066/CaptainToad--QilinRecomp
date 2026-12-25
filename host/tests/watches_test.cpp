// What decides something without a window or a device: a computer's sleep, frames that don't reach the window, the
// controllers Linux lists that the player may not open, a request to end.
#include "qilin/host/computer_sleep.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/host/short_memory.hpp"
#include "qilin/host/show_watch.hpp"
#include "qilin/host/writes_under_way.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

using Clock = std::chrono::steady_clock;
static long long ms_since(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

static void writes() {
    using std::chrono::milliseconds;
    check(qilin::host::settle_writes(), "nothing is being written");
    qilin::host::write_posted();
    auto start = Clock::now();
    check(!qilin::host::settle_writes(milliseconds(200)) && ms_since(start) >= 190 && ms_since(start) < 2000, "a write that never ends is waited for no longer than the limit");
    {
        const qilin::host::WriteRunning running;
        start = Clock::now();
        check(!qilin::host::settle_writes(milliseconds(5000)) && ms_since(start) < 2000, "the thread that crashed while it wrote doesn't wait for itself");
    }
    check(qilin::host::settle_writes(), "and nothing is left after it");
}

// Windows signing out: its messages, sent to this program's own hidden window and to nothing else.
static void session_end() {
    using std::chrono::milliseconds;
#if defined(_WIN32)
    const auto window_there = [] {
        for (int k = 0; k < 400 && !qilin::host::session_window(); ++k) Sleep(5);
        return static_cast<HWND>(qilin::host::session_window());
    };
    // Refused: the class's name is taken.
    WNDCLASSW taken{};
    taken.lpfnWndProc = DefWindowProcW;
    taken.hInstance = GetModuleHandleW(nullptr);
    taken.lpszClassName = L"QilinSessionEnd";
    check(RegisterClassW(&taken) != 0, "(the window's class is taken)");
    qilin::host::watch_session_end();
    qilin::host::quit_done();
    check(!qilin::host::session_window() && !qilin::host::quit_requested(), "a window that can't be made: the program goes on");
    UnregisterClassW(taken.lpszClassName, taken.hInstance);

    qilin::host::watch_session_end(milliseconds(300));
    HWND window = window_there();
    DWORD process = 0;
    const DWORD thread = window ? GetWindowThreadProcessId(window, &process) : 0;
    check(window && process == GetCurrentProcessId() && thread != GetCurrentThreadId(), "the hidden window is there, on a thread of its own");
    if (!window || process != GetCurrentProcessId()) return;
    check(!IsWindowVisible(window) && GetAncestor(window, GA_PARENT) == GetDesktopWindow(), "not shown, and top-level");
    check(SendMessageW(window, WM_QUERYENDSESSION, 0, 0) == TRUE && !qilin::host::quit_requested(), "asked whether the session may end: yes, and the game goes on");
    SendMessageW(window, WM_ENDSESSION, FALSE, 0);
    SendMessageW(window, WM_CLOSE, 0, 0);
    check(!qilin::host::quit_requested() && IsWindow(window), "a cancelled sign-out leaves the game running");
    auto start = Clock::now();
    SendMessageW(window, WM_ENDSESSION, TRUE, 0);
    const long long waited = ms_since(start);
    bool soon = false;
    check(qilin::host::quit_requested(&soon) && soon, "the session ends: the ordinary quit is asked for");
    check(waited >= 290 && waited < 2000, "a program that doesn't answer is waited for no longer than the limit");
    qilin::host::quit_done();
    check(!IsWindow(window) && !qilin::host::session_window(), "the window goes at the end");

    qilin::host::watch_session_end(milliseconds(20000));
    window = window_there();
    if (!window) return check(false, "a second window");
    start = Clock::now();
    std::atomic<long long> let_go{-1};
    std::thread system([&] {
        SendMessageW(window, WM_ENDSESSION, TRUE, 0);
        let_go = ms_since(start);
    });
    std::this_thread::sleep_for(milliseconds(300));
    check(let_go < 0, "the system is held while the game saves");
    const auto done = Clock::now();
    qilin::host::quit_done();
    check(ms_since(done) < 900, "the end doesn't wait for the window that waits for it");
    system.join();
    check(let_go >= 290 && let_go < 5000, "and let go once the saves are on the disk");
    qilin::host::quit_done();  // (twice: nothing)
#else
    qilin::host::watch_session_end(milliseconds(1));
    qilin::host::quit_done();
    check(!qilin::host::session_window() && !qilin::host::quit_requested(), "no such window outside Windows");
#endif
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
        PictureWatch w;
        const PictureWatch::Time t{std::chrono::hours(1)};
        uint64_t n = 0;
        std::string said;
        for (int s = 0; s < 9; ++s) said += w.look(t + std::chrono::seconds(s), n, false);
        check(said.empty(), "nine seconds without a picture aren't said");
        for (int s = 9; s < 30; ++s) said += w.look(t + std::chrono::seconds(s), n, false).empty() ? "" : "x";
        check(said == "x", "ten are, once");
        check(!w.look(t + 30s, ++n, false).empty() && w.look(t + 31s, ++n, false).empty(), "and that it draws again");
        for (int s = 31; s < 60; ++s) check(w.look(t + std::chrono::seconds(s), n, true).empty(), "a paused game isn't stuck");
        check(w.look(t + 3600s, n, false).empty() && w.look(t + 3601s, n, false).empty(), "nor is one after the computer slept");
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
        session_end();
        request_quit(true);
        bool soon = false;
        check(quit_requested(&soon) && soon, "a request to end, soon");
    }
    {
        FailingFor f;
        const FailingFor::Time t{std::chrono::hours(1)};
        check(f.failed(t) == 0s && f.failed(t + 1s) == 1s, "refused for a second");
        check(f.failed(t + 60s) == 0s, "a minute away from the game isn't a minute of refusals");
        f.worked();
        check(f.failed(t + 61s) == 0s, "one that worked starts it anew");
    }
    writes();
    {
        take_short();
        check(wait_for_memory(), "memory refused: tried again");
        check(take_short() && !take_short(), "... and told once");
    }
    return failures ? 1 : 0;
}
