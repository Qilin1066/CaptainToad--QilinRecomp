// The 2 ms bridge at the edges of a gap in the sound (audio.hpp's AudioTransitions): a start, a
// trim of the queue, running dry and starting again, continuous sound left bit for bit, ramps
// across short callbacks. No device.
// (From Mario Kart: Double Dash!! QilinRecomp.)
#include "qilin/host/audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>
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
    // A device of a low rate: what lies above half its rate is gone before it is asked to play it, the rest is as it was.
    {
        AudioBandLimit limit;
        const auto level = [&](double hz) {  // what is left of a tone, in pieces as a device asks for them
            std::vector<float> tone(2 * 48000);
            for (size_t i = 0; i < 48000; ++i) tone[2 * i] = float(10000 * std::sin(6.283185307179586 * hz * double(i) / 48000));
            for (size_t at = 0; at < 48000; at += 480) limit.process(tone.data() + 2 * at, 480, 2);
            double sum = 0;
            for (size_t i = 24000; i < 48000; ++i) sum += double(tone[2 * i]) * double(tone[2 * i]);
            check(tone[2 * 47999 + 1] == 0, "the other side stays silent");
            return std::sqrt(sum / 24000) / (10000 / std::sqrt(2.0));
        };
        for (unsigned device : {16000u, 24000u, 32000u}) {
            limit.set(48000, device);
            check(!limit.idle() && std::fabs(level(1000) - 1) < 0.01 && level(device * 0.35) > 0.9, "below it the sound is as it was");
            check(level(device * 0.65) < 0.025, "above it a tone is gone");
        }
        for (unsigned device : {0u, 44100u, 48000u, 96000u, 192000u}) {
            limit.set(48000, device);
            check(limit.idle() && level(18000) > 0.999, "a device that can play it all gets it all");
        }
        limit.set(32000, 32000);
        check(limit.idle(), "nor is anything done where the rates are the same");
    }
    // Mono, balance and night mode.
    {
        AudioShaper s;
        s.set_rate(48000);
        std::vector<int16_t> data(2 * 4800);
        for (size_t i = 0; i < data.size() / 2; ++i) data[2 * i] = 20000, data[2 * i + 1] = -4000;
        auto copy = data;
        s.process(copy.data(), 4800);
        check(copy == data && s.idle(), "without a shape the samples pass as they are");
        s.set({.mono = true});
        s.process(copy.data(), 4800);
        bool smooth = true;
        for (size_t i = 1; i < 4800; ++i) smooth &= std::abs(copy[2 * i] - copy[2 * (i - 1)]) <= 20000 / 480 * 32;
        check(smooth && copy[2 * 4799] == 8000 && copy[2 * 4799 + 1] == 8000, "mono: both sides reach their middle in small steps");
        s.jump({.balance = 50});
        copy = data;
        s.process(copy.data(), 4800);
        check(copy[0] == 10000 && copy[1] == -4000, "balance to the right takes from the left only");
        s.jump({.balance = -100});
        copy = data;
        s.process(copy.data(), 4800);
        check(copy[0] == 20000 && copy[1] == 0, "all the way left: the right is silent");
        s.jump({.night = true});
        std::vector<int16_t> loud(2 * 48000), quiet(2 * 48000);
        for (size_t i = 0; i < 48000; ++i) {
            loud[2 * i] = loud[2 * i + 1] = i % 100 < 50 ? 32767 : -32768;
            quiet[2 * i] = quiet[2 * i + 1] = i % 100 < 50 ? 1000 : -1000;
        }
        s.process(loud.data(), 48000);
        check(std::abs(loud[2 * 47000]) > 10000 && std::abs(loud[2 * 47000]) < 16000, "night mode brings loud sound down");
        s.jump({.night = true});
        s.process(quiet.data(), 48000);
        check(std::abs(quiet[2 * 47000]) == 2000, "and quiet sound up");
        // A loud sound after a quiet moment: raised with it, it went past full scale for the first milliseconds.
        for (const size_t callback : {size_t(4800), size_t(480), size_t(441)}) {
            s.jump({.night = true});
            std::vector<float> onset(2 * 9600);
            for (size_t i = 0; i < 9600; ++i)
                onset[2 * i] = onset[2 * i + 1] = (i < 4810 ? 300.0f : 30000.0f) * std::sin(float(i) * 0.05f);
            const auto game = onset;
            for (size_t at = 0; at < 9600; at += callback) s.process(onset.data() + 2 * at, std::min(callback, 9600 - at));
            size_t flat = 0;
            for (size_t i = 0; i < onset.size(); ++i) flat += std::fabs(onset[i]) >= 32767.0f;
            check(flat == 0, "night mode doesn't cut a sudden loud sound off");
            check(onset[2 * 4700] == game[2 * 4700] * 2, "the quiet before it is raised");
        }
        // In floating point the shape and the volume round nothing.
        s.jump({.balance = 50});
        AudioGain low;
        low.jump(0.1f);
        std::vector<float> fine(2 * 480);
        for (size_t i = 0; i < 480; ++i) fine[2 * i] = 1001, fine[2 * i + 1] = -777;
        s.process(fine.data(), 480), low.process(fine.data(), 480);
        check(std::fabs(fine[900] - 50.05f) < 1e-3f && std::fabs(fine[901] + 77.7f) < 1e-3f, "a low volume keeps the fractions");
        std::vector<int16_t> six = {100, 200, 300, 400, 500, 700};
        s.jump({.mono = true});
        s.process(six.data(), 1, 6);
        check(six == std::vector<int16_t>({150, 150, 300, 400, 600, 600}), "5.1: the front and rear pairs, the centre left alone");
        s.jump({.mono = true});
        s.process(six.data(), 6, 1);
        check(six[0] == 150, "one channel has no sides");
    }
    {
        // A steady sound while the balance, mono, night mode and the volume are moved about: no step to be heard in it.
        AudioShaper shaper;
        AudioGain volume;
        std::vector<float> part;
        unsigned seed = 7;
        const auto next = [&](unsigned n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
        float last[2] = {8000, -2000}, step = 0;
        for (int k = 0; k < 4000; ++k) {
            if (next(6) == 0) shaper.set({next(2) != 0, next(2) != 0, int(next(201)) - 100});
            if (next(6) == 0) volume.set(float(next(101)) / 100.0f);
            const size_t frames = 1 + next(700);
            part.resize(frames * 2);
            for (size_t i = 0; i < frames; ++i) part[i * 2] = 8000, part[i * 2 + 1] = -2000;
            shaper.process(part.data(), frames);
            volume.process(part.data(), frames);
            for (size_t i = 0; i < part.size(); ++i) step = std::max(step, std::fabs(part[i] - std::exchange(last[i & 1], part[i])));
        }
        std::printf("the largest step while the sound's settings change: %.1f of 8000\n", double(step));
        check(step < 120, "changing the balance, mono, night mode and volume makes no steps");
    }
    // Ten minutes, reckoned: the game 0.5 % fast or slow with its display, the device at its own pace, pushes with the
    // sound thread's jitter; half way the game goes back to the console's speed (another display).
    for (const double speed : {1.005, 60.05 / 60, 59.94005994 / 60, 0.995}) {
        constexpr double kTarget = 40, kPiece = 10;  // ms
        constexpr double kEnd = 600'000;
        AudioQueue queue(size_t(48 * kTarget), size_t(48 * kTarget * 2));
        AudioSteering steering(kTarget);
        std::vector<int16_t> five(2 * 240), piece(2 * 600);
        double made = 0, push_at = 0, owed = 0, least = 1e9, most = 0, step = 0;
        size_t dropped = 0, dry = 0;
        uint32_t dice = 7;
        for (double now = 0; now < kEnd; now += kPiece) {
            const double game = now < kEnd / 2 ? speed : 1.0;
            while (push_at <= now) {
                const double ms = double(queue.size()) / 48;
                const size_t gone = queue.push(five.data(), 240);
                dropped += gone;
                double wanted;
                const double was = steering.ratio();
                if (steering.pushed(gone ? kTarget : ms, kTarget, game, wanted)) {
                    step = std::max(step, std::fabs(wanted - was));
                    steering.took(wanted);
                }
                made += 5 / game;
                dice = dice * 1'664'525 + 1'013'904'223;
                push_at = made + double(dice >> 16) / 65536 * 3;
            }
            owed += 48 * kPiece * steering.ratio();
            const size_t want = size_t(owed);
            owed -= double(want);
            bool ran_dry = false;
            queue.pull(piece.data(), want, ran_dry);
            dry += ran_dry;
            if (now > 1000) least = std::min(least, double(queue.size()) / 48), most = std::max(most, double(queue.size()) / 48);
        }
        std::printf("ten minutes at %.4f: %.1f to %.1f ms queued, %zu dropped, dry %zu times, speed at the end %.5f\n", speed, least,
                    most, dropped, dry, steering.ratio());
        check(!dropped && !dry, "the sound goes with the game for ten minutes: nothing dropped, never dry");
        check(least > kTarget - 25 && most < kTarget + 25, "... and never later or earlier than it was");
        check(step < 0.0003, "... with no step in its pitch");
        check(std::fabs(steering.ratio() - 1) < 0.001, "... and back at the console's speed");
    }
    AudioBufferAhead cushion;
    const std::chrono::steady_clock::time_point zero{};
    check(cushion.ran_dry(40, zero) && cushion.extra_ms() == 20, "an underrun grows the cushion at the clock origin");
    check(cushion.calm(zero + AudioBufferAhead::kCalm) && cushion.extra_ms() == 10,
          "the first quiet interval is counted even when it started at the clock origin");
    std::printf("audio_transition_test: %d failures\n", failures);
    return failures ? 1 : 0;
}
