// What decides something without a window or a device: a computer's sleep, frames that don't reach the window, the
// controllers Linux lists that the player may not open, a request to end.
#include "qilin/host/computer_sleep.hpp"
#include "qilin/host/controller_history.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/motion_clock.hpp"
#include "qilin/host/press_latch.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/host/refresh_meter.hpp"
#include "qilin/host/short_memory.hpp"
#include "qilin/host/rumble.hpp"
#include "qilin/host/show_watch.hpp"
#include "qilin/host/start_again.hpp"
#include "qilin/host/twin_press.hpp"
#include "qilin/host/window_icon.hpp"
#include "qilin/host/window_place.hpp"
#include "qilin/host/writes_under_way.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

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
    check(!qilin::host::settle_writes(milliseconds(200)) && ms_since(start) >= 190 && ms_since(start) < 5000, "a write that never ends is waited for no longer than the limit");
    {
        const qilin::host::WriteRunning running;
        start = Clock::now();
        check(!qilin::host::settle_writes(milliseconds(20000)) && ms_since(start) < 10000, "the thread that crashed while it wrote doesn't wait for itself");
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
    check(waited >= 290 && waited < 10000, "a program that doesn't answer is waited for no longer than the limit");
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
    check(ms_since(done) < 10000, "the end doesn't wait for the window that waits for it");
    system.join();
    check(let_go >= 290 && let_go < 15000, "and let go once the saves are on the disk");
    qilin::host::quit_done();  // (twice: nothing)
#else
    qilin::host::watch_session_end(milliseconds(1));
    qilin::host::quit_done();
    check(!qilin::host::session_window() && !qilin::host::quit_requested(), "no such window outside Windows");
#endif
}

static void presses() {
    qilin::host::PressLatch taps;
    taps.sample(1, 100), taps.sample(0, 101), taps.sample(0, 180);
    check(taps.read(181) == 1 && taps.read(183) == 1, "a tap between two reads is still read, by all of a frame's reads");
    taps.sample(0, 185);
    check(taps.read(186) == 1, "not let go the moment one read it");
    taps.sample(0, 190);
    check(taps.read(191) == 0, "then let go");
    taps.sample(2, 200);
    check(taps.read(201) == 2, "a held button");
    taps.sample(2, 220), taps.sample(0, 230);
    check(taps.read(231) == 0, "a button held past a read is let go at once");
    taps.sample(4, 300), taps.sample(0, 301), taps.read(302), taps.sample(4, 303), taps.sample(0, 304), taps.sample(0, 311);
    check(taps.read(312) == 4, "a second tap is kept until its own read");
    taps.sample(8, 400), taps.clear();
    check(taps.read(401) == 0, "nothing is kept while the game gets no input");
}

static void window_places() {
    using namespace qilin::host;
    using State = WindowPlace::State;
    WindowPlace p;
    p.seen(State::elsewhere, 0, 0, 1920, 1080);
    check(!p.known, "a window that began in full screen has no place yet");
    p.seen(State::ordinary, -900, 40, 800, 450);
    p.seen(State::elsewhere, 0, 0, 1920, 1080);
    check(p.known && p.x == -900 && p.y == 40 && p.width == 800 && p.height == 450 && !p.maximized,
          "full screen and minimised keep the place from before");
    p.seen(State::maximized, 0, 0, 1920, 1040);
    p.seen(State::elsewhere, 0, 0, 1920, 1080);
    check(p.maximized && p.width == 800, "maximized is remembered, with the size to come back to");
    p.seen(State::ordinary, 10, 20, 640, 0);
    check(!p.maximized && p.width == 800 && p.x == -900, "a size of nothing isn't a size");
    const WindowSize small = window_fitting(1280, 720, 1000, 560), same = window_fitting(1280, 720, 2560, 1400);
    check(small.width >= 895 && small.width <= 896 && small.height >= 503 && small.height <= 504 && same.width == 1280 && same.height == 720 &&
              window_fitting(1280, 720, 0, 0).width == 1280 && window_fitting(4000, 200, 640, 480).height == 180,
          "a window fits its display, in its own shape, never too small to use");

    constexpr uint64_t s = 1'000'000'000;
    PointerRest pointer;
    check(!pointer.away(100 * s, 0, false), "no controller: the pointer stays");
    pointer.mouse_used(100 * s);
    check(!pointer.away(101 * s, 101 * s, false) && pointer.away(102 * s, 102 * s, false) && pointer.away(500 * s, 102 * s, false),
          "a controller played for two seconds: away, and it stays away");
    check(!pointer.away(501 * s, 501 * s, true) && pointer.away(502 * s, 501 * s, false), "there for the menu");
    pointer.mouse_used(503 * s);
    check(!pointer.away(503 * s, 502 * s, false) && !pointer.away(600 * s, 502 * s, false), "back as the mouse moves");
    ScreenRest screen;
    check(!screen.may(1000 * s, 0, false) && !screen.may(1001 * s, 0, true) && !screen.may(1060 * s, 0, true) && screen.may(1061 * s, 0, true),
          "a minute on pause: the screen may go dark");
    check(!screen.may(1062 * s, 1062 * s, true) && screen.may(1122 * s, 1062 * s, true) && !screen.may(1123 * s, 1062 * s, false) &&
              !screen.may(1124 * s, 1062 * s, true), "a button in the menu starts the minute again, and so does playing on");
}

