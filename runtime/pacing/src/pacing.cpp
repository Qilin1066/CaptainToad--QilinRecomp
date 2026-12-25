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
    // The schedules multiply a remainder below 6 * 10^10 * den (the Stepper's units) by num: num * den up to 10^8
    // keeps that in 64 bits. Every display rate in use is far below it (60000/1001, 143856/1000 is 17982/125).
    constexpr uint64_t max_product = 100'000'000;
    if ((r.den == 1 || r.num == 1) && uint64_t(r.num) * r.den <= max_product) return r;
    for (;;) {
        const uint32_t g = std::gcd(r.num, r.den);
        r.num /= g;
        r.den /= g;
        if (uint64_t(r.num) * r.den <= max_product) return r;
        r.num = std::max(1u, uint32_t((uint64_t(r.num) + 5) / 10));
        r.den = std::max(1u, uint32_t((uint64_t(r.den) + 5) / 10));
    }
}

// ---- Ticker ------------------------------------------------------------------------------------------------------

namespace {
uint64_t bounded_add(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }
uint64_t bounded_multiply(uint64_t a, uint64_t b) { return b && a > UINT64_MAX / b ? UINT64_MAX : a * b; }
}  // namespace

uint64_t Ticker::cycle() const { return bounded_multiply(units_, rate_.den); }

uint64_t Ticker::within_cycle(uint64_t ticks) const {
    const uint64_t scaled_ticks = ticks * rate_.den;  // ticks <= num and num * den <= 10^8
    if (!scaled_ticks) return 0;
    if (units_ <= UINT64_MAX / scaled_ticks) return units_ * scaled_ticks / rate_.num;
    const uint64_t whole = bounded_multiply(units_, scaled_ticks / rate_.num);
    const uint64_t fraction = scaled_ticks % rate_.num;
    const uint64_t remainder = units_ / rate_.num * fraction + (units_ % rate_.num) * fraction / rate_.num;
    return bounded_add(whole, remainder);
}

uint64_t Ticker::deadline() const {
    // The current index is already normalized, so it needs no whole-cycle division.
    return rate_.valid() && units_ ? bounded_add(origin_, within_cycle(index_)) : origin_;
}

uint64_t Ticker::at(uint64_t k) const {
    const uint64_t whole = bounded_multiply(k / rate_.num, cycle());
    return bounded_add(bounded_add(origin_, whole), within_cycle(k % rate_.num));
}

void Ticker::advance(uint64_t n) {
    if (!rate_.valid() || !units_) return;
    origin_ = bounded_add(origin_, bounded_multiply(n / rate_.num, cycle()));
    index_ += n % rate_.num;
    normalize();
}

void Ticker::set_rate(Rate r) {
    if (r == rate_) return;
    r = reduced(r);
    if (!r.valid() || r == rate_) return;
    if (started_) origin_ = deadline(), index_ = 0;
    rate_ = r;
}

uint64_t Ticker::first_at_or_after(uint64_t t) const {
    if (t <= origin_) return 0;
    const uint64_t d = t - origin_, c = cycle();
    const bool wide_cycle = units_ > UINT64_MAX / rate_.den;
    const uint64_t whole = wide_cycle ? 0 : bounded_multiply(d / c, rate_.num);
    const uint64_t r = wide_cycle ? d : d % c;
    if (!wide_cycle && r <= UINT64_MAX / rate_.num) {
        const uint64_t scaled = r * rate_.num;
        return bounded_add(whole, scaled / c + (scaled % c != 0));
    }
    uint64_t left = 0, right = rate_.num;
    while (left < right) {
        const uint64_t middle = left + (right - left) / 2;
        if (within_cycle(middle) < r) left = middle + 1;
        else right = middle;
    }
    return bounded_add(whole, left);
}

void Ticker::normalize() {
    if (index_ < rate_.num) return;
    origin_ = bounded_add(origin_, bounded_multiply(index_ / rate_.num, cycle()));
    index_ %= rate_.num;
}

uint64_t Ticker::skip_to(uint64_t t) {
    if (!rate_.valid() || !units_) return 0;
    const uint64_t k = first_at_or_after(t);
    if (k <= index_) return 0;
    if (k == UINT64_MAX && at(k) < t) {
        advance(UINT64_MAX);  // the exact number of missed deadlines cannot fit in the result
        return UINT64_MAX;
    }
    const uint64_t n = k - index_;
    index_ = k;
    normalize();
    return n;
}

uint64_t Ticker::snap(uint64_t t) {
    if (!rate_.valid() || !units_) return 0;
    if (t <= deadline()) return 0;
    const uint64_t k = first_at_or_after(t);  // > index_: the current deadline is before t
    const uint64_t before = k - 1;            // >= index_
    const uint64_t after = at(k);
    if (after < t) {
        advance(UINT64_MAX);
        return UINT64_MAX;
    }
    const uint64_t chosen = after - t < t - at(before) ? k : before;
    const uint64_t n = chosen - index_;
    index_ = chosen;
    normalize();
    return n;
}

// ---- PresentPacer ------------------------------------------------------------------------------------------------

uint64_t PresentPacer::present(uint64_t now, Rate rate, int interval) {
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
    uint64_t flip = ticker_.deadline();
    if (now > flip) {
        ticker_.start(now);
        flip = now;
    }
    ticker_.advance(uint64_t(std::max(1, interval)));
    return flip;
}

// ---- Stepper -----------------------------------------------------------------------------------------------------

