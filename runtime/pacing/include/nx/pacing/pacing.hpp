// Frame pacing: when the game's frames happen, how much game time each one covers, and how far the host's
// presentation may lag behind. Pure arithmetic on nanosecond times (tested on a simulated clock in
// runtime/pacing/tests/pacing_test.cpp), plus the small runtime state the vsync thread and the NVN layer share
// (the end of this file).
//
// The console's side. The Switch's display refreshes at 60 Hz. The game asks sead for a vsync wait interval of 1
// (docs/engine-map.md) and its NVN window for a present interval of 1, so on the console it makes one frame and one
// logic step every 1/60 s: sead::GameFrameworkNx::waitForGpuDone_ waits for either the display's vsync event
// (nn::vi::GetDisplayVsyncEvent) or, in its other mode, for the NVN window to hand back a texture
// (sead::DisplayBufferNvn::waitAcquireDone), which the display does as it flips. Both are emulated here: the vsync
// event is signalled from a drift-free schedule (Ticker), and each present waits for its flip (PresentPacer), so
// the game sees 60 Hz whatever the host's display does (60, 120, 144, 165, 240 Hz or variable refresh).
//
// The player's frame cap. At 60 the game runs untouched: one step a frame, paced as on the console. At any other
// rate (30, 120, 144, 240, unlocked) both clocks run at that rate instead, and the engine hooks (runtime/game)
// give each frame the number of 60 Hz logic steps its time covers (Stepper), with the cameras interpolated in
// between above 60. A frame's time is snapped to the frame grid, so 30 is exactly two steps a frame and 144 is
// exactly 60 steps in each 144 frames, with no drift against the wall clock. Under a replay the frames are given
// their grid time without looking at the clock at all: the same steps every run.
#pragma once

#include <array>
#include <cstdint>

namespace nx::pacing {

inline constexpr uint64_t kSecondNs = 1'000'000'000;
inline constexpr int kGuestHz = 60;         // the console's display, and the game's logic step
inline constexpr int kUnlockedFps = 1000;   // the settings' "unlocked": a 1 ms period, shorter than any real frame

// A rate in frames a second, num / den (60/1; a display's 59.94 is 60000/1001). {0, 0}: none.
struct Rate {
    uint32_t num = kGuestHz, den = 1;
    bool valid() const { return num != 0 && den != 0; }
    double hz() const { return valid() ? double(num) / double(den) : 0.0; }
    // One period, rounded to the nanosecond (for waits and tests; the schedules themselves are exact).
    uint64_t period_ns() const { return valid() ? (kSecondNs * den + num / 2) / num : 0; }
    friend bool operator==(const Rate&, const Rate&) = default;
};
// Lowest terms, kept small enough for the exact arithmetic (num * den <= 10^8). Invalid stays invalid.
Rate reduced(Rate r);

// ---- Ticker: the times k / rate after an origin, exactly --------------------------------------------------------
// Deadline k is origin + floor(k * units * den / num), in time units of which `units` make a second (ns by
// default): num periods make den whole seconds, so over any time the deadlines keep to the rate to the unit (a
// 144 Hz period of 6,944,444.4 ns rounded each time would not). Deadlines beyond the counter stay at UINT64_MAX.
class Ticker {
public:
    explicit Ticker(Rate r = {}, uint64_t units = kSecondNs) : rate_(reduced(r)), units_(units) {}
    // The current deadline is `t0`.
    void start(uint64_t t0) {
        origin_ = t0, index_ = 0;
        started_ = true;
    }
    bool started() const { return started_; }
    Rate rate() const { return rate_; }
    // From the current deadline on, the new rate's periods (the current deadline stays where it is).
    void set_rate(Rate r);
    uint64_t deadline() const;
    void advance(uint64_t n = 1);
    // Past every deadline before `t`: the current one becomes the first at or after it. Returns how many were
    // passed (a thread woken late skips the ticks it missed: no burst). Each call advances at most UINT64_MAX ticks.
    uint64_t skip_to(uint64_t t);
    // To the deadline nearest `t`, never back. Returns how many deadlines it moved on (0: the current one).
    uint64_t snap(uint64_t t);

private:
    uint64_t cycle() const;  // num periods
    uint64_t within_cycle(uint64_t ticks) const;
    uint64_t at(uint64_t k) const;
    uint64_t first_at_or_after(uint64_t t) const;  // index, relative to origin_
    void normalize();

