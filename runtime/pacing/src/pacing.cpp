// Frame pacing (pacing.hpp): the schedules, the step arithmetic, the policies, and the runtime's shared state.
#include "nx/pacing/pacing.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <numeric>
#include <string_view>
#include <thread>
#include <utility>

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

namespace {
constexpr uint64_t kMaxRateProduct = 100'000'000;
// The products used to find a position within the cycle fit when units * num * den fits.
constexpr uint64_t kMaxUnitsWithoutOverflow = UINT64_MAX / kMaxRateProduct;
}  // namespace

Rate reduced(Rate r) {
    if (!r.valid()) return {0, 0};
    // The schedules multiply a remainder below 6 * 10^10 * den (the Stepper's units) by num: num * den up to 10^8
    // keeps that in 64 bits. Every display rate in use is far below it (60000/1001, 143856/1000 is 17982/125).
    if ((r.den == 1 || r.num == 1) && uint64_t(r.num) * r.den <= kMaxRateProduct) return r;
    for (;;) {
        const uint32_t g = std::gcd(r.num, r.den);
        r.num /= g;
        r.den /= g;
        if (uint64_t(r.num) * r.den <= kMaxRateProduct) return r;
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
    const uint64_t left_in_cycle = rate_.num - index_;
    if (n < left_in_cycle) {
        index_ += n;
        return;
    }
    n -= left_in_cycle;
    if (n < rate_.num) {
        origin_ = bounded_add(origin_, cycle());
        index_ = n;
        return;
    }
    origin_ = bounded_add(origin_, bounded_multiply(1 + n / rate_.num, cycle()));
    index_ = n % rate_.num;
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
    const uint64_t d = t - origin_;
    const bool products_fit = units_ <= kMaxUnitsWithoutOverflow;
    const bool wide_cycle = !products_fit && units_ > UINT64_MAX / rate_.den;
    const uint64_t c = wide_cycle ? 0 : units_ * rate_.den;
    const uint64_t whole = wide_cycle ? 0 : bounded_multiply(d / c, rate_.num);
    const uint64_t r = wide_cycle ? d : d % c;
    if (!wide_cycle && (products_fit || r <= UINT64_MAX / rate_.num)) {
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

    // The clock's time as the game's: the same, but at a display's own rate near 60 a step is one of its periods.
    // (Rounded down each time: a frame that ends just short of a step stays there, and never goes to and fro.)
    const Rate steps = config.steps.valid() ? config.steps : Rate{kGuestHz, 1};
    const auto game_time = [&](uint64_t units) {
        return steps == Rate{kGuestHz, 1} ? units : units * steps.num / (uint64_t(kGuestHz) * steps.den);
    };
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
            add = game_time(w > last_ ? w - last_ : 0);
            last_ = std::max(w, last_);
        } else {
            // Resuming this cap later must anchor its grid at the latest measured frame.
            if (grid_.rate().valid()) grid_ = Ticker(grid, kUnitsPerSecond);
            add = game_time(elapsed);
            last_ = std::max(now, last_);
        }
    }

    const uint64_t speed = config.fast_forward ? uint64_t(std::clamp(config.speed, 2, kFastForward)) : 1;
    const uint64_t fraction = accum_ + add % kTickUnits * speed;
    const uint64_t pending = add / kTickUnits * speed + fraction / kTickUnits;
    accum_ = fraction % kTickUnits;
    const uint64_t max_ticks = config.fast_forward ? speed * 2 : uint64_t(kMaxTicks);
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

// ---- LateStart ---------------------------------------------------------------------------------------------------

namespace {
constexpr uint64_t kJust = 100'000;  // as good as in time
}

uint64_t LateStart::next(uint64_t flip, uint64_t period) {
    if (period != period_) {  // (another rate: what was judged by the old one says nothing)
        const uint64_t until = rest_until_, rest = rest_;
        reset();
        period_ = period, rest_until_ = until, rest_ = rest;
    }
    uint64_t want = 0;
    if (count_ >= uint32_t(kFrames) && flip >= rest_until_) {
        const uint64_t needed = took_[longest_] + 2'000'000 + period / 16;
        want = period > needed ? std::min(period - needed, period / 4 * 3) : 0;
        if (want < 500'000) want = 0;  // (not worth a second wait)
    }
    delay_ = std::min(want, delay_ + period / 256);
    return start_ = flip + delay_;
}

void LateStart::handed(uint64_t flip, uint64_t now) {
    const Frame f{flip, start_, delay_};
    under_way_[handed_++ % under_way_.size()] = f;
    if (f.start && f.delay && now > due(f) + kJust) missed(f, now);
}

void LateStart::ready(uint64_t flip, uint64_t now) {
    const auto frame = std::find_if(under_way_.begin(), under_way_.end(), [flip](const Frame& f) { return f.flip == flip; });
    if (!flip || frame == under_way_.end()) return;
    const Frame f = std::exchange(*frame, Frame{});
    if (!f.start || now < f.start) return;
    const uint32_t slot = count_++ % uint32_t(kFrames);
    const uint64_t previous_max = took_[longest_];
    took_[slot] = now - f.start;
    // New maxima are known immediately. Only rescan if replacing the tracked
    // maximum with a shorter sample, and prefer the newer one in a tie.
    if (took_[slot] >= previous_max) longest_ = slot;
    else if (slot == longest_) longest_ = uint32_t(std::max_element(took_.begin(), took_.end()) - took_.begin());
    if (count_ == 2 * uint32_t(kFrames)) count_ = uint32_t(kFrames);
    if (f.delay && now > due(f) + kJust) return missed(f, now);
    if (!good_since_ || !delay_) good_since_ = now;
    if (now - good_since_ > 30 * kSecondNs) good_since_ = now, rest_ = std::max(kRestNs, rest_ / 2);
}

void LateStart::missed(const Frame& f, uint64_t now) {
    if (now < rest_until_) return;  // (one begun before that was known)
    delay_ = 0, good_since_ = 0;
    // Late without any delay too (a load, another program): no fault of it.
    const bool own = now - f.delay > due(f);
    rest_until_ = now + (own ? kRestNs : rest_);
    if (!own) rest_ = std::min(rest_ * 2, kLongestRestNs);
}

// ---- SleepSlack --------------------------------------------------------------------------------------------------

uint64_t SleepSlack::ns() const { return std::clamp(late_ + late_ / 4 + 20'000, std::min(kLeast, most_), most_); }

void SleepSlack::woke(uint64_t late_ns) { late_ = std::max(std::min(late_ns, most_), late_ - late_ / 64); }

// ---- Policies ----------------------------------------------------------------------------------------------------

namespace {

uint32_t cap_of(const Inputs& in) {
    if (in.frame_rate <= 0) return kGuestHz;
    return uint32_t(std::min(in.frame_rate, kUnlockedFps));
}

Rate matched_display_rate(Rate display, uint32_t nominal) {
    const uint64_t target_per_refresh = uint64_t(nominal) * display.den;
    if (display.num == target_per_refresh) return display;
    // Within half a percent of one through eight refreshes, only the nearest multiple can match.
    const uint64_t multiple = (display.num + target_per_refresh / 2) / target_per_refresh;
    if (!multiple || multiple > 8) return {0, 0};
    const uint64_t target = multiple * target_per_refresh;
    const uint64_t difference = display.num > target ? display.num - target : target - display.num;
    if (difference * 200 > target) return {0, 0};
    return multiple == 1 ? display : reduced({display.num, display.den * uint32_t(multiple)});
}

}  // namespace

bool stepping(const Inputs& in) {
    return (in.frame_rate > 0 && in.frame_rate != kGuestHz) || in.fast_forward;
}

Rate followed_rate(const Inputs& in) {
    const Rate own{kGuestHz, 1};
    if (!in.follow_display || !in.host_vsync || in.variable_refresh || !in.display.valid()) return own;
    const Rate matched = matched_display_rate(reduced(in.display), kGuestHz);
    return matched.valid() ? matched : own;
}

Rate guest_rate(const Inputs& in) {
    if (!stepping(in)) {
        const Rate game = followed_rate(in);
        return reduced({game.num, game.den * uint32_t(std::max(1, in.present_interval))});
    }
    const uint32_t cap = cap_of(in);
    const Rate own{cap, 1};
    if (cap >= uint32_t(kUnlockedFps)) return own;
    if (!in.host_vsync || in.variable_refresh || !in.display.valid()) return own;
    const Rate display = reduced(in.display);
    // Above the display's refresh nothing more is shown: the display's rate.
    if (uint64_t(cap) * display.den * 200 > uint64_t(display.num) * 201) return display;
    const Rate matched = matched_display_rate(display, cap);
    return matched.valid() ? matched : own;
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

StepConfig step_config(const Inputs& inputs, bool fixed_time) {
    Inputs in = inputs;
    if (fixed_time) in.display = {0, 0};  // the replay's simulation grid is independent of the display
    StepConfig c;
    c.steps = followed_rate(in);
    c.fast_forward = in.fast_forward;
    c.speed = in.fast_speed;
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
LateStart g_late_start;  // (g_present_lock's)
std::atomic<bool> g_start_late{false};
std::atomic<uint64_t> g_start_delay{0};

}  // namespace

void set_frame_rate(int frame_rate, bool fast_forward, int fast_speed) {
    std::lock_guard lk(g_lock);
    g_inputs.frame_rate = frame_rate;
    g_inputs.fast_forward = fast_forward;
    g_inputs.fast_speed = fast_speed;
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

void set_follow_display(bool on) {
    std::lock_guard lk(g_lock);
    g_inputs.follow_display = on;
}

double followed_speed() {
    const Rate game = followed_rate(inputs());
    return game == Rate{kGuestHz, 1} ? 1.0 : game.hz() / kGuestHz;
}

void set_fixed_time(bool on) { g_fixed_time.store(on, std::memory_order_relaxed); }
bool fixed_time() { return g_fixed_time.load(std::memory_order_relaxed); }

Inputs inputs() {
    std::lock_guard lk(g_lock);
    Inputs in = g_inputs;
    in.follow_display = in.follow_display && !fixed_time();
    return in;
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
    thread_local SleepSlack slack(coarse_slack_ns());
    while (now < deadline && deadline - now > slack.ns()) {
        const uint64_t wake = deadline - slack.ns();
        coarse_sleep(wake - now);
        now = now_ns();
        slack.woke(now > wake ? now - wake : 0);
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
std::atomic<uint64_t> g_presents{0};  // scheduled so far

uint64_t unpaced_from() {
    // "off", or "off@<present>": from that one on (a course loads by the clock, so a run without any pacing measures
    // little but its loading screen).
    static const uint64_t from = []() -> uint64_t {
        const char* v = std::getenv("TOAD_PACING");
        std::string_view said = v ? v : "";
        if (said == "off" || said == "0") return uint64_t{0};
        if (!said.starts_with("off@")) return UINT64_MAX;
        said.remove_prefix(4);
        uint64_t present = 0;
        const char* end = said.data() + said.size();
        const auto parsed = std::from_chars(said.data(), end, present);
        return parsed.ec == std::errc{} && parsed.ptr == end ? present : UINT64_MAX;
    }();
    return from;
}
}  // namespace

bool unpaced() {
    const uint64_t from = unpaced_from();
    return from == 0 || (from != UINT64_MAX && g_presents.load(std::memory_order_relaxed) >= from);
}

uint64_t schedule_present() {
    const uint64_t from = unpaced_from();
    if (from == 0 || (from != UINT64_MAX && g_presents.fetch_add(1, std::memory_order_relaxed) >= from - 1)) {
        if (const auto signal = g_vsync_signal.load(std::memory_order_acquire)) signal(g_vsync_arg.load(std::memory_order_relaxed));
        return 0;
    }
    const Inputs in = inputs();
    std::lock_guard lk(g_present_lock);
    const uint64_t now = now_ns(), flip = g_present.schedule(now, in);
    if (flip && late_start()) g_late_start.handed(flip, now);
    return flip;
}

void set_late_start(bool on) {
    if (g_start_late.exchange(on, std::memory_order_relaxed) == on) return;
    std::lock_guard lk(g_present_lock);
    g_late_start.reset();
}

bool late_start() { return g_start_late.load(std::memory_order_relaxed); }

uint64_t next_start(uint64_t flip) {
    uint64_t start = flip;
    if (flip && late_start() && !fixed_time()) {
        const Inputs in = inputs();
        std::lock_guard lk(g_present_lock);
        // (With vsync a picture isn't kept until its flip but shown at the display's next refresh: begun later it is
        // as likely to miss one as to be newer.)
        if (in.fast_forward || (in.host_vsync && !in.variable_refresh)) g_late_start.reset();
        else start = g_late_start.next(flip, guest_rate(in).period_ns());
    }
    // (A game that waits for the vsync event next goes on when it is told to here, not at the vsync thread's tick, which
    // may come later in the period.)
    if (start != flip)
        if (const auto signal = g_vsync_signal.load(std::memory_order_acquire)) signal(g_vsync_arg.load(std::memory_order_relaxed));
    g_start_delay.store(start - flip, std::memory_order_relaxed);
    return start;
}

uint64_t start_delay_ns() { return g_start_delay.load(std::memory_order_relaxed); }

void frame_ready(uint64_t flip, uint64_t now) {
    if (!late_start()) return;
    std::lock_guard lk(g_present_lock);
    g_late_start.ready(flip, now);
}

void pace_present() {
    if (const uint64_t flip = schedule_present()) sleep_until(flip);
}

namespace {
std::atomic<bool> g_rest{false};
}
void rest(bool on) { g_rest.store(on, std::memory_order_relaxed); }
bool precise_ticks(Rate rate) { return rate.period_ns() >= 4'000'000 && !g_rest.load(std::memory_order_relaxed); }

void run_vsync(void (*signal)(void*), void* arg) {
    g_vsync_arg.store(arg, std::memory_order_relaxed);
    g_vsync_signal.store(signal, std::memory_order_release);
    VsyncClock clock;
    clock.start(now_ns(), guest_rate(inputs()));
    for (;;) {
        const Rate rate = guest_rate(inputs());
        const uint64_t tick = clock.next(now_ns(), rate);
        sleep_until_impl(tick, precise_ticks(rate));
        signal(arg);
    }
}

}  // namespace nx::pacing
