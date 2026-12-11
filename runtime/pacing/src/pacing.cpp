// Frame pacing (pacing.hpp): the schedules, the step arithmetic, the policies, and the runtime's shared state.
#include "nx/pacing/pacing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <numeric>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace nx::pacing {

// ---- Rate --------------------------------------------------------------------------------------------------------

Rate reduced(Rate r) {
    if (!r.valid()) return {0, 0};
    const uint32_t g = std::gcd(r.num, r.den);
    r.num /= g, r.den /= g;
    // The schedules multiply a remainder below 6 * 10^10 * den (the Stepper's units) by num: num * den up to 10^8
    // keeps that in 64 bits. Every display rate in use is far below it (60000/1001, 143856/1000 is 17982/125).
    while (uint64_t(r.num) * r.den > 100'000'000ull) {
        r.num = std::max<uint32_t>(1, (r.num + 5) / 10);
        r.den = std::max<uint32_t>(1, (r.den + 5) / 10);
    }
    return r;
}

// ---- Ticker ------------------------------------------------------------------------------------------------------

void Ticker::set_rate(Rate r) {
    r = reduced(r);
    if (!r.valid() || r == rate_) return;
    if (started_) origin_ = deadline(), index_ = 0;
    rate_ = r;
}

uint64_t Ticker::first_at_or_after(uint64_t t) const {
    if (t <= origin_) return 0;
    const uint64_t d = t - origin_, c = cycle();
    const uint64_t q = d / c, r = d % c;
    return q * rate_.num + (r * rate_.num + c - 1) / c;
}

void Ticker::normalize() {
    if (index_ < rate_.num) return;
    origin_ += index_ / rate_.num * cycle();
    index_ %= rate_.num;
}

uint64_t Ticker::skip_to(uint64_t t) {
    const uint64_t k = first_at_or_after(t);
    if (k <= index_) return 0;
    const uint64_t n = k - index_;
    index_ = k;
    normalize();
    return n;
}

uint64_t Ticker::snap(uint64_t t) {
    if (t <= deadline()) return 0;
    const uint64_t k = first_at_or_after(t);  // > index_: the current deadline is before t
    const uint64_t before = k - 1;            // >= index_
    const uint64_t chosen = at(k) - t < t - at(before) ? k : before;
    const uint64_t n = chosen - index_;
    index_ = chosen;
    normalize();
    return n;
}

// ---- PresentPacer ------------------------------------------------------------------------------------------------

uint64_t PresentPacer::present(uint64_t now, Rate rate, int interval) {
    rate = reduced(rate);
    if (!rate.valid()) {
        reset();
        return now;
    }
    if (!ticker_.started()) {
        ticker_ = Ticker(rate);
        ticker_.start(now);
    } else {
        ticker_.set_rate(rate);
    }
    // Late for its refresh: shown now, and the refreshes go on from it. (Waiting for the next one would halve the
    // frame rate of a host just short of the cap; what a frame shows comes from its steps, not from when it is.)
    if (now > ticker_.deadline()) ticker_.start(now);
    const uint64_t flip = ticker_.deadline();
    ticker_.advance(uint64_t(std::max(1, interval)));
    return flip;
}

// ---- Stepper -----------------------------------------------------------------------------------------------------

