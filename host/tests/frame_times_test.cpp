// FrameTimes (averages, lows, the rolling window), the sound queue's steering,
// and the retrace rate chosen for a display.
#include "qilin/host/display_names.hpp"
#include "qilin/host/frame_times.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/pacing.hpp"
#include "qilin/host/refresh_rate.hpp"
#include "qilin/host/viewport.hpp"

#include <cmath>
#include <array>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <vector>

using qilin::host::FrameTimes;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
static bool near(double a, double b) { return std::fabs(a - b) < 1e-3; }

int main() {
    {
        using namespace qilin::host;
        std::vector<std::string> names{"Monitor", "Monitor", "Monitor (2)", "Monitor", "", "Display", "Display (2)"};
        number_display_names(names);
        check(names == std::vector<std::string>{"Monitor", "Monitor (3)", "Monitor (2)", "Monitor (4)",
                                                 "Display", "Display (3)", "Display (2)"},
              "nameless and duplicate displays have unique selectable names");
        std::vector<std::string> graphics{"GPU", "GPU", "GPU (2)", "", "Graphics device", ""};
        number_display_names(graphics, "Graphics device");
        check(graphics == std::vector<std::string>{"GPU", "GPU (3)", "GPU (2)", "Graphics device",
                                                   "Graphics device (2)", "Graphics device (3)"},
              "duplicate graphics devices get unique labels without hiding literal driver names");
        const auto centre = picture_viewport(8, 8, 0.55f, 0);
        check(centre.x == 2 && centre.y == 0 && centre.w == 4 && centre.h == 8,
              "the rounded picture is centered on whole pixels");
        const auto scaled = picture_viewport(1920, 1080, 4.0f / 3, 240);
        check(scaled.x == 320 && scaled.y == 60 && scaled.w == 1280 && scaled.h == 960,
              "whole-number scale uses the largest console picture that fits");
        const auto even = picture_viewport(2001, 1127, 2000.0f / 1126, 0, 1126);
        check(even.w == 2000 && even.h == 1126, "a frame a line short of its place is shown pixel for pixel");
        const auto tiny = picture_viewport(1, 400, std::numeric_limits<float>::max(), UINT32_MAX);
        check(tiny.w == 1 && tiny.h == 1 && tiny.y == 199, "a narrow target gets a nonempty bounded viewport");
        const auto unknown = picture_aspect(std::numeric_limits<float>::quiet_NaN(), 400, 300);
        check(near(unknown, 4.0 / 3) && picture_aspect(-1, 0, 0) == 1,
              "an invalid picture aspect falls back to the source dimensions");
        check(picture_size_fits(640, 480, 4096) && !picture_size_fits(0, 480, 4096) &&
              !picture_size_fits(4097, 480, 4096), "uploads must fit the device and have pixels in both dimensions");
        check(next_vblank(100, 400, 100) == 200, "a future vblank reference cannot return the current boundary");
        check(next_vblank(101, 400, 100) == 200 && next_vblank(99, 400, 100) == 100,
              "a future reference preserves the refresh phase on either side of a boundary");
        constexpr auto maximum = std::numeric_limits<uint64_t>::max();
        check(next_vblank(maximum - 1, maximum - 51, 10) == maximum,
              "a scheduled vblank cannot wrap the clock");
    }

    FrameTimes t;
    check(t.summary().frames == 0 && t.summary().fps == 0, "empty");
    t.add(std::nan(""));
    t.add(0);
    t.add(-1);
    t.add(std::numeric_limits<double>::denorm_min());
    t.add(std::numeric_limits<double>::infinity());
    t.add(std::numeric_limits<double>::max());
    check(t.size() == 0, "invalid frame times cannot poison the summary");

    // 990 frames at 16 ms and 10 at 50 ms: the 1% low is exactly the 50 ms frames.
    for (int i = 0; i < 990; ++i) t.add(16.0);
    for (int i = 0; i < 10; ++i) t.add(50.0);
    auto s = t.summary();
    check(s.frames == 1000, "count");
    check(near(s.average_ms, (990 * 16.0 + 500.0) / 1000.0), "average");
    check(near(s.low1_fps, 20.0), "1% low");
    check(near(s.low01_fps, 20.0), "0.1% low");
    check(near(s.worst_ms, 50.0), "worst");
    check(s.p95_ms == 16.0 && s.p99_ms == 16.0, "frame time percentiles use nearest ranks");
    check(t.summary(20.0).over_budget == 10 && t.summary(50.0).over_budget == 0 &&
              t.summary(20.0).over_budget == 10 && t.summary().over_budget == 0,
          "changing the frame budget refreshes the count and equality stays within budget");

    t.clear();
    for (int i = 0; i < 990; ++i) t.add(16.0);
    for (int i = 0; i < 9; ++i) t.add(20.0);
    t.add(100.0);
    s = t.summary();
    check(near(s.low01_fps, 10.0) && near(s.low1_fps, 10000.0 / 280.0) && near(s.worst_ms, 100.0),
          "two different sets of slow frames give their own lows");

    // Histories at both ends of the refresh-rate range cover the same playing time.
    t.clear();
    for (int i = 0; i < 800; ++i) t.add(32.0);
    check(t.summary().frames == 625 && near(t.summary().fps, 31.25), "a slow run expires old samples at twenty seconds");
    t.clear();
    t.add(150.0);
    for (int i = 0; i < 4999; ++i) t.add(4.0);
    check(t.summary().frames == 5000 && near(t.summary().worst_ms, 150.0),
          "a fast run keeps every sample ending in the last twenty seconds");
    t.add(4.0);
    s = t.summary();
    check(s.frames == 5000 && near(s.fps, 250.0) && near(s.low01_fps, 250.0) && near(s.worst_ms, 4.0),
          "the stall expires at the same twenty-second boundary at high refresh");
    check(t.recent(3) == std::vector<float>(3, 4.0f), "recent reads the duration-trimmed ring");

    t.clear();
    for (size_t i = 0; i < FrameTimes::kWindow + 4; ++i) t.add(0.5);
    check(t.summary().frames == FrameTimes::kWindow && near(t.summary().fps, 2000.0),
          "unlimited rendering still has a fixed sample cap");
    t.clear();
    for (size_t i = 0; i < FrameTimes::kWindow - 1; ++i) t.add(0.5);
    t.add(0.75);
    t.add(1);
    t.add(1.25);
    check(t.recent(4) == std::vector<float>{0.5f, 0.75f, 1.0f, 1.25f},
          "recent keeps its order across both spans of a wrapped timing ring");

    t.clear();
    for (size_t i = 0; i < FrameTimes::kWindow + 127; ++i)
        t.add(0.5 + double((i * 317) % 32) / 64.0);
    auto sorted = t.recent(FrameTimes::kWindow);
    std::sort(sorted.begin(), sorted.end(), std::greater<float>());
    const auto rate_of = [&](size_t count) {
        double taken = 0;
        for (size_t i = 0; i < count; ++i) taken += sorted[i];
        return double(count) * 1000.0 / taken;
    };
    s = t.summary();
    check(s.frames == FrameTimes::kWindow && near(s.low1_fps, rate_of(s.frames / 100)) &&
              near(s.low01_fps, rate_of(s.frames / 1000)) && s.worst_ms == sorted.front(),
          "a wrapped timing window with repeated values agrees with the fully sorted reference");
    check(s.p95_ms == sorted[s.frames / 20] && s.p99_ms == sorted[s.frames / 100] &&
              s.changes == FrameTimes::kWindow - 1,
          "wrapped frame percentiles and adjacent interval counts agree with the reference");

    // One bad frame in a few: the 0.1% low takes at least one frame.
    t.clear();
    for (int i = 0; i < 9; ++i) t.add(10.0);
    t.add(40.0);
    s = t.summary();
    check(near(s.low01_fps, 25.0) && near(s.low1_fps, 25.0), "small sample lows");

    const auto r = t.recent(3);
    check(r.size() == 3 && r[0] == 10.0f && r[2] == 40.0f, "recent, oldest first");
    check(t.recent(100).size() == 10, "recent clamps");
    std::array<float, 3> graph;
    const auto graph_samples = t.recent(graph);
    check(graph_samples.data() == graph.data() && graph_samples.size() == 3 && graph[0] == 10.0f && graph[2] == 40.0f,
          "the graph fills caller-owned storage, oldest first");
    t.clear();
    check(t.recent(graph).empty(), "an empty timing window leaves the graph empty");
    t.add(10);
    t.add(12);
    t.break_sequence();
    t.add(24);
    t.add(29);
    s = t.summary(16.67);
    check(s.changes == 2 && near(s.mean_change_ms, 3.5) && near(s.worst_change_ms, 5) && s.over_budget == 2,
          "pause boundaries omit cross-sequence jitter while keeping legitimate frame intervals");

    // The sound queue's steering: on target plays at 1x; over plays faster,
    // under slower; never beyond 0.5%.
    using qilin::host::audio_rate_ratio;
    check(near(audio_rate_ratio(40, 40), 1.0), "sound on target");
    check(audio_rate_ratio(80, 40) > 1.0 && near(audio_rate_ratio(80, 40), 1.004), "sound over target");
    check(audio_rate_ratio(0, 40) < 1.0 && near(audio_rate_ratio(0, 40), 0.996), "sound under target");
    check(near(audio_rate_ratio(1000, 40), 1.005) && near(audio_rate_ratio(-1000, 40), 0.995), "sound speed bounded");

    // The sound queue itself (frames of left and right; 40 aimed for, 80 the cap).
    {
        using qilin::host::AudioQueue;
        AudioQueue restart(40, 80);
        std::vector<int16_t> block(140, 7), result(240, -1);
        bool missed = false;
        restart.push(block.data(), 45);
        check(restart.pull(result.data(), 60, missed) == 0 && !missed && restart.size() == 45,
              "audio restarts only once it can fill a normal device request");
        restart.push(block.data(), 15);
        check(restart.pull(result.data(), 60, missed) == 60 && !missed && result[119] == 7,
              "the next complete request plays without underrunning");
        restart.clear();
        restart.push(block.data(), 45);
        check(restart.pull(result.data(), 120, missed) == 45 && missed,
              "a request larger than the cap still plays the available frames");

        AudioQueue wrap(4, 8);
        const int16_t distinct[] = {1,-1,2,-2,3,-3,4,-4,5,-5,6,-6,7,-7,8,-8,9,-9,10,-10,11,-11,12,-12};
        wrap.push(distinct, 8);
        wrap.pull(result.data(), 6, missed);
        wrap.push(distinct + 16, 4);
        check(wrap.pull(result.data(), 6, missed) == 6 &&
              std::equal(result.begin(), result.begin() + 12, distinct + 12),
              "wrapped audio keeps both channels and FIFO order");
        wrap.clear();
        wrap.push(distinct, 3);
        check(wrap.push(nullptr, 4) == 4 && wrap.push(distinct, std::numeric_limits<size_t>::max()) ==
              std::numeric_limits<size_t>::max() && wrap.size() == 3,
              "invalid audio batches leave queued frames intact");
        check(wrap.push(distinct + 6, 9) == 8 && wrap.pull(result.data(), 4, missed) == 4 &&
              std::equal(result.begin(), result.begin() + 8, distinct + 16),
              "overflow retains the newest complete stereo frames");
        AudioQueue q(40, 80);
        std::vector<int16_t> in(400), out(400);
        for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<int16_t>(i);
        bool dry = false;
        // Nothing plays until the target's worth has gathered.
        check(q.push(in.data(), 30) == 0 && q.pull(out.data(), 10, dry) == 0 && !dry && !q.playing(), "sound waits for its cushion");
        check(q.push(in.data() + 60, 10) == 0 && q.pull(out.data(), 10, dry) == 10 && !dry && q.playing(), "sound starts at the target");
        check(out[0] == 0 && out[1] == 1 && out[19] == 19 && q.size() == 30, "sound comes out oldest first");
        // Steady: 5 in, 5 out, nothing lost and nothing dry.
        size_t dropped = 0, dries = 0;
        for (int i = 0; i < 1000; ++i) {
            dropped += q.push(in.data(), 5);
            q.pull(out.data(), 5, dry);
            dries += dry;
        }
        check(dropped == 0 && dries == 0 && q.size() == 30, "a steady sound queue keeps its length");
        // The device stops for a while (a dropout): the queue passes the cap once and comes back
        // to the target, instead of staying that much longer.
        dropped = 0;
        for (int i = 0; i < 20; ++i) dropped += q.push(in.data(), 5);
        check(dropped == 90 && q.size() == 40, "sound over the cap is dropped to the target");
        // The game stops for a while: the queue runs dry once, plays nothing until the cushion is
        // back, and a burst that catches up is cut to the target.
        size_t got = 0;
        dries = 0;
        for (int i = 0; i < 20; ++i) got += q.pull(out.data(), 5, dry), dries += dry;
        check(dries == 1 && !q.playing() && q.size() == 0, "the sound queue runs dry once");
        check(q.push(in.data(), 19) == 0 && q.pull(out.data(), 5, dry) == 0 && !dry && q.push(in.data(), 1) == 0 && q.pull(out.data(), 5, dry) == 5 && !dry, "after a gap, half the cushion first");
        dropped = 0;
        for (int i = 0; i < 20; ++i) dropped += q.push(in.data(), 5);
        check(q.size() <= 80 && dropped > 0 && q.pull(out.data(), 5, dry) == 5, "a catching-up burst is cut to the target");
        (void)got;
    }


    // The retrace rate for a display (pacing.hpp): the console's own 59.94 Hz unless the display's
    // refresh is a whole multiple of it to within half a percent, when the display's is followed.
    {
        using qilin::host::retrace_rate;
        const auto free_running = [](const qilin::host::RetraceRate& x) { return !x.locked && x.num == 60000 && x.den == 1001; };
        check(near(retrace_rate(0, 0, true, false).hz(), 59.94005994), "no display known: 59.94 Hz by the clock");
        check(free_running(retrace_rate(0, 0, true, false)), "and not locked");
        auto rr = retrace_rate(60000, 1001, true, false);
        check(rr.locked && rr.every == 1 && rr.num == 60000 && rr.den == 1001, "a 59.94 Hz display: one frame a refresh");
        rr = retrace_rate(60, 1, true, false);
        check(rr.locked && rr.every == 1 && near(rr.hz(), 60.0), "a 60 Hz display: followed, a thousandth fast");
        rr = retrace_rate(59951, 1000, true, false);
        check(rr.locked && rr.every == 1 && near(rr.hz(), 59.951), "a display a little off its nominal rate is followed exactly");
        rr = retrace_rate(120000, 1001, true, false);
        check(rr.locked && rr.every == 2 && near(rr.hz(), 59.94005994), "119.88 Hz: every second refresh");
        rr = retrace_rate(120, 1, true, false);
        check(rr.locked && rr.every == 2 && near(rr.hz(), 60.0), "120 Hz: every second refresh");
        rr = retrace_rate(180, 1, true, false);
        check(rr.locked && rr.every == 3, "180 Hz: every third");
        rr = retrace_rate(240, 1, true, false);
        check(rr.locked && rr.every == 4 && near(rr.hz(), 60.0), "240 Hz: every fourth");
        rr = retrace_rate(239760, 1000, true, false);
        check(rr.locked && rr.every == 4 && near(rr.hz(), 59.94), "239.76 Hz: every fourth");
        check(retrace_rate(360, 1, true, false).every == 6 && retrace_rate(480, 1, true, false).every == 8, "360 and 480 Hz");
        // Not multiples: the game keeps its own rate (frames land unevenly; fullscreen looks for a mode that is one).
        for (uint32_t hz : {50u, 72u, 75u, 85u, 90u, 100u, 144u, 165u, 170u, 200u, 250u, 500u})
            check(free_running(retrace_rate(hz, 1, true, false)), "a refresh that isn't a multiple of 59.94 Hz: the console's own rate");
        check(free_running(retrace_rate(59500, 1000, true, false)) && free_running(retrace_rate(60400, 1000, true, false)),
              "more than half a percent off isn't followed (the game's speed would show)");
        check(retrace_rate(59700, 1000, true, false).locked && retrace_rate(60250, 1000, true, false).locked, "within it is");
        check(free_running(retrace_rate(60, 1, false, false)) && free_running(retrace_rate(120, 1, false, false)), "without vsync: the console's own rate");
        check(free_running(retrace_rate(144, 1, true, true)) && free_running(retrace_rate(60, 1, true, true)),
              "a variable-refresh display follows the game: the console's own rate");
        check(free_running(retrace_rate(60, 0, true, false)), "a refresh with no denominator is no refresh");
        using qilin::host::DisplayRefresh;
        using qilin::host::display_refresh;
        const auto exact = display_refresh(60000, 1001, 59.94);
        check(exact.num == 60000 && exact.den == 1001 && exact == DisplayRefresh{120000, 2002} &&
                  exact != display_refresh(0, 0, 59.94),
              "exact and equivalent display fractions are preserved independently of the millihertz fallback");
        check(display_refresh(0, 0, std::numeric_limits<double>::infinity()) == DisplayRefresh{} &&
                  display_refresh(0, 0, 1e100) == DisplayRefresh{},
              "nonfinite and out-of-range refresh values are unknown");
        using qilin::host::even_refresh;
        check(even_refresh(59.94) && even_refresh(60.0) && even_refresh(119.88) && even_refresh(120.0) && even_refresh(240.0) &&
                  !even_refresh(144.0) && !even_refresh(165.0) && !even_refresh(75.0) && !even_refresh(50.0) && !even_refresh(30.0),
              "the modes fullscreen counts as even");
    }

    // When a picture drawn now is seen (pacing.hpp): the first vblank after it.
    {
        using qilin::host::next_vblank;
        const uint64_t p = 8333333;  // 120 Hz
        check(next_vblank(1000, 0, p) == p && next_vblank(p - 1, 0, p) == p && next_vblank(p, 0, p) == 2 * p,
              "the next vblank after now (one at this instant has gone)");
        check(next_vblank(10 * p + 5, 3 * p, p) == 11 * p && next_vblank(100, 3 * p, p) == p, "from any one vblank's time, later or earlier than now");
        check(next_vblank(12345, 999, 0) == 12345, "no period known: now");
    }

    if (failures) return EXIT_FAILURE;
    std::puts("frame_times_test: ok");
    return EXIT_SUCCESS;
}
