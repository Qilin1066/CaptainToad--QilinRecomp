// The 2 ms bridge at the edges of a gap in the sound (audio.hpp's AudioTransitions): a start, a
// trim of the queue, running dry and starting again, continuous sound left bit for bit, ramps
// across short callbacks. No device.
// (From Mario Kart: Double Dash!! QilinRecomp.)
#include "qilin/host/audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
}
int main() {
    using namespace qilin::host;
    for (unsigned rate : {32000u, 48000u}) {
        AudioTransitions t;
        t.set_rate(rate);
        const size_t ramp = rate / 500;
        std::vector<int16_t> data(2 * (ramp + 1), 12000);
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data[0] == 0 && data[2 * ramp] == 12000, "playback starts with a bounded fade from silence");
        std::fill(data.begin(), data.end(), int16_t(-12000));
        t.process(data.data(), ramp + 1, ramp + 1, true);
        check(data[0] == 12000 && data[2 * ramp] == -12000, "a queue trim bridges the old and new samples");
        bool smooth = true;
        for (size_t i = 1; i <= ramp; ++i) smooth &= std::abs(int(data[2 * i]) - data[2 * (i - 1)]) <= 24000 / int(ramp) + 1;
        check(smooth, "the trim does not create a full-amplitude sample jump");
        t.process(data.data(), 0, ramp + 1);
        check(data[0] == -12000 && data[2 * ramp] == 0, "running dry fades the last sample to actual silence");
        std::fill(data.begin(), data.end(), int16_t(8000));
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data[0] == 0 && data[2 * ramp] == 8000, "fresh sound resumes from silence without a click");
        for (size_t i = 0; i <= ramp; ++i) data[2 * i] = int16_t(i * 5), data[2 * i + 1] = int16_t(-int(i) * 7);
        const auto expected = data;
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data == expected, "continuous stereo samples pass through bit for bit");
        t.process(data.data(), 0, ramp);
        check(data[0] == expected[2 * ramp] && data[1] == expected[2 * ramp + 1],
              "steady playback remembers the last stereo frame for the gap fade");
        t.process(data.data(), 0, ramp);
        check(std::all_of(data.begin(), data.begin() + 2 * ramp, [](int16_t x) { return x == 0; }),
              "a silent callback clears every sample");
        std::fill(data.begin(), data.end(), int16_t(12000));
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data[0] == 0 && data[1] == 0 && data[2 * ramp] == 12000,
              "after a separate silent callback, the next fade starts from zero");
        // Boundaries and ramps can span callbacks shorter than the ramp.
        t.set_rate(rate);
        int16_t pair[2] = {10000, -10000};
        for (size_t i = 0; i <= ramp; ++i) {
            pair[0] = 10000; pair[1] = -10000;
            t.process(pair, 1, 1);
            check(pair[0] >= 0 && pair[1] == -pair[0], "a split ramp preserves stereo polarity");
        }
        check(pair[0] == 10000 && pair[1] == -10000, "a ramp finishes across short callbacks");

    }
    // The volume: a change (the mute when another window takes the focus) reaches the samples over
    // 10 ms, not in one step; full volume leaves them bit for bit.
    for (unsigned rate : {32000u, 48000u}) {
        AudioGain g;
        g.set_rate(rate);
        const size_t ramp = rate / 100;
        std::vector<int16_t> data(2 * (ramp + 8), 20000);
        for (size_t i = 0; i < ramp + 8; ++i) data[2 * i + 1] = -20000;
        auto copy = data;
        g.process(copy.data(), ramp + 8);
        check(copy == data, "full volume passes the samples as they are");
        g.set(0.0f);
        copy = data;
        for (size_t at = 0; at < ramp + 8; at += 7) g.process(copy.data() + 2 * at, std::min<size_t>(7, ramp + 8 - at));  // short callbacks
        bool smooth = copy[0] > 19000;
        for (size_t i = 1; i < ramp + 8; ++i)
            smooth &= copy[2 * i] <= copy[2 * (i - 1)] && copy[2 * (i - 1)] - copy[2 * i] <= 20000 / int(ramp) + 2 && copy[2 * i + 1] == -copy[2 * i];
        check(smooth, "muting fades over 10 ms, both channels alike, no step");
        check(copy[2 * ramp] == 0 && copy[2 * (ramp + 7)] == 0 && g.now() == 0.0f, "and is silent after it");
        g.set(0.5f);
        copy = data;
        g.process(copy.data(), ramp + 8);
        check(copy[0] > 0 && copy[0] < 200 && copy[2 * (ramp + 7)] == 10000, "unmuting rises to the volume over 5 ms (half way)");
        g.jump(0.25f);
        g.set(std::numeric_limits<float>::quiet_NaN());
        g.jump(std::numeric_limits<float>::quiet_NaN());
        copy = data;
        g.process(copy.data(), 1);
        check(copy[0] == 5000 && copy[1] == -5000, "a device opened takes the volume at once and ignores invalid gains");
        g.jump(0.0f);
        copy = data;
        g.process(copy.data(), ramp + 8);
        check(std::all_of(copy.begin(), copy.end(), [](int16_t x) { return x == 0; }), "steady mute clears every sample");
    }
    AudioBufferAhead cushion;
    const std::chrono::steady_clock::time_point zero{};
    check(cushion.ran_dry(40, zero) && cushion.extra_ms() == 20, "an underrun grows the cushion at the clock origin");
    check(cushion.calm(zero + AudioBufferAhead::kCalm) && cushion.extra_ms() == 10,
          "the first quiet interval is counted even when it started at the clock origin");
    std::printf("audio_transition_test: %d failures\n", failures);
    return failures ? 1 : 0;
}