Step Stepper::advance(uint64_t now_ns, const StepConfig& config) {
    const Rate grid = reduced(config.grid);
    const Rate fixed = grid.valid() ? grid : Rate{kUnlockedFps, 1};
    const uint64_t now = now_ns * 60;  // units
    if (!started_) {
        started_ = true;
        accum_ = 0;
        last_ = now;
        grid_ = Ticker(config.fixed_time ? fixed : grid, kUnitsPerSecond);
        grid_.start(config.fixed_time ? 0 : now);
        ++ticks_;
        return {};  // the first frame steps once
    }

    uint64_t add = 0;  // game time this frame, in units
    if (config.fixed_time) {
        // A replay: one grid period a frame, and nothing from the clock.
        if (!grid_.started() || grid_.rate() != fixed) {
            grid_ = Ticker(fixed, kUnitsPerSecond);
            grid_.start(0);
        }
        const uint64_t before = grid_.deadline();
        grid_.advance();
        add = grid_.deadline() - before;
    } else {
        const uint64_t elapsed = now > last_ ? now - last_ : 0;
        if (elapsed > kHitchNs * 60) {
            // Loading, a breakpoint, a window dragged: one step, then on from here.
            add = kTickUnits;
            dropped_ += elapsed - kTickUnits;
            last_ = now;
            if (grid.valid()) {
                grid_ = Ticker(grid, kUnitsPerSecond);
                grid_.start(now);
            }
        } else if (grid.valid()) {
            // The frame's time is the grid's nearest to it: a frame paced at the rate covers exactly one period,
            // whatever the scheduler's jitter, and the grid is wall-clock time, so nothing drifts.
            if (!grid_.started() || grid_.rate() != grid) {
                grid_ = Ticker(grid, kUnitsPerSecond);
                grid_.start(last_);
            }
            grid_.snap(now);
            uint64_t w = grid_.deadline();
            const uint64_t off = w > now ? w - now : now - w;
            if (off > grid.period_ns() * 60 / 4 && now > last_) {
                // Frames off the grid's phase (a pacer that started again after a late frame, frames not paced at
                // the rate at all): the grid starts again at this frame, so snapping never flips between two
                // points.
                grid_.start(now);
                w = now;
            }
            add = w - last_;
            last_ = w;
        } else {
            add = elapsed;
            last_ = std::max(now, last_);
        }
    }

    if (config.fast_forward) add *= kFastForward;
    accum_ += add;
    const uint64_t max_ticks = uint64_t(config.fast_forward ? kMaxFastTicks : kMaxTicks);
    const uint64_t ticks = std::min(accum_ / kTickUnits, max_ticks);
    accum_ -= ticks * kTickUnits;
    if (accum_ >= kTickUnits) {  // behind by more than the cap: the whole steps are let go, the phase kept
        dropped_ += accum_ - accum_ % kTickUnits;
        accum_ %= kTickUnits;
    }
    ticks_ += ticks;
    return {int(ticks), float(double(accum_) / double(kTickUnits))};
}

// ---- Policies ----------------------------------------------------------------------------------------------------

namespace {

uint32_t cap_of(const Inputs& in) {
    if (in.frame_rate <= 0) return kGuestHz;
    return uint32_t(std::min(in.frame_rate, kUnlockedFps));
}

}  // namespace

bool stepping(const Inputs& in) { return in.frame_rate != kGuestHz || in.fast_forward; }

Rate guest_rate(const Inputs& in) {
    if (!stepping(in)) return reduced({uint32_t(kGuestHz), uint32_t(std::max(1, in.present_interval))});
    const uint32_t cap = cap_of(in);
    const Rate own{cap, 1};
    if (cap >= uint32_t(kUnlockedFps)) return own;
    const Rate display = reduced(in.display);
    if (!in.host_vsync || in.variable_refresh || !display.valid()) return own;
    const double hz = display.hz();
    // Above the display's refresh nothing more is shown: the display's rate.
    if (double(cap) > hz * 1.005) return display;
    for (uint32_t k = 1; k <= 8; ++k) {
        const double each = hz / double(k);
        if (std::fabs(each - double(cap)) <= double(cap) * 0.005) return reduced({display.num, display.den * k});
    }
    return own;
}

bool paced_presents(const Inputs& in) {
    if (stepping(in)) return cap_of(in) < uint32_t(kUnlockedFps);
    return in.present_interval > 0;
}

StepConfig step_config(const Inputs& in, bool fixed_time) {
    StepConfig c;
    c.fast_forward = in.fast_forward;
    c.fixed_time = fixed_time;
    c.grid = stepping(in) && cap_of(in) >= uint32_t(kUnlockedFps) && !fixed_time ? Rate{0, 0} : guest_rate(in);
    return c;
}

uint32_t frames_ahead(bool host_vsync, bool low_latency) { return !host_vsync || low_latency ? 1 : 2; }

// ---- The runtime's state -----------------------------------------------------------------------------------------

namespace {

std::mutex g_lock;
Inputs g_inputs;
std::atomic<bool> g_fixed_time{false};

std::mutex g_present_lock;
PresentPacer g_present;

}  // namespace

void set_frame_rate(int frame_rate, bool fast_forward) {
    std::lock_guard lk(g_lock);
    g_inputs.frame_rate = frame_rate;
    g_inputs.fast_forward = fast_forward;
}

void set_present_interval(int interval) {
    std::lock_guard lk(g_lock);
    g_inputs.present_interval = std::max(0, interval);
}

void set_display(Rate refresh, bool host_vsync, bool variable_refresh) {
    std::lock_guard lk(g_lock);
    g_inputs.display = refresh;
    g_inputs.host_vsync = host_vsync;
    g_inputs.variable_refresh = variable_refresh;
}

void set_fixed_time(bool on) { g_fixed_time.store(on, std::memory_order_relaxed); }
bool fixed_time() { return g_fixed_time.load(std::memory_order_relaxed); }

Inputs inputs() {
    std::lock_guard lk(g_lock);
    return g_inputs;
}

