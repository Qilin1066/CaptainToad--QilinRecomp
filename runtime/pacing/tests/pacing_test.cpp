// Frame pacing on a simulated clock: the exact schedules, the policies, and a game loop in miniature (waiting for
// the vsync event or for its present's flip, working, presenting into a host that shows frames at its own refresh
// with a frames-ahead limit) on hosts of 59.94 to 240 Hz, variable refresh and no vsync, at every cap, with hitches
// and under a replay's fixed time. What must hold everywhere: the game's logic makes 60 steps a second.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "nx/pacing/pacing.hpp"

namespace pc = nx::pacing;
using pc::Rate;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++failures;
}
bool within(double v, double want, double tolerance) { return std::fabs(v - want) <= tolerance; }

constexpr uint64_t kMs = 1'000'000;
constexpr uint64_t kSec = pc::kSecondNs;

// ---- the schedules -------------------------------------------------------------------------------------------

void test_ticker() {
    pc::Ticker t(Rate{144, 1});
    t.start(5);
    t.advance(144);
    check(t.deadline() == 5 + kSec, "144 Hz: 144 periods are one second exactly");
    t.advance(144 * 3599);
    check(t.deadline() == 5 + 3600 * kSec, "144 Hz: an hour of periods, no drift");

    pc::Ticker n(Rate{60000, 1001});
    n.start(0);
    n.advance(60000);
    check(n.deadline() == 1001 * kSec, "59.94 Hz: 60000 periods are 1001 seconds");

    check(pc::reduced({120, 2}) == Rate{60, 1}, "rates in lowest terms");
    check(!pc::reduced({0, 1}).valid(), "a zero rate is none");
    check(pc::reduced({UINT32_MAX, 2}).num > 1'000'000, "rounding the largest numerator does not wrap it to zero");
    check(pc::reduced({UINT32_MAX - 1, UINT32_MAX}) == Rate{1, 1}, "rounded rates are reduced again");
    check(Rate{144, 1}.period_ns() == 6'944'444, "a 144 Hz period, rounded");

    pc::Ticker s(Rate{60, 1});
    s.start(0);
    check(s.skip_to(50 * kMs) == 3 && s.deadline() == 50 * kMs, "skip_to: to the first deadline at or after");
    check(s.skip_to(10 * kMs) == 0 && s.deadline() == 50 * kMs, "skip_to never goes back");

    pc::Ticker g(Rate{60, 1});
    g.start(0);
    check(g.snap(20 * kMs) == 1 && g.deadline() == 16'666'666, "snap: to the nearest deadline");
    check(g.snap(26 * kMs) == 1 && g.deadline() == 33'333'333, "snap: the next when it is nearer");
    check(g.snap(10 * kMs) == 0 && g.deadline() == 33'333'333, "snap never goes back");

    pc::Ticker r(Rate{60, 1});
    r.start(0);
    r.advance();
    r.set_rate({120, 1});
    r.advance();
    check(r.deadline() == 16'666'666 + 8'333'333, "a new rate from the current deadline on");

    pc::Ticker stopped(Rate{0, 0});
    stopped.start(21);
    stopped.advance();
    check(stopped.deadline() == 21 && stopped.skip_to(kSec) == 0 && stopped.snap(kSec) == 0,
          "an invalid rate keeps the ticker at its origin");
    stopped.set_rate({60, 1});
    stopped.advance();
    check(stopped.deadline() == 21 + 16'666'666, "a stopped ticker can resume from its origin");
    pc::Ticker no_units(Rate{60, 1}, 0);
    no_units.start(21);
    check(no_units.skip_to(kSec) == 0 && no_units.snap(kSec) == 0 && no_units.deadline() == 21,
          "a zero-unit clock can be queried without division");
    pc::Ticker limit(Rate{60, 1});
    limit.start(UINT64_MAX - 2);
    check(limit.skip_to(UINT64_MAX) == 1 && limit.deadline() == UINT64_MAX, "a deadline just beyond the clock saturates");
    limit.advance(UINT64_MAX);
    check(limit.deadline() == UINT64_MAX, "a large advance cannot wrap a saturated clock");
    pc::Ticker wide(Rate{3, 2}, UINT64_MAX);
    wide.start(0);
    check(wide.skip_to(UINT64_MAX / 2) == 1 && wide.deadline() == (UINT64_MAX / 3) * 2,
          "a representable fractional deadline is exact even when a full cycle does not fit");
    wide.advance();
    check(wide.deadline() == UINT64_MAX, "the next unrepresentable fractional deadline saturates");
    pc::Ticker dense(Rate{2, 1}, 1);
    dense.start(0);
    check(dense.skip_to(UINT64_MAX) == UINT64_MAX && dense.deadline() == UINT64_MAX / 2,
          "a dense schedule can skip the largest representable count without wrapping");
    check(dense.skip_to(UINT64_MAX) == UINT64_MAX && dense.deadline() == UINT64_MAX,
          "a second skip can reach that deadline after moving the origin");
}