    Rate rate_;
    uint64_t units_ = kSecondNs;
    uint64_t origin_ = 0, index_ = 0;
    bool started_ = false;
};

// ---- VsyncClock: the guest's vsync event ------------------------------------------------------------------------
// The vsync thread's schedule (run_vsync): it sleeps until next(), signals, and asks again. A change of rate takes
// effect from the tick just signalled; ticks already past when it asks (the thread was held up) are skipped, so
// the game never sees a burst of vsyncs after a stall.
class VsyncClock {
public:
    void start(uint64_t now, Rate rate) {
        ticker_ = Ticker(rate);
        ticker_.start(now);
    }
    uint64_t next(uint64_t now, Rate rate) {
        ticker_.set_rate(rate);
        ticker_.advance();
        const uint64_t scheduled = ticker_.deadline();
        if (now <= scheduled) return scheduled;
        ticker_.skip_to(now);
        return ticker_.deadline();
    }

private:
    Ticker ticker_;
};

// ---- PresentPacer: the display's flips ----------------------------------------------------------------------------
// Presents are spaced by the configured number of refresh periods while they arrive on time. A frame
// that comes after its deadline can present immediately, and the schedule resumes from that timestamp.
struct Inputs;

class PresentPacer {
public:
    // The present made at `now`: when it is shown. `rate`: the display's refreshes; invalid: no wait (returns now).
    uint64_t present(uint64_t now, Rate rate, int interval = 1);
    // Follow the runtime's effective present rate. Zero means no paced flip.
    uint64_t schedule(uint64_t now, const Inputs& inputs);
    void reset() { ticker_ = Ticker{}; }

private:
    Ticker ticker_;
};

// ---- Stepper: the game's 60 Hz logic steps per frame ----------------------------------------------------------
struct StepConfig {
    // The rate the frames are paced at (their grid), the cap's; invalid: no grid, each frame's own measured time
    // (any frame rate, as a frame limiter outside the program might make).
    Rate grid{kGuestHz, 1};
    bool fast_forward = false;  // `speed` times the time, up to twice as many steps a frame
    bool fixed_time = false;    // a replay: each frame is one grid period long, whatever the clock says
    int speed = 4;              // fast forward's (2 to Stepper::kFastForward)
    Rate steps{kGuestHz, 1};    // the game's steps a second: 60, or the display's own rate near it (followed_rate)
};
struct Step {
    int ticks = 1;       // logic steps to run this frame (0: draw only)
    float alpha = 1.0f;  // 0..1: how far into the next step this frame is (camera interpolation)
};

class Stepper {
public:
    static constexpr uint64_t kTickNs = 16'666'667;    // one step, rounded (the arithmetic is exact)
    static constexpr uint64_t kHitchNs = 100'000'000;  // a pause longer than this is one step, not caught up
    static constexpr int kMaxTicks = 3;                // steps one frame may catch up at most
    static constexpr int kFastForward = 4;             // the fastest

    // The frame starting at `now` (monotonic ns). The first frame steps once.
    Step advance(uint64_t now, const StepConfig& config);
    // Forget the clock (the cap changed to 60, a new scene): the next frame steps once.
    void reset() { started_ = false; }
    uint64_t ticks() const { return ticks_; }  // logic steps given out so far
    // Game time not yet given out as a step, in ns (less than one step).
    uint64_t remainder_ns() const { return accum_ / 60; }
    uint64_t dropped_ns() const { return dropped_ / 60; }  // time not caught up (hitches, slow frames)

private:
    // Times are kept in sixtieths of a nanosecond: a step is exactly 10^9 of them, and the grid's points are exact
    // where they fall on a step (33,333,333 ns would be a hair short of two steps).
    static constexpr uint64_t kTickUnits = kSecondNs;
    static constexpr uint64_t kUnitsPerSecond = 60 * kSecondNs;

    bool started_ = false;
    bool fixed_time_ = false;
    uint64_t wall_origin_ = 0;  // wall-clock nanoseconds at the last reset or hitch
    uint64_t last_ = 0;  // the last frame's time, in units
    Ticker grid_;
    uint64_t accum_ = 0, ticks_ = 0, dropped_ = 0;
};

// The steps of a frame at the game's own 60, where a frame is a step: one, whatever the clock's jitter, and one or two
// more once the game has fallen a whole step behind it (a graphics card that can't hold 60), so that it plays on at its
// own speed in place of slow motion. Never none: at 60 every frame moves the game.
class CatchUp {
public:
    static constexpr int kMaxSteps = Stepper::kMaxTicks;