StepConfig step_config() { return step_config(inputs(), fixed_time()); }

uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

namespace {

// Sleeps about `ns` without overshooting by more than the platform's slack (returned by coarse_slack_ns()).
#if defined(_WIN32)
struct WaitTimer {
    HANDLE handle = nullptr;
    bool high_resolution = false;
    WaitTimer() {
        handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        high_resolution = handle != nullptr;
        if (!handle) handle = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    ~WaitTimer() {
        if (handle) CloseHandle(handle);
    }
    WaitTimer(const WaitTimer&) = delete;
    WaitTimer& operator=(const WaitTimer&) = delete;
};
WaitTimer& wait_timer() {
    thread_local WaitTimer t;
    return t;
}
uint64_t coarse_slack_ns() { return wait_timer().high_resolution ? 500'000 : 2'000'000; }
void coarse_sleep(uint64_t ns) {
    WaitTimer& t = wait_timer();
    if (t.handle) {
        LARGE_INTEGER due;
        due.QuadPart = -int64_t(ns / 100);  // relative, in 100 ns units
        if (SetWaitableTimer(t.handle, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(t.handle, INFINITE);
            return;
        }
    }
    Sleep(DWORD(ns / 1'000'000));
}
#else
uint64_t coarse_slack_ns() { return 500'000; }
void coarse_sleep(uint64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
#endif

// For the end of a precise sleep the thread's priority goes up (a waiting thread is handed the processor first when
// its timer fires, then keeps it against the host's other busy threads), and the last stretch spins without yielding:
// a yield hands the processor to any ready thread, and on a busy host it came back 10-20 ms late.
#if defined(_WIN32)
struct Urgent {
    HANDLE thread = GetCurrentThread();
    int was = GetThreadPriority(GetCurrentThread());
    bool raised = was != THREAD_PRIORITY_ERROR_RETURN && was < THREAD_PRIORITY_TIME_CRITICAL &&
                  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    Urgent() = default;
    ~Urgent() {
        if (raised) SetThreadPriority(thread, was);
    }
    Urgent(const Urgent&) = delete;
    Urgent& operator=(const Urgent&) = delete;
};
inline void spin_pause() { YieldProcessor(); }
#else
struct Urgent {};  // (raising needs privileges elsewhere; the spin alone)
inline void spin_pause() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}
#endif

void sleep_until_impl(uint64_t deadline, bool precise) {
    uint64_t now = now_ns();
    if (now >= deadline) return;
    if (!precise) {
        coarse_sleep(deadline - now);
        return;
    }
    [[maybe_unused]] const Urgent urgent;
    const uint64_t slack = coarse_slack_ns();
    if (deadline - now > slack) coarse_sleep(deadline - now - slack);
    while (now_ns() < deadline) spin_pause();
}

}  // namespace

void sleep_until(uint64_t deadline) { sleep_until_impl(deadline, true); }

namespace {
// run_vsync's signal, for unpaced presents to give.
std::atomic<void (*)(void*)> g_vsync_signal{nullptr};
std::atomic<void*> g_vsync_arg{nullptr};
}  // namespace

bool unpaced() {
    static const bool off = [] {
        const char* v = std::getenv("TOAD_PACING");
        return v && (std::string_view(v) == "off" || std::string_view(v) == "0");
    }();
    return off;
}

uint64_t schedule_present() {
    if (unpaced()) {
        if (const auto signal = g_vsync_signal.load(std::memory_order_acquire)) signal(g_vsync_arg.load(std::memory_order_relaxed));
        return 0;
    }
    const Inputs in = inputs();
    std::lock_guard lk(g_present_lock);
    if (!paced_presents(in)) {
        g_present.reset();
        return 0;
    }
    return g_present.present(now_ns(), guest_rate(in), stepping(in) ? 1 : in.present_interval);
}

void pace_present() {
    if (const uint64_t flip = schedule_present()) sleep_until(flip);
}

void run_vsync(void (*signal)(void*), void* arg) {
    g_vsync_arg.store(arg, std::memory_order_relaxed);
    g_vsync_signal.store(signal, std::memory_order_release);
    VsyncClock clock;
    clock.start(now_ns(), guest_rate(inputs()));
    for (;;) {
        const Rate rate = guest_rate(inputs());
        const uint64_t tick = clock.next(now_ns(), rate);
        // Above 250 Hz (unlocked's 1 ms) a tick's exact time matters less than the processor time spinning for it.
        sleep_until_impl(tick, rate.period_ns() >= 4'000'000);
        signal(arg);
    }
}

}  // namespace nx::pacing