void test_vsync_clock() {
    // Woken on time: one tick a period. Held up 50 ms: the missed ticks are skipped, the next is on the grid.
    pc::VsyncClock v;
    const uint64_t period = Rate{60, 1}.period_ns();
    v.start(0, {60, 1});
    uint64_t tick = v.next(0, {60, 1});
    check(tick == 16'666'666, "the first tick one period on");
    tick = v.next(tick + 100'000, {60, 1});
    check(tick == 33'333'333, "woken a little late: the next tick");
    const uint64_t late = tick + 50 * kMs + 1;  // just past the tick at 83.3 ms
    tick = v.next(late, {60, 1});
    check(tick >= late && tick - late < period && tick == 100'000'000, "held up: missed ticks skipped, no burst");
    tick = v.next(tick, {30, 1});
    check(tick == 100'000'000 + 33'333'333, "a new rate from the last tick on");
}

void test_present_pacer() {
    pc::PresentPacer p;
    check(p.present(1000, {60, 1}) == 1000, "the first present is shown at once");
    check(p.present(2000, {60, 1}) == 1000 + 16'666'666, "the next waits for the following refresh");
    check(p.present(1000 + 40 * kMs, {60, 1}) == 1000 + 40 * kMs, "a late present is shown at once");
    check(p.present(1000 + 41 * kMs, {60, 1}, 2) == 1000 + 40 * kMs + 16'666'666, "and the refreshes go on from it");
    check(p.present(1000 + 42 * kMs, {60, 1}) == 1000 + 40 * kMs + 50'000'000, "interval 2: two refreshes apart");
    check(p.present(5, {0, 0}) == 5, "no rate: no wait");
}

void test_policies() {
    pc::Inputs in;
    check(!pc::stepping(in) && pc::guest_rate(in) == Rate{60, 1} && pc::paced_presents(in), "60: the console's 60 Hz");
    in.present_interval = 2;
    check(pc::guest_rate(in) == Rate{30, 1}, "60, present interval 2: 30 Hz as on the console");
    pc::PresentPacer schedule;
    check(schedule.schedule(1000, in) == 1000 && schedule.schedule(2000, in) == 1000 + 33'333'333,
          "the runtime schedule applies the present interval once");
    in.present_interval = 0;
    check(pc::guest_rate(in) == Rate{60, 1} && !pc::paced_presents(in), "present interval 0: presents don't wait");
    check(schedule.schedule(3000, in) == 0, "unpaced presents have no deadline");
    in.present_interval = 1;
    check(schedule.schedule(4000, in) == 4000, "resuming paced presents starts a fresh clock");
    in.frame_rate = -1;
    check(!pc::stepping(in) && pc::guest_rate(in) == Rate{60, 1}, "an invalid cap uses default console pacing");
    in.frame_rate = pc::kGuestHz;
    in.display = {60000, 1001};
    check(pc::guest_rate(in) == Rate{60, 1}, "60 is never bent to a 59.94 Hz display");
    in.display = {0, 0};

    in.frame_rate = 30;
    in.present_interval = 2;
    check(pc::stepping(in) && pc::guest_rate(in) == Rate{30, 1} && pc::paced_presents(in), "cap 30: 30 Hz, stepping");
    in.present_interval = 1;
    in.frame_rate = pc::kUnlockedFps;
    check(pc::guest_rate(in) == Rate{1000, 1} && !pc::paced_presents(in), "unlocked: a 1 ms vsync, presents free");
    check(!pc::step_config(in, false).grid.valid(), "unlocked: no step grid");
    check(pc::step_config(in, true).grid == Rate{1000, 1}, "unlocked under a replay: the 1 ms grid");

    in.frame_rate = 144;
    in.display = {143856, 1000};
    check(pc::guest_rate(in) == pc::reduced({143856, 1000}), "cap 144 on a 143.856 Hz display: the display's rate");
    in.variable_refresh = true;
    check(pc::guest_rate(in) == Rate{144, 1}, "variable refresh: the cap's own");
    in.variable_refresh = false;
    in.host_vsync = false;
    check(pc::guest_rate(in) == Rate{144, 1}, "no vsync: the cap's own");
    in.host_vsync = true;
    in.frame_rate = 240;
    in.display = {144, 1};
    check(pc::guest_rate(in) == Rate{144, 1}, "cap 240 on a 144 Hz display with vsync: 144");
    in.frame_rate = 120;
    in.display = {240, 1};
    check(pc::guest_rate(in) == Rate{120, 1}, "cap 120 on 240 Hz: every other refresh");
    in.frame_rate = 165;
    in.display = {144, 1};
    check(pc::guest_rate(in) == Rate{144, 1}, "cap 165 on 144 Hz: 144");

    pc::Inputs ff;
    ff.fast_forward = true;
    check(pc::stepping(ff), "fast forward steps at 60");

    check(pc::frames_ahead(true, true) == 1 && pc::frames_ahead(true, false) == 2 && pc::frames_ahead(false, false) == 1,
          "frames ahead: 1 low latency or no vsync, 2 plain vsync");
}

// ---- the Stepper alone: exactly 60 steps a second ----------------------------------------------------------------

void test_stepper_exact() {
    std::mt19937 rng(7);
    const auto jitter = [&] { return int64_t(rng() % 1'000'001) - 500'000; };  // +-0.5 ms
    for (const uint32_t fps : {30u, 120u, 144u, 165u, 240u}) {
        pc::Stepper s;
        pc::StepConfig c;
        c.grid = {fps, 1};
        const pc::Rate r{fps, 1};
        const uint64_t base = 3 * kSec;
        s.advance(base, c);  // the first frame steps once
        const uint64_t frames = uint64_t(fps) * 600;  // ten minutes
        pc::Ticker ideal(r);
        ideal.start(base);
        int max_ticks = 0;
        bool alphas_even = true;
        for (uint64_t k = 1; k <= frames; ++k) {
            ideal.advance();
            const pc::Step p = s.advance(uint64_t(int64_t(ideal.deadline()) + (k == frames ? 0 : jitter())), c);
            max_ticks = std::max(max_ticks, p.ticks);
            if (fps == 30 && (p.ticks != 2 || p.alpha != 0.0f)) alphas_even = false;
            if (fps == 240 && std::fabs(p.alpha * 4.0f - std::round(p.alpha * 4.0f)) > 1e-4f) alphas_even = false;
        }
        const std::string name = "stepper " + std::to_string(fps) + " fps with +-0.5 ms jitter: ";
        check(s.ticks() == 1 + 600 * 60, name + "exactly 60 steps a second over ten minutes");
        check(s.dropped_ns() == 0, name + "nothing dropped");
        check(max_ticks <= (fps == 30 ? 2 : 1), name + "no frame steps more than its time");
        if (fps == 30) check(alphas_even, name + "two steps a frame, every frame");
        if (fps == 240) check(alphas_even, name + "a step every fourth frame, quarters between");
    }

    // A hitch is one step; a slow frame catches up three at most and lets the rest go.
    pc::Stepper h;
    pc::StepConfig c;
    c.grid = {144, 1};
    h.advance(0, c);
    pc::Step p = h.advance(500 * kMs, c);
    check(p.ticks == 1 && h.dropped_ns() > 480 * kMs, "hitch: one step, the rest dropped");
    p = h.advance(500 * kMs + 80 * kMs, c);
    check(p.ticks == 3, "a slow frame: three steps at most");
    check(h.remainder_ns() < pc::Stepper::kTickNs, "the remainder never reaches a step");

    // Fast forward: four times the time.
    pc::Stepper f;
    c.grid = {60, 1};
    c.fast_forward = true;
    f.advance(0, c);
    check(f.advance(16'666'667, c).ticks == 4, "fast forward: four steps a frame at 60");

    // No grid (unlocked): each frame's own time.
    pc::Stepper u;
    pc::StepConfig uc;
    uc.grid = {0, 0};
    u.advance(0, uc);
    uint64_t t = 0;
    for (int i = 0; i < 1000; ++i) u.advance(t += 3'100'000, uc);  // 3.1 s at 322 fps
    check(u.ticks() == 1 + 186, "unlocked: the measured time, 60 steps a second");

    const pc::StepConfig capped{Rate{60, 1}, false, false};
    pc::Stepper cap_change;
    cap_change.advance(0, capped);
    cap_change.advance(34 * kMs, uc);
    check(cap_change.advance(35 * kMs, capped).ticks == 0 && cap_change.dropped_ns() == 0,
          "restoring a cap after unlocked frames cannot jump to an earlier grid point");
    check(cap_change.advance(51 * kMs, capped).ticks == 1, "the restored cap uses the new frame grid");

    const pc::StepConfig fixed{Rate{60, 1}, false, true};
    pc::Stepper clock_change;
    clock_change.advance(100 * kMs, capped);
    check(clock_change.advance(10 * kSec, fixed).ticks == 1, "entering a replay advances by one fixed period");
    check(clock_change.advance(20 * kSec, capped).ticks == 0 && clock_change.dropped_ns() == 0,
          "returning to the wall clock does not catch up time spent in the replay");
    check(clock_change.advance(20 * kSec + 17 * kMs, capped).ticks == 1, "the live clock advances from its new anchor");
    pc::Stepper upper_clock;
    const uint64_t upper_origin = UINT64_MAX - 50 * kMs;
    upper_clock.advance(upper_origin, capped);
    check(upper_clock.advance(upper_origin + 17 * kMs, capped).ticks == 1 &&
              upper_clock.advance(upper_origin + 33 * kMs, capped).ticks == 1 && upper_clock.dropped_ns() == 0,
          "a large absolute clock origin preserves normal measured frame intervals");
    pc::Stepper slow_grid;
    const pc::StepConfig slow_fixed{{1, 100'000'000}, true, true};
    slow_grid.advance(0, slow_fixed);
    const auto slow = slow_grid.advance(0, slow_fixed);
    check(slow.ticks == pc::Stepper::kMaxFastTicks && slow.alpha == 0 &&
              slow_grid.dropped_ns() == UINT64_MAX / 60,
          "fast-forward caps extreme replay steps while retaining their exact fractional phase");
}

// ---- a game loop in miniature ------------------------------------------------------------------------------------

enum class Wait { vsync_event, present_flip };

struct Host {
    Rate refresh{0, 0};     // FIFO vsync at this refresh; {0, 0}: no vsync (immediate)
    bool variable = false;  // variable refresh: shown when ready, at most 240 a second
};

struct Sim {
    pc::Inputs in;
    Host host;
    Wait wait = Wait::vsync_event;
    bool fixed_time = false;
    double seconds = 60.0;
    uint64_t work_min = 2 * kMs, work_max = 6 * kMs;  // the game's frame (CPU), uniformly
    uint32_t seed = 1;
    uint64_t stall_at = 0, stall_ns = 0;  // one frame that takes this long, at this time
    uint32_t frames_ahead = 2;
};

struct Result {
    uint64_t frames = 0, steps = 0, vsyncs = 0;
    int max_ticks = 0;
    uint64_t min_vsync_gap = UINT64_MAX;
    std::vector<pc::Step> plan;
};

Result run(const Sim& sim) {
    std::mt19937 rng(sim.seed);
    const auto uniform = [&](uint64_t a, uint64_t b) { return a + rng() % (b - a + 1); };
    Result r;
    const Rate rate = pc::guest_rate(sim.in);
    const bool stepping = pc::stepping(sim.in);
    const pc::StepConfig config = pc::step_config(sim.in, sim.fixed_time);

    uint64_t t = kSec;
    const uint64_t end = t + uint64_t(sim.seconds * double(kSec));

    // The vsync thread: woken up to 200 us after each tick, it signals then.
    pc::VsyncClock vsync;
    vsync.start(t, rate);
    uint64_t signal_at = vsync.next(t, rate) + uniform(0, 200'000);
    uint64_t last_signal = 0;
    bool latched = false;  // the auto-clear event
    const auto run_vsync_until = [&](uint64_t until) {
        while (signal_at <= until) {
            latched = true;
            ++r.vsyncs;
            if (last_signal) r.min_vsync_gap = std::min(r.min_vsync_gap, signal_at - last_signal);
            last_signal = signal_at;
            signal_at = vsync.next(signal_at, rate) + uniform(0, 200'000);
        }
    };

    pc::Stepper stepper;
    pc::PresentPacer pacer;
    pc::Ticker vblank(sim.host.refresh.valid() ? sim.host.refresh : Rate{60, 1});
    vblank.start(0);
    std::vector<uint64_t> shown;
    bool stalled = false;

    while (t < end) {
        run_vsync_until(t);
        if (sim.wait == Wait::vsync_event) {  // sead's waitVsyncEvent_
            if (!latched) {
                t = signal_at;
                run_vsync_until(t);
            }
            latched = false;
        }
        // procFrame_: the steps.
        if (stepping) {
            const pc::Step p = stepper.advance(t, config);
            r.steps += uint64_t(p.ticks);
            r.max_ticks = std::max(r.max_ticks, p.ticks);
            r.plan.push_back(p);
        } else {
            ++r.steps;
        }
        ++r.frames;
        uint64_t work = uniform(sim.work_min, sim.work_max);
        if (sim.stall_ns && !stalled && t >= sim.stall_at) work = sim.stall_ns, stalled = true;
        t += work;
        // render::present: no more than frames_ahead presents past what the host has shown.
        if (shown.size() >= sim.frames_ahead) t = std::max(t, shown[shown.size() - sim.frames_ahead]);
        uint64_t at = t;
        const uint64_t last = shown.empty() ? 0 : shown.back();
        if (sim.host.refresh.valid()) {
            vblank.skip_to(std::max(t, last + 1));  // FIFO: one frame a refresh
            at = vblank.deadline();
        } else if (sim.host.variable) {
            at = std::max(t, last + Rate{240, 1}.period_ns());
        }
        shown.push_back(at);
        // The flip (pace_present).
        t = std::max(t, pacer.schedule(t, sim.in));
    }
    return r;
}

std::string hz_text(const Host& h) {
    if (h.variable) return "variable refresh";
    if (!h.refresh.valid()) return "no vsync";
    char b[32];
    std::snprintf(b, sizeof b, "%.2f Hz", h.refresh.hz());
    return b;
}

std::string cap_text(int fps) { return fps >= pc::kUnlockedFps ? "unlocked" : std::to_string(fps); }

void test_game_loop() {
    const Host hosts[] = {{{60, 1}, false},   {{60000, 1001}, false}, {{120, 1}, false}, {{144, 1}, false},
                          {{165, 1}, false},  {{240, 1}, false},      {{0, 0}, true},    {{0, 0}, false}};
    for (const Wait wait : {Wait::vsync_event, Wait::present_flip}) {
        for (const Host& host : hosts) {
            for (const int cap : {30, 60, 120, 144, 240, pc::kUnlockedFps}) {
                Sim sim;
                sim.in.frame_rate = cap;
                sim.in.display = host.refresh;
                sim.in.host_vsync = host.refresh.valid();
                sim.in.variable_refresh = host.variable;
                sim.host = host;
                sim.wait = wait;
                sim.work_min = 1 * kMs, sim.work_max = 3 * kMs;  // fast enough for 240
                const Result r = run(sim);
                const std::string name = std::string(wait == Wait::vsync_event ? "vsync event" : "present flip") +
                                         ", " + hz_text(host) + ", cap " + cap_text(cap) + ": ";
                const double steps_per_s = double(r.steps) / sim.seconds;
                // 60 untouched on a display slower than 60 (59.94) follows it, as one step a frame must.
                const bool slower_display = cap == 60 && host.refresh.valid() && host.refresh.hz() < 60.0;
                const double want = slower_display ? host.refresh.hz() : 60.0;
                char got[64];
                std::snprintf(got, sizeof got, "%.3f steps/s, %.1f fps", steps_per_s, double(r.frames) / sim.seconds);
                check(within(steps_per_s, want, 0.05), name + "60 steps a second (" + got + ")");
                check(r.max_ticks <= 3, name + "no frame catches up more than three steps");
                // The frames: the cap where the host can show it, else the host's refresh.
                double fps_want = cap >= pc::kUnlockedFps ? 0.0 : double(cap);
                if (host.refresh.valid() && (fps_want == 0.0 || fps_want > host.refresh.hz() * 1.005))
                    fps_want = host.refresh.hz();
                if (host.variable && (fps_want == 0.0 || fps_want > 240.0)) fps_want = 240.0;  // the display's most
                if (fps_want > 0.0)
                    check(within(double(r.frames) / sim.seconds, fps_want, fps_want * 0.01),
                          name + "frames at " + std::to_string(int(fps_want + 0.5)) + " a second");
                else
                    check(double(r.frames) / sim.seconds > 300.0, name + "unlocked and no vsync: as fast as it goes");
                check(r.min_vsync_gap * 2 >= pc::guest_rate(sim.in).period_ns(), name + "vsyncs never bunch up");
            }
        }
    }
}

void test_slow_host() {
    // Cap 144 on a host that manages 111 frames a second, no vsync: 111, not halved to 72; still 60 steps.
    Sim sim;
    sim.in.frame_rate = 144;
    sim.in.host_vsync = false;
    sim.wait = Wait::present_flip;
    sim.work_min = 8 * kMs, sim.work_max = 10 * kMs;
    const Result r = run(sim);
    check(double(r.frames) / sim.seconds > 105.0, "a host short of the cap keeps its own rate");
    check(within(double(r.steps) / sim.seconds, 60.0, 0.05), "and 60 steps a second");
}

void test_hitch() {
    for (const Wait wait : {Wait::vsync_event, Wait::present_flip}) {
        Sim sim;
        sim.in.frame_rate = 144;
        sim.in.display = {144, 1};
        sim.host.refresh = {144, 1};
        sim.wait = wait;
        sim.stall_at = 10 * kSec;
        sim.stall_ns = 500 * kMs;
        const Result r = run(sim);
        const std::string name = wait == Wait::vsync_event ? "hitch (vsync event): " : "hitch (present flip): ";
        // The half second is one step: 3600 - 30 + 1, give or take the frame the stall landed in.
        check(r.steps >= 3569 && r.steps <= 3573, name + "the stall is one step, nothing caught up later");
        check(r.max_ticks <= 3, name + "no burst of steps after it");
        check(r.min_vsync_gap * 2 >= Rate{144, 1}.period_ns(), name + "no burst of vsyncs after it");
    }
}

void test_replay() {
    // Fixed time: the same steps whatever the host's timing (two runs with different frame times).
    for (const int cap : {30, 144, pc::kUnlockedFps}) {
        Sim a;
        a.in.frame_rate = cap;
        a.in.host_vsync = false;
        a.fixed_time = true;
        a.seconds = 20.0;
        Sim b = a;
        b.seed = 99;
        b.work_min = 1 * kMs, b.work_max = 30 * kMs;  // a much slower, jittery host with hitches of a sort
        const Result ra = run(a), rb = run(b);
        const size_t n = std::min(ra.plan.size(), rb.plan.size());
        bool same = n > 100;
        for (size_t k = 0; k < n && same; ++k)
            same = ra.plan[k].ticks == rb.plan[k].ticks && ra.plan[k].alpha == rb.plan[k].alpha;
        const std::string name = "replay, cap " + cap_text(cap) + ": ";
        check(same, name + "the same steps on any host");
        // Each frame is one grid period: over `rate` frames, exactly 60 steps (after the first frame's one).
        const uint32_t rate = uint32_t(std::min(cap, pc::kUnlockedFps));
        if (ra.plan.size() > rate) {
            uint64_t steps = 0;
            for (size_t k = 1; k <= rate; ++k) steps += uint64_t(ra.plan[k].ticks);
            check(steps == 60, name + "a second of frames is exactly 60 steps");
        }
    }
}

}  // namespace

// At the game's own 60: a step a frame, more only once a whole step behind.
static void test_catch_up() {
    constexpr Rate sixty{60, 1};
    const auto run = [&](pc::CatchUp& c, uint64_t& now, uint64_t frame, int frames, int& most) {
        int steps = 0;
        most = 0;
        for (int i = 0; i < frames; ++i) {
            const int n = c.advance(now += frame, sixty);
            steps += n;
            most = std::max(most, n);
        }
        return steps;
    };
    uint64_t now = 1'000'000'000;
    int most = 0;
    pc::CatchUp c;
    check(c.advance(now, sixty) == 1, "catch up: the first frame steps once");
    check(run(c, now, 16'666'667, 600, most) == 600 && most == 1, "catch up: 60 fps is a step a frame");
    check(run(c, now, 16'683'350, 6000, most) == 6000 && most == 1, "catch up: so is a 59.94 Hz display");
    check(run(c, now, 4'000'000, 100, most) == 100, "catch up: early frames step once all the same");
    c.reset();
    c.advance(now, sixty);
    bool once = true;
    for (int i = 0; i < 600; ++i) once = once && c.advance(now += i % 2 ? 22'000'000 : 11'333'334, sixty) == 1;
    check(once, "catch up: jitter around 60 steps once");
    int steps = run(c, now, 20'000'000, 500, most);
    check(steps >= 594 && steps <= 601 && most == 2, "catch up: 50 fps makes 60 steps a second");
    steps = run(c, now, 33'333'333, 300, most);
    check(steps >= 596 && steps <= 601 && most == 2, "catch up: 30 fps makes 60 steps a second");
    steps = run(c, now, 90'000'000, 100, most);
    check(most == 3 && steps >= 298, "catch up: three steps a frame at most");
    check(c.advance(now += 500'000'000, sixty) == 1, "catch up: a pause is one step");
    check(run(c, now, 16'666'667, 60, most) == 60, "catch up: nothing of it is made up for later");
}

int main() {
    test_ticker();
    test_vsync_clock();
    test_present_pacer();
    test_policies();
    test_stepper_exact();
    test_game_loop();
    test_slow_host();
    test_hitch();
    test_replay();
    test_catch_up();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("all pacing tests passed\n");
    return 0;
}