static void left_alone() {
    qilin::host::ScreenRest screen;
    constexpr uint64_t minute = 60'000'000'000;
    check(!screen.may(29 * minute, 0, false) && screen.may(31 * minute, 0, false), "a game nobody touches for half an hour lets the computer rest");
    check(!screen.may(31 * minute, 30 * minute, false), "... until the next touch");
}

static void one_controller_twice() {
    using qilin::host::LastPress;
    constexpr uint64_t ms = 1'000'000;
    LastPress real, copy, friend_;
    real.sample(1, 1000 * ms), copy.sample(1, 1004 * ms);
    check(copy.same_as(real) && real.same_as(copy), "a press on both at once: the same controller");
    copy.sample(1, 1500 * ms), copy.sample(0, 1510 * ms);
    check(copy.same_as(real), "held or let go, it is still that press");
    friend_.sample(2, 1002 * ms);
    check(!friend_.same_as(real), "another button isn't");
    friend_.sample(0, 1100 * ms), friend_.sample(1, 1200 * ms);
    check(!friend_.same_as(real), "nor the same one later: a friend joins");
    check(!LastPress{}.same_as(LastPress{}), "nothing pressed is nobody's press");
    // At 30 frames a second the controllers are looked at every 33 ms: the copy's press is seen one look later.
    LastPress slow, slow_copy, late;
    for (LastPress* p : {&slow, &slow_copy, &late}) p->sample(0, 2000 * ms);
    slow.sample(1, 2033 * ms), slow_copy.sample(0, 2033 * ms), late.sample(0, 2033 * ms);
    slow.sample(1, 2066 * ms), slow_copy.sample(1, 2066 * ms), late.sample(0, 2066 * ms);
    slow.sample(1, 2100 * ms), slow_copy.sample(1, 2100 * ms), late.sample(1, 2100 * ms);
    check(slow_copy.same_as(slow) && slow.same_as(slow_copy), "a copy seen at the next look is the same controller");
    check(!late.same_as(slow), "two looks later it is somebody else");
    LastPress before, after;
    before.sample(0, 3000 * ms), after.sample(0, 3000 * ms), before.sample(1, 3010 * ms), after.sample(0, 3010 * ms);
    after.sample(1, 9000 * ms);
    check(!after.same_as(before), "nor is a press after the game stood still for seconds");
    check(!qilin::host::show_running_copy("watches_test: no window is called this"), "no other copy, nothing brought to the front");
}

static void motion_times() {
    constexpr uint64_t ms = 1'000'000;
    qilin::host::MotionClock c;
    check(c.advance(0, 0, true) == 1, "motion: a first reading has a time of its own");
    c = {};
    check(c.advance(100 * ms, 5 * ms, true) == 100 * ms && c.advance(130 * ms, 9 * ms, true) == 104 * ms,
          "motion: steps by the sensor's own time, whenever the events come");
    check(c.advance(134 * ms, 700 * ms, false) == 108 * ms, "motion: ... and by the events' between two sensors' clocks");
    check(c.advance(138 * ms, 9000 * ms, false) == 112 * ms && c.advance(142 * ms, 3 * ms, false) == 116 * ms,
          "motion: a sensor's time that jumps doesn't count");
    check(c.advance(100 * ms, 0, true) == 116 * ms && c.advance(150 * ms, 0, true) == 124 * ms, "motion: never back, nothing twice");
}

static void rumbling() {
    qilin::host::RumbleOutput out;
    std::vector<uint32_t> sent;
    bool works = true;
    const auto at = [&](uint64_t now, uint16_t low, uint16_t high) {
        out.update(now, low, high, [&](uint16_t l, uint16_t h) {
            sent.push_back(uint32_t(l) << 16 | h);
            return works;
        });
    };
    at(0, 0, 0);
    check(sent.empty(), "rumble: nothing to stop at first");
    at(10, 5, 6), at(20, 5, 6), at(109, 5, 6);
    check(sent.size() == 1 && sent[0] == 0x50006, "rumble: the same again isn't sent again");
    at(110, 5, 6);
    check(sent.size() == 2, "rumble: held, it is renewed before it would end");
    at(111, 9, 6), at(112, 0, 0), at(5000, 0, 0);
    check(sent.size() == 4 && sent[3] == 0, "rumble: a change at once, a stop once");
    works = false;
    at(6000, 1, 1), at(6050, 1, 1);
    check(sent.size() == 5, "rumble: a controller that refuses is asked again after a while");
    at(6051, 0, 0), at(6060, 0, 0);
    works = true;
    at(6071, 0, 0), at(6072, 0, 0);
    check(sent.size() == 7 && sent.back() == 0, "rumble: a stop it refused is sent until it takes it");
}