Step Stepper::advance(uint64_t now_ns, const StepConfig& config) {
    const Rate grid = reduced(config.grid);
    const Rate fixed = grid.valid() ? grid : Rate{kUnlockedFps, 1};
    if (!started_) {
        started_ = true;
        fixed_time_ = config.fixed_time;
        accum_ = 0;
        wall_origin_ = now_ns;
        last_ = 0;
        grid_ = Ticker(config.fixed_time ? fixed : grid, kUnitsPerSecond);
        grid_.start(0);
        ticks_ = bounded_add(ticks_, 1);
        return {};  // the first frame steps once
    }

    if (fixed_time_ != config.fixed_time) {
        fixed_time_ = config.fixed_time;
        wall_origin_ = now_ns;
        last_ = 0;
        grid_ = Ticker(fixed_time_ ? fixed : grid, kUnitsPerSecond);
        grid_.start(0);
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
        const uint64_t now = bounded_multiply(now_ns > wall_origin_ ? now_ns - wall_origin_ : 0, 60);
        const uint64_t elapsed = now > last_ ? now - last_ : 0;
        if (elapsed > kHitchNs * 60) {
            // Loading, a breakpoint, a window dragged: one step, then on from here.
            add = kTickUnits;
            dropped_ = bounded_add(dropped_, elapsed - kTickUnits);
            wall_origin_ = now_ns;
            last_ = 0;
            if (grid.valid()) {
                grid_ = Ticker(grid, kUnitsPerSecond);
                grid_.start(0);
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
            add = w > last_ ? w - last_ : 0;
            last_ = std::max(w, last_);
        } else {
            // Resuming this cap later must anchor its grid at the latest measured frame.
            if (grid_.rate().valid()) grid_ = Ticker(grid, kUnitsPerSecond);
            add = elapsed;
            last_ = std::max(now, last_);
        }
    }

    const uint64_t speed = config.fast_forward ? kFastForward : 1;
    const uint64_t fraction = accum_ + add % kTickUnits * speed;
    const uint64_t pending = add / kTickUnits * speed + fraction / kTickUnits;
    accum_ = fraction % kTickUnits;
    const uint64_t max_ticks = uint64_t(config.fast_forward ? kMaxFastTicks : kMaxTicks);
    const uint64_t ticks = std::min(pending, max_ticks);
    dropped_ = bounded_add(dropped_, bounded_multiply(pending - ticks, kTickUnits));
    ticks_ = bounded_add(ticks_, ticks);
    return {int(ticks), float(double(accum_) / double(kTickUnits))};
}

// ---- CatchUp -----------------------------------------------------------------------------------------------------

int CatchUp::advance(uint64_t now, Rate grid) {
    const int64_t period = int64_t(grid.valid() ? grid.period_ns() : 0);
    const uint64_t elapsed = started_ && now > last_ ? now - last_ : 0;
    const bool first = !started_ || period <= 0 || elapsed > Stepper::kHitchNs;  // (a load or a breakpoint: on from here)
    started_ = true;
    last_ = now;
    if (first) {
        behind_ = 0;
        return 1;
    }
    behind_ += int64_t(elapsed) - period;
    // Half a hundredth of a step forgiven each frame: a display of 59.94 Hz takes one step a frame, as ever, and not
    // two at once every 17 seconds.
    if (behind_ > 0) behind_ -= std::min(behind_, period / 200);
    behind_ = std::max(behind_, -period);
    const int extra = int(std::min<int64_t>(std::max<int64_t>(behind_, 0) / period, kMaxSteps - 1));
    behind_ = std::min(behind_ - extra * period, period);  // (what three steps a frame can't catch up is let go)
    return 1 + extra;
}

// ---- Policies ----------------------------------------------------------------------------------------------------

namespace {

uint32_t cap_of(const Inputs& in) {
    if (in.frame_rate <= 0) return kGuestHz;
    return uint32_t(std::min(in.frame_rate, kUnlockedFps));
}

}  // namespace

bool stepping(const Inputs& in) {
    return (in.frame_rate > 0 && in.frame_rate != kGuestHz) || in.fast_forward;
}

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

uint64_t PresentPacer::schedule(uint64_t now, const Inputs& in) {
    if (!paced_presents(in)) {
        reset();
        return 0;
    }
    // guest_rate already accounts for the guest's present interval.
    return present(now, guest_rate(in));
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
    if (!ns) return;
    WaitTimer& t = wait_timer();
    if (t.handle) {
        LARGE_INTEGER due;
        due.QuadPart = -int64_t(ns / 100 + (ns % 100 != 0));  // relative, in 100 ns units
        if (SetWaitableTimer(t.handle, &due, 0, nullptr, nullptr, FALSE) &&
            WaitForSingleObject(t.handle, INFINITE) == WAIT_OBJECT_0) return;
    }
    const uint64_t ms = ns / 1'000'000 + (ns % 1'000'000 != 0);
    Sleep(DWORD(std::min<uint64_t>(ms, INFINITE - 1)));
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
    // Keep large waits representable on every host and recheck the clock after a coarse sleep.
    constexpr uint64_t kCoarseChunk = 60 * kSecondNs;
    while (now < deadline && deadline - now > kCoarseChunk) {
        coarse_sleep(kCoarseChunk);
        now = now_ns();
    }
    if (now >= deadline) return;
    if (!precise) {
        do {
            coarse_sleep(deadline - now);
            now = now_ns();
        } while (now < deadline);
        return;
    }
    [[maybe_unused]] const Urgent urgent;
    const uint64_t slack = coarse_slack_ns();
    while (now < deadline && deadline - now > slack) {
        coarse_sleep(deadline - now - slack);
        now = now_ns();
    }
    while (now < deadline) {
        spin_pause();
        now = now_ns();
    }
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
    return g_present.schedule(now_ns(), in);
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