    // The frame starting at `now` (monotonic ns), at `grid` steps a second.
    int advance(uint64_t now, Rate grid);
    void reset() { started_ = false; }

private:
    bool started_ = false;
    uint64_t last_ = 0;    // when the last frame started
    int64_t behind_ = 0;   // how far the game is behind the clock, in ns (below 0: ahead)
};

// ---- LateStart: a frame begun as late as it can be ----------------------------------------------------------------
// The game reads the controls as a frame begins, right after the picture before it is shown, and its own picture is shown
// a whole period later, however little of that the frame takes. Begun later by what is left over, it shows newer
// controls. What is left over is judged by the longest of the last frames, to the end of their work on the GPU, and a
// margin; it is taken up a little with each frame. A picture that came late by it: none for a while, and for longer each time.
class LateStart {
public:
    static constexpr int kFrames = 128;  // the frames it judges by
    static constexpr uint64_t kRestNs = 2 * kSecondNs, kLongestRestNs = 60 * kSecondNs;

    // The present to be shown at `flip` is over: when the game goes on, `flip` or later. `period`: between two flips.
    uint64_t next(uint64_t flip, uint64_t period);
    // The present for `flip` was handed over at `now`, by the frame that began when next() last said.
    void handed(uint64_t flip, uint64_t now);
    // That frame's work was done at `now`, the GPU's too. Once for each, in order; one left out counts for nothing.
    void ready(uint64_t flip, uint64_t now);
    void reset() { *this = LateStart{}; }
    uint64_t delay_ns() const { return delay_; }  // of the frame under way

private:
    struct Frame {
        uint64_t flip = 0, start = 0, delay = 0;
    };
    uint64_t due(const Frame& f) const { return f.start - f.delay + period_; }  // (the pacer moves the flip of one that is late)
    void missed(const Frame& f, uint64_t now);