static void remembered_controllers() {
    namespace fs = std::filesystem;
    using namespace qilin::host;
    const fs::path folder = fs::temp_directory_path() / ("qilin_watches_test_" + std::to_string(std::random_device{}())) / fs::path(u8"\u00e9\u5b57");
    std::error_code ec;
    fs::remove_all(folder.parent_path(), ec);
    check(load_controller_paths(folder).empty() && load_controller_paths({}).empty(), "controllers: no folder, none remembered");
    const std::string port1 = controller_path_fingerprint("usb-1"), port2 = controller_path_fingerprint("usb-2");
    check(remember_controller_path(folder, "g:0001", port1) && remember_controller_path(folder, "g:0002", port2) &&
              remember_controller_path(folder, "g:0001", port2),
          "controllers: remembered in a folder with another alphabet's name");
    check(!remember_controller_path(folder, "../up", port1) && !remember_controller_path(folder, "g", "short"), "controllers: a bad key isn't written");
    const fs::path fresh = folder / ".pending-1", old = folder / ".pending-2";
    std::ofstream(fresh) << "x", std::ofstream(old) << "x";
    std::ofstream(folder / "0123456789abcdef.txt") << "g:0003\n" << port1 << "\n";  // (not that key's name)
    fs::last_write_time(old, fs::file_time_type::clock::now() - std::chrono::hours(72), ec);
    const ControllerPaths paths = load_controller_paths(folder);
    check(paths.size() == 2 && paths.at("g:0001") == port2 && paths.at("g:0002") == port2, "controllers: the last port of each, and no stranger");
    check(fs::exists(fresh, ec) && !fs::exists(old, ec), "controllers: a file cut short days ago is cleared away");
    fs::remove_all(folder.parent_path(), ec);
}

int main() {
    presses();
    window_places();
    left_alone();
    one_controller_twice();
    motion_times();
    rumbling();
    remembered_controllers();
    {
        const auto icon = qilin::host::window_icon(64);
        const auto at = [&](int x, int y, int c) { return int(icon[size_t(y * 64 + x) * 4 + size_t(c)]); };
        check(icon.size() == 64 * 64 * 4 && at(0, 0, 3) == 0 && at(32, 5, 3) == 255 && at(32, 5, 2) > 180 && at(32, 5, 0) < 80 &&
                  at(30, 32, 0) > 230 && qilin::host::window_icon(0).empty(), "the window's icon: a light mark on blue, clear corners");
    }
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
        // The display's refresh by the pictures' times: told up to 2 ms late, one in fifty 5 ms.
        uint32_t dice = 11;
        const auto late = [&] {
            dice = dice * 1'664'525 + 1'013'904'223;
            return double(dice >> 16) / 65536 * ((dice >> 8) % 50 ? 2e6 : 5e6);
        };
        const auto watch = [&](RefreshMeter& m, double hz, double game, int seconds, double from) {
            double shown = -1;
            for (double t = 0; t < seconds; t += 1 / game) {
                const double at = std::ceil(t * hz + 1e-6);  // the refresh it is shown at
                if (at > shown) m.shown(int64_t(from + at / hz * 1e9 + late()));
                shown = at;
            }
        };
        const auto alike = [](double a, double b) { return std::fabs(a / b - 1) < 60e-6; };
        for (const double hz : {59.94006, 60.05, 60.3, 60.0}) {
            RefreshMeter m;
            m.display(1, {60, 1});
            watch(m, hz, 60, 5, 1e12);
            check(m.rate() == DisplayRefresh{60, 1}, "the system's word for the first seconds");
            watch(m, hz, 60, 60, 2e12);
            check(alike(m.rate().hz(), hz), "the refresh measured, whatever the system calls it");
        }
        RefreshMeter m;
        m.display(1, {240, 1});
        watch(m, 239.76, 60, 60, 1e12);
        check(alike(m.rate().hz(), 239.76), "... and at 240, a picture every fourth refresh");
        m.display(2, {240, 1});
        check(m.rate() == DisplayRefresh{240, 1}, "another display: from the start");
        // One that follows the game: an uneven one gives no rate, an even one the rate it is given.
        RefreshMeter follows;
        follows.display(1, {60, 1});
        double t = 1e12;
        for (int k = 0; k < 6000; ++k) t += 1e9 / 60 + double(k / 300 % 2 ? 60'000 : -60'000), follows.shown(int64_t(t + late()));
        check(follows.rate() == DisplayRefresh{60, 1}, "a display that follows the game unevenly has no rate");
    }
    {
        take_short();
        check(wait_for_memory(), "memory refused: tried again");
        check(take_short() && !take_short(), "... and told once");
    }
    // A window that offers no pixel format for a moment, as the device is made anew after the driver changed.
    check(ask_format_again(false, 2, {}) && !ask_format_again(false, 3, {}), "no pixel format at the start: three times");
    check(ask_format_again(true, 600, std::chrono::seconds(9)), "drawn in before: asked for ten seconds");
    check(!ask_format_again(true, 600, std::chrono::seconds(10)), "... and no longer");
    return failures ? 1 : 0;
}