    std::array<Frame, 8> under_way_{};
    std::array<uint64_t, kFrames> took_{};  // from its start to its end, of each of the last frames
    uint32_t handed_ = 0, count_ = 0;
    uint32_t longest_ = 0;  // a maximum in took_
    uint64_t start_ = 0, delay_ = 0, period_ = 0;
    uint64_t rest_until_ = 0, rest_ = kRestNs, good_since_ = 0;
};

// How long before its time a precise wait stops sleeping and spins: what the system's timer has lately come late by,
// and a quarter more, not a fixed half millisecond. Where the timer comes late by less (Linux
// gives an ordinary thread's 50 us of leeway), spinning the rest of it twice a frame was up to 6 % of a core for nothing.
class SleepSlack {
public:
    // Never more than `most`, which it begins with.
    explicit SleepSlack(uint64_t most) : most_(most), late_(most) {}
    uint64_t ns() const;
    // A sleep ended this much after its time. A late one counts at once and is forgotten over some hundred waits.
    void woke(uint64_t late_ns);

private:
    static constexpr uint64_t kLeast = 80'000;
    uint64_t most_, late_;
};

// ---- What paces the guest ----------------------------------------------------------------------------------------
struct Inputs {
    int frame_rate = kGuestHz;   // the settings' cap: 30, 60, 120, 144, 240 or kUnlockedFps
    bool fast_forward = false;
    int fast_speed = Stepper::kFastForward;  // fast forward's: times the game's own
    int present_interval = 1;    // the game's NVN window (nvnWindowSetPresentInterval); 0: no wait for the display
    // The host's display, when the window knows it ({0, 0}: unknown), and how it presents.
    Rate display{0, 0};
    bool host_vsync = true;
    bool variable_refresh = false;
    bool follow_display = false;  // the player's choice, off at first: see followed_rate
};

// The game's 60 as the display has it: with follow_display, host vsync and a fixed refresh within half a percent of 60 or
// of a whole multiple of it, that refresh over the multiple (59.94, 60.05). Else 60 exactly.
Rate followed_rate(const Inputs& in);

// The fixed 60 Hz step is in use: any cap but 60, or fast forward. At 60 the game runs as on the console.
bool stepping(const Inputs& in);
// The rate the guest's vsync event is signalled and its presents are flipped at. Untouched (60): the console's
// 60 Hz over the present interval (2: 30 Hz). Stepping: the cap (unlocked: kUnlockedFps). With host vsync on a
// fixed-refresh display whose refresh is within half a percent of a whole multiple of a stepping cap (a 143.9 Hz
// display, cap 144), the display's own rate, so each frame meets a refresh; the step grid follows it, so the game
// still makes 60 steps per wall-clock second. The untouched 60 is never bent to the display (its speed is
// the console's exactly) unless the player asked for it (followed_rate).
Rate guest_rate(const Inputs& in);
// Whether presents wait for their flip: not when unlocked (the host's own vsync and the renderer's frames-ahead
// limit hold it), nor with a present interval of 0 when untouched (the console doesn't wait then either).
bool paced_presents(const Inputs& in);
// The grid the Stepper snaps frames to (invalid: none, when unlocked: each frame's measured time).
StepConfig step_config(const Inputs& in, bool fixed_time);

// How many presents the game may be ahead of the host's replay (nx::render's kFramesAhead): one with vsync's low
// latency mode (the host waits for each frame to reach the screen) and with vsync off (mailbox or immediate: the
// newest frame wins anyway), two with plain FIFO vsync, which needs the queue to keep the display fed.
uint32_t frames_ahead(bool host_vsync, bool low_latency);

// ---- The runtime's state (any thread) -----------------------------------------------------------------------------
// Set by the engine hooks' settings (nx::game::set_settings), the NVN window and the host; read by the vsync
// thread, the presents and the engine hooks.
void set_frame_rate(int frame_rate, bool fast_forward, int fast_speed = Stepper::kFastForward);
void set_present_interval(int interval);
void set_display(Rate refresh, bool host_vsync, bool variable_refresh);
void set_follow_display(bool on);
// How fast the game runs against the console, for the sound to go with it: followed_rate over 60, 1 under a replay.
double followed_speed();
// A replay is running (nx::replay::active()): the Stepper takes grid times, not the clock's.
void set_fixed_time(bool on);
bool fixed_time();
Inputs inputs();
// The game's StepConfig now.
StepConfig step_config();

// Monotonic nanoseconds (std::chrono::steady_clock, as nx::plat::monotonic_ns).
uint64_t now_ns();
// Sleeps until `deadline` (now_ns()'s clock), to within a few tens of microseconds: a coarse sleep (a
// high-resolution waitable timer on Windows, whose plain sleeps are 1-16 ms), then yields for the rest.
void sleep_until(uint64_t deadline);

// The guest's present: waits until its flip (PresentPacer at guest_rate, when paced_presents). Any thread; the
// game presents from one. schedule_present then sleep_until is the same in two halves, for a present that hands its
// flip on first (the renderer shows the frame at it): the flip's time, or 0 when the present doesn't wait.
void pace_present();
uint64_t schedule_present();
// Whether each frame begins as late as it can (LateStart); off at first. Never where presents don't wait, under a replay,
// in fast forward, or with vsync on a display that doesn't follow the game: nothing would be newer there.
void set_late_start(bool on);
bool late_start();
// When the game goes on from the present scheduled for `flip` (its thread's, once for each): `flip`, or later.
uint64_t next_start(uint64_t flip);
// How much later than its flip the frame under way began (the steps' clock is without it: they go by the flips).
uint64_t start_delay_ns();
// The renderer: everything of the frame presented for `flip` is done. Any thread.
void frame_ready(uint64_t flip, uint64_t now);
// TOAD_PACING=off (for measuring: frame times, profiles): nothing waits for the guest's display. A present returns
// at once and signals the vsync event itself, so a game that waits for each vsync goes on as soon as it presented;
// the vsync thread keeps its ticks too. The logic still steps once a frame at 60 (the frame grid), so a frame does
// the same work as a paced one, only sooner.
bool unpaced();
// The vsync thread's loop: calls `signal(arg)` at each tick of guest_rate(), following changes of rate; a tick
// missed while the thread was held up is skipped, not signalled late in a burst. Never returns.
[[noreturn]] void run_vsync(void (*signal)(void*), void* arg);
// While the game stands still (paused, or its app away) nobody sees whether a tick comes to the microsecond: run_vsync
// then sleeps to each alone, and doesn't keep the processor awake for its last stretch. Any thread.
void rest(bool on);
// Whether run_vsync waits for a tick of `rate` to the microsecond. (Not above 250 Hz, unlocked's 1 ms: it matters less
// there than the processor time.)
bool precise_ticks(Rate rate);
// How long the main thread may wait for the renderer's work before it looks at the window and the controls again, in us.
// `to_menu_picture`: until the menu's next picture is due (ns, 0 or less: it is). Playing: a millisecond, for controls that
// are read soon. Standing still: a picture's length, but with the menu open only until shortly before its next picture, so
// that this one still shows what the player just did.
constexpr uint32_t main_wait_us(bool parked, bool away, bool menu_open, int64_t to_menu_picture) {
    if (!parked) return 1000;
    if (!menu_open || away) return 16'000;
    const int64_t us = to_menu_picture / 1000 - 1000;
    return us <= 1000 ? 1000 : us >= 16'000 ? 16'000 : uint32_t(us);
}

}  // namespace nx::pacing
