// Sound out: interleaved 16-bit stereo through an SDL audio stream on the
// default playback device. push() may be called from any thread.
//
// The sound waits in a queue of our own (AudioQueue), which the device's
// thread empties as it plays (SDL asks for what it needs: the stream itself
// holds next to nothing), so what is queued is known exactly, and it stays
// bounded whatever happens on either side:
// - The guest makes sound by the host's clock and the sound card plays it by
//   its own crystal; the two differ by up to a few hundred parts per million,
//   so a plain queue slowly fills (latency creeps up) or drains (gaps).
//   push() keeps it near the target by playing up to 0.5% faster or slower (a
//   pitch change far below hearing), steered by the queue's smoothed length.
// - Whenever one side stops for a moment (the game for a long disc read, the
//   sound device for a dropout under load) the queue is left longer by that
//   much once both run again, and at 0.5% that takes minutes to play off: heard
//   as sound that lags the picture. Past the cap, the oldest sound is dropped
//   down to the target: the time is already lost, and the lag isn't kept.
// - Run dry, it plays nothing until half the target's worth has gathered
//   again (at the start, the whole target), one gap rather than many small
//   ones, and no longer than it needs.
// - Each time it runs dry the target grows by 20 ms, to 200 ms at most
//   (AudioBufferAhead): a machine busy with other programs gets the cushion it
//   needs; 30 s without running dry takes 10 ms off again, down to the
//   latency asked for.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "qilin/host/playing_device.hpp"

struct SDL_AudioStream;

namespace qilin::host {

// The queue's rules, on their own (no device): a frame is channels() samples (left/right pairs by default).
class AudioQueue {
public:
    AudioQueue(size_t target_frames, size_t cap_frames) { set_limits(target_frames, cap_frames); }

    // Samples a frame (2 stereo, 6 for 5.1). A change empties the queue: what is queued has the old layout.
    unsigned channels() const { return ch_; }
    void set_channels(unsigned channels) {
        channels = std::clamp(channels, 1u, 8u);
        if (channels == ch_) return;
        ch_ = channels;
        data_.clear();
        clear();
    }

    size_t size() const { return queued_; }
    bool playing() const { return playing_; }
    void set_limits(size_t target_frames, size_t cap_frames) {
        const size_t limit = data_.max_size() / 8;
        target_ = std::clamp(target_frames, size_t{1}, limit);
        cap_ = std::clamp(cap_frames, target_, limit);
        if (queued_ > cap_) advance(queued_ - retain_frames());
    }

    // Add sound. Over the cap, the oldest goes, down to the target.
    size_t push(const int16_t* lr, size_t frames) {
        if (!frames) return 0;
        if (!lr || frames > data_.max_size() / ch_) return frames;
        size_t skip_input = 0, skip_queued = 0;
        if (frames > cap_ || queued_ > cap_ - frames) {
            const size_t retain = retain_frames();
            skip_input = frames - std::min(frames, retain);
            skip_queued = queued_ - (retain - (frames - skip_input));
        }
        lr += skip_input * ch_;
        frames -= skip_input;
        const size_t needed = queued_ - skip_queued + frames;
        if (needed > capacity()) {
            std::vector<int16_t> larger(std::min(cap_, std::max(needed, capacity() * 2)) * ch_);
            advance(skip_queued);
            size_t offset = 0;
            segments(queued_, [&](const int16_t* src, size_t n) {
                std::memcpy(larger.data() + offset * ch_, src, n * ch_ * sizeof(int16_t));
                offset += n;
            });
            data_.swap(larger);
            head_ = 0;
        } else {
            advance(skip_queued);
        }
        const size_t tail = wrap(head_ + queued_);
        const size_t first = std::min(frames, capacity() - tail);
        std::memcpy(data_.data() + tail * ch_, lr, first * ch_ * sizeof(int16_t));
        if (first < frames) std::memcpy(data_.data(), lr + first * ch_, (frames - first) * ch_ * sizeof(int16_t));
        queued_ = needed;
        return skip_queued + skip_input;
    }

    // Deliver up to two contiguous spans, oldest first. The sink consumes
    // the samples by return, without retaining pointers into the queue.
    template <class Sink>
    size_t drain(size_t frames, bool& ran_dry, Sink&& sink) {
        ran_dry = false;
        if (!frames) return 0;
        last_request_ = frames;
        if (!playing_) {
            // An oversized callback can exceed the queue's capacity after
            // a device change. Start with available audio in that case.
            const size_t cushion = resumed_ ? std::max(size_t{1}, target_ / 2) : target_;
            const size_t minimum = frames <= cap_ ? std::max(cushion, frames) : cushion;
            if (queued_ < minimum) return 0;
            playing_ = true;
        }
        const size_t count = std::min(frames, queued_);
        segments(count, sink);
        advance(count);
        if (count < frames) playing_ = false, resumed_ = true, ran_dry = true;
        return count;
    }

    size_t pull(int16_t* out, size_t frames, bool& ran_dry) {
        return drain(frames, ran_dry, [&](const int16_t* src, size_t n) {
            std::memcpy(out, src, n * ch_ * sizeof(int16_t));
            out += n * ch_;
        });
    }

    void clear() { last_request_ = head_ = queued_ = 0, playing_ = false, resumed_ = false; }

private:
    std::vector<int16_t> data_;
    size_t head_ = 0, queued_ = 0;  // in frames of ch_ samples
    unsigned ch_ = 2;
    size_t target_, cap_;
    size_t last_request_ = 0;

    size_t retain_frames() const {
        // A trim must leave enough to start the most recent callback.
        return last_request_ <= cap_ ? std::max(target_, last_request_) : target_;
    }
    bool playing_ = false;
    bool resumed_ = false;  // has run dry: the next start needs half the target

    size_t capacity() const { return data_.size() / ch_; }
    size_t wrap(size_t at) const { return at < capacity() ? at : at - capacity(); }

    void advance(size_t frames) {
        queued_ -= frames;
        head_ = queued_ ? wrap(head_ + frames) : 0;
    }

    template <class Sink>
    void segments(size_t count, Sink&& sink) const {
        if (!count) return;
        const size_t first = std::min(count, capacity() - head_);
        sink(data_.data() + head_ * ch_, first);
        if (first < count) sink(data_.data(), count - first);
    }
};

// The sound queued ahead of the device, beyond the latency asked for: grown when the queue runs dry
// (a busy machine: other programs, a slow disk), given back slowly while it doesn't. Pure, for the
// tests: AudioOut feeds it the dry runs and the time.
class AudioBufferAhead {
public:
    static constexpr double kGrowMs = 20, kShrinkMs = 10, kMostMs = 200;
    static constexpr std::chrono::seconds kCalm{30};
    // The extra on top of `base_ms` (the latency asked for), never past kMostMs in all.
    double extra_ms() const { return extra_ms_; }
    // A dry run seen at `now`: true if the extra grew.
    bool ran_dry(double base_ms, std::chrono::steady_clock::time_point now, uint64_t count = 1) {
        if (!count) return false;
        changed_at_ = now;
        const double grown = std::min(extra_ms_ + double(count) * kGrowMs, std::max(0.0, kMostMs - base_ms));
        if (grown <= extra_ms_) return false;
        extra_ms_ = grown;
        return true;
    }
    // Time going by without a dry run: true if the extra shrank (each kCalm, kShrinkMs).
    bool calm(std::chrono::steady_clock::time_point now) {
        if (extra_ms_ <= 0) return false;
        if (now - changed_at_ < kCalm) return false;
        changed_at_ = now;
        extra_ms_ = std::max(0.0, extra_ms_ - kShrinkMs);
        return true;
    }
private:
    double extra_ms_ = 0;
    std::chrono::steady_clock::time_point changed_at_{};
};

// (From Mario Kart: Double Dash!! and Billy Hatcher.) A gap or a queue trim changes the sample stream discontinuously. Bridge
// just that boundary over 2 ms; continuous sound passes through unchanged.
// Silence is explicit input too, so SDL's resampler
// advance through a gap instead of retaining old sound until playback resumes.
class AudioTransitions {
public:
    void set_rate(unsigned rate) {
        ramp_ = std::max(1u, rate / 500);
        remaining_ = 0;
        std::fill(std::begin(last_), std::end(last_), int16_t{0});
        sounding_ = false;
    }
    // `data` has room for frames stereo pairs; only the first `valid` pairs
    // need initialising. The rest become silence, with a short outgoing ramp.
    void process(int16_t* data, size_t valid, size_t frames, bool discontinuity = false, unsigned channels = 2) {
        if (!frames) return;
        const unsigned ch = std::clamp(channels, 1u, kMaxChannels);
        if (!discontinuity && !remaining_) {
            if (sounding_ && valid >= frames) {
                for (unsigned c = 0; c < ch; ++c) last_[c] = data[ch * (frames - 1) + c];
                return;
            }
            if (!sounding_ && !valid) {
                std::fill_n(data, frames * ch, int16_t{0});
                std::fill(std::begin(last_), std::end(last_), int16_t{0});
                return;
            }
        }
        for (size_t i = 0; i < frames; ++i) {
            const bool sounding = i < valid;
            int16_t raw[kMaxChannels] = {};
            for (unsigned c = 0; c < ch; ++c) raw[c] = sounding ? data[ch * i + c] : int16_t{0};
            if ((i == 0 && discontinuity) || sounding != sounding_) {
                for (unsigned c = 0; c < ch; ++c) offset_[c] = float(last_[c]) - raw[c];
                remaining_ = ramp_;
            }
            sounding_ = sounding;
            for (unsigned c = 0; c < ch; ++c) {
                const float v = raw[c] + (remaining_ ? offset_[c] * float(remaining_) / float(ramp_) : 0);
                data[ch * i + c] = last_[c] = static_cast<int16_t>(std::clamp(v, -32768.0f, 32767.0f));
            }
            if (remaining_) --remaining_;
        }
    }
    static constexpr unsigned kMaxChannels = 8;
private:
    unsigned ramp_ = 64, remaining_ = 0;
    int16_t last_[kMaxChannels] = {};
    float offset_[kMaxChannels] = {};
    bool sounding_ = false;
};

// The volume, and the mute while another window has the focus (settings), on the samples
// themselves, changed over 10 ms: SDL's stream gain jumps at once, and a jump in the middle of a
// waveform clicks as a gap's edge would (AudioTransitions). At full volume the samples pass as
// they are.
class AudioGain {
public:
    void set_rate(unsigned rate) { step_ = 1.0f / float(std::max(1u, rate / 100)); }
    void set(float gain) {
        if (!std::isnan(gain)) target_ = std::clamp(gain, 0.0f, 1.0f);
    }
    void jump(float gain) {
        if (!std::isnan(gain)) now_ = target_ = std::clamp(gain, 0.0f, 1.0f);
    }
    float now() const { return now_; }
    // `frames` frames of `channels` samples (left/right pairs by default).
    // T: int16_t, or float in the same units (AudioOut's: nothing is rounded, a low volume adds no noise).
    template <class T>
    void process(T* data, size_t frames, unsigned channels = 2) {
        if (now_ == 1.0f && target_ == 1.0f) return;
        const unsigned ch = std::max(channels, 1u);
        if (now_ == 0.0f && target_ == 0.0f) {
            std::fill_n(data, frames * ch, T{0});
            return;
        }
        size_t i = 0;
        for (; i < frames && now_ != target_; ++i) {
            now_ = now_ < target_ ? std::min(target_, now_ + step_) : std::max(target_, now_ - step_);
            for (unsigned c = 0; c < ch; ++c) data[ch * i + c] = scaled(data[ch * i + c], now_);
        }
        // The volume reached: the rest in one plain loop.
        const float gain = now_;
        if (gain != 1.0f)
            for (size_t k = i * ch; k < frames * ch; ++k) data[k] = scaled(data[k], gain);
    }
private:
    // Rounded: cut off towards 0, every sample lost up to a whole step, always inwards, which at a low volume is heard
    // as a rasp on quiet sounds.
    static int16_t scaled(int16_t sample, float gain) {
        const float v = float(sample) * gain;
        return static_cast<int16_t>(v + (v < 0 ? -0.5f : 0.5f));
    }
    static float scaled(float sample, float gain) { return sample * gain; }
    float now_ = 1.0f, target_ = 1.0f, step_ = 1.0f / 480;
};

// What the player asked of the finished mix (settings): one channel for both ears (a single earbud, hearing on one
// side), the sides' balance, and a night mode that brings loud moments down and quiet ones up. As the game mixed it
// by default: the samples then pass untouched.
struct AudioShape {
    bool mono = false, night = false;
    int balance = 0;  // -100 (left only) to 100 (right only)
    bool operator==(const AudioShape&) const = default;
};

// What a device of a low rate can't play, taken out before SDL makes its rate of the sound. SDL's resampler has no such
// filter: on a Bluetooth headset whose microphone is in use (16 or 24 kHz, "hands-free") everything above half its rate
// came back mirrored, as loud as it was. Eight poles at 0.42 of the device's rate; nothing is done for devices of 40 kHz
// and more (what is mirrored there lies above 17 kHz).
class AudioBandLimit {
public:
    void set(unsigned rate, unsigned device_rate) {
        const bool needed = device_rate && device_rate < 40000 && uint64_t{device_rate} * 100 < uint64_t{rate} * 95;
        if (!needed) device_rate = 0;
        if (rate == rate_ && device_rate == device_rate_) return;
        rate_ = rate, device_rate_ = device_rate;
        state_ = {};
        if (!needed) return;
        const double w = 2 * std::numbers::pi * 0.42 * double(device_rate) / double(rate), c = std::cos(w);
        for (size_t s = 0; s < kSections; ++s) {
            const double q = 1 / (2 * std::cos(std::numbers::pi * double(2 * s + 1) / double(4 * kSections)));
            const double alpha = std::sin(w) / (2 * q), a0 = 1 + alpha;
            sections_[s] = {(1 - c) / 2 / a0, -2 * c / a0, (1 - alpha) / a0};
        }
    }
    bool idle() const { return device_rate_ == 0; }
    void process(float* data, size_t frames, unsigned channels) {
        if (idle()) return;
        const size_t used = std::min<size_t>(channels, kChannels);
        for (size_t c = 0; c < used; ++c)
            for (size_t s = 0; s < kSections; ++s) {
                const Section& f = sections_[s];
                auto [z1, z2] = state_[c][s];
                for (size_t i = 0; i < frames; ++i) {
                    float& sample = data[i * channels + c];
                    const double x = double(sample), y = f.b * x + z1;
                    z1 = 2 * f.b * x - f.a1 * y + z2;
                    z2 = f.b * x - f.a2 * y;
                    sample = float(y);
                }
                // (Silence: not left to fade through numbers too small for the processor to be quick with.)
                state_[c][s] = {std::fabs(z1) < 1e-15 ? 0 : z1, std::fabs(z2) < 1e-15 ? 0 : z2};
            }
    }

private:
    static constexpr size_t kSections = 4, kChannels = 8;
    struct Section {
        double b, a1, a2;
    };
    unsigned rate_ = 0, device_rate_ = 0;
    std::array<Section, kSections> sections_{};
    std::array<std::array<std::pair<double, double>, kSections>, kChannels> state_{};
};

// AudioShape on the samples, a change taken over 10 ms as AudioGain's. Layouts: 1, 2, or 6 (FL FR FC LFE RL RR);
// in others only the first pair has sides.
class AudioShaper {
public:
    void set_rate(unsigned rate) {
        rate_ = std::max(rate, 1000u);
        step_ = 1.0f / float(rate_ / 100);
    }
    void set(const AudioShape& s) {
        const float b = float(std::clamp(s.balance, -100, 100)) / 100.0f;
        want_[kLeft] = std::min(1.0f, 1.0f - b);
        want_[kRight] = std::min(1.0f, 1.0f + b);
        want_[kMono] = s.mono ? 1.0f : 0.0f;
        want_[kNight] = s.night ? 1.0f : 0.0f;
    }
    void jump(const AudioShape& s) {
        set(s);
        std::copy(std::begin(want_), std::end(want_), std::begin(now_));
        level_ = 0;
        night_gain_ = 1;
    }
    bool idle() const {
        return now_[kLeft] == 1 && now_[kRight] == 1 && now_[kMono] == 0 && now_[kNight] == 0 &&
               std::equal(std::begin(want_), std::end(want_), std::begin(now_));
    }
    // T: int16_t, or float in the same units, as AudioGain's.
    template <class T>
    void process(T* data, size_t frames, unsigned channels = 2) {
        if (idle()) return;
        const unsigned ch = std::max(channels, 1u);
        const unsigned pairs = ch < 2 ? 0 : ch == 6 ? 2 : 1;
        for (size_t at = 0; at < frames; at += kBlock) {
            const size_t n = std::min(kBlock, frames - at);
            // The balance and mono move with every sample: block by block they went in steps of a fifteenth, a crackle
            // while the balance was moved.
            float was[kValues], by_sample[kValues];
            for (unsigned k = 0; k < kValues; ++k) {
                was[k] = now_[k];
                const float by = step_ * float(n);
                now_[k] = now_[k] < want_[k] ? std::min(want_[k], now_[k] + by) : std::max(want_[k], now_[k] - by);
                by_sample[k] = (now_[k] - was[k]) / float(n);
            }
            T* const block = data + at * ch;
            float from = night_gain_, to = 1.0f;
            if (now_[kNight] > 0) {
                // The level follows within 5 ms: a loud sound after a quiet moment went through them at twice its
                // height, cut off flat. The gain is down already where the sound (as far as it is known) would pass
                // full scale; only what is raised is held, not what the game made that loud.
                const float peak = peak_of(block, n * ch);
                to = 1.0f + (follow(peak, n) - 1.0f) * now_[kNight];
                const float next = at + n < frames ? peak_of(block + n * ch, std::min(kBlock, frames - at - n) * ch) : 0.0f;
                from = std::min(from, most_gain(peak));
                to = std::min(to, most_gain(std::max(peak, next)));
            }
            night_gain_ = to;
            for (size_t i = 0; i < n; ++i) {
                T* const f = block + i * ch;
                const float gain = from + (to - from) * float(i + 1) / float(n);
                const float done = float(i + 1);
                const float left = was[kLeft] + by_sample[kLeft] * done, right = was[kRight] + by_sample[kRight] * done,
                            mono = was[kMono] + by_sample[kMono] * done;
                float v[2 * 2] = {};  // (GCC 14 can't tell that `pairs` is the same in both loops)
                for (unsigned p = 0; p < pairs; ++p) {
                    const float l = f[p * 4], r = f[p * 4 + 1], middle = (l + r) * 0.5f;
                    v[p * 2] = (l + (middle - l) * mono) * left * gain;
                    v[p * 2 + 1] = (r + (middle - r) * mono) * right * gain;
                }
                if (gain != 1.0f)
                    for (unsigned c = 0; c < ch; ++c) f[c] = sample<T>(float(f[c]) * gain);
                for (unsigned p = 0; p < pairs; ++p) f[p * 4] = sample<T>(v[p * 2]), f[p * 4 + 1] = sample<T>(v[p * 2 + 1]);
            }
        }
    }
private:
    enum { kLeft, kRight, kMono, kNight, kValues };
    static constexpr size_t kBlock = 32;
    // Night mode: a third of the change in level over -20 dB, everything twice as loud. The level rises within 5 ms
    // and falls over half a second, so the gain doesn't pump with every note.
    static constexpr float kKnee = 0.1f, kMakeUp = 2.0f;
    template <class T>
    static T sample(float v) {
        v = std::clamp(v, -32768.0f, 32767.0f);
        if constexpr (std::is_same_v<T, float>) return v;
        else return static_cast<T>(v + (v < 0 ? -0.49f : 0.49f));
    }
    template <class T>
    static float peak_of(const T* data, size_t samples) {
        float peak = 0;
        for (size_t i = 0; i < samples; ++i) peak = std::max(peak, std::fabs(float(data[i])));
        return peak / 32768.0f;
    }
    static float most_gain(float peak) { return peak * kMakeUp > 0.99f ? std::max(0.99f / peak, 1.0f) : kMakeUp; }
    float follow(float now, size_t frames) {
        const float seconds = float(frames) / float(rate_);
        level_ += (now - level_) * std::min(1.0f, seconds / (now > level_ ? 0.005f : 0.5f));
        return level_ <= kKnee ? kMakeUp : kMakeUp * std::pow(level_ / kKnee, -2.0f / 3.0f);
    }
    unsigned rate_ = 48000;
    float step_ = 1.0f / 480, level_ = 0, night_gain_ = 1;
    float now_[kValues] = {1, 1, 0, 0}, want_[kValues] = {1, 1, 0, 0};
};

// The playback speed for a queue of `smoothed_ms` against `target_ms`: up to
// 0.5% faster when over, slower when under; 0.4% per target's worth of error,
// so 40 ms too much drains in about 10 s.
inline double audio_rate_ratio(double smoothed_ms, double target_ms) {
    if (!std::isfinite(smoothed_ms) || !std::isfinite(target_ms) || target_ms <= 0.0) return 1.0;
    const double err = (smoothed_ms - target_ms) / target_ms;
    return 1.0 + std::clamp(0.004 * err, -0.005, 0.005);
}

// The playback speed, push by push: the queue's own steering (audio_rate_ratio), on top of the speed the sound is known
// to come at. That one alone would leave a queue fed half a percent too fast more than full before it answered; it moves
// a hundredth of a percent a push, so a change of it (half a percent: a quarter second) is a glide and no step in pitch.
class AudioSteering {
public:
    explicit AudioSteering(double target_ms) : smoothed_ms_(target_ms) {}
    void refill(double target_ms) { smoothed_ms_ = target_ms; }                  // the queue emptied or trimmed
    void restart(double target_ms) { refill(target_ms), ratio_ = 1.0; }          // ... and the stream's speed its own
    double ratio() const { return ratio_; }                                      // as last given to the stream
    // A push onto `ms` queued: true with `wanted` when the stream is to be given another speed (then took()).
    bool pushed(double ms, double target_ms, double speed, double& wanted) {
        // Smoothed over about 50 pushes (a quarter second at 5 ms each): the drift is slow.
        smoothed_ms_ += (ms - smoothed_ms_) * 0.02;
        if (std::isfinite(speed)) speed_ += std::clamp(std::clamp(speed, 0.9, 1.1) - speed_, -0.0001, 0.0001);
        if (std::fabs(speed_ - speed) < 1e-9) speed_ = speed;
        wanted = speed_ * audio_rate_ratio(smoothed_ms_, target_ms);
        return std::fabs(wanted - ratio_) >= 0.0001;  // SDL rebuilds its resampler: not for every push
    }
    void took(double ratio) { ratio_ = ratio; }

private:
    double smoothed_ms_, ratio_ = 1.0, speed_ = 1.0;
};

class AudioOut {
public:
    // The sound queued ahead of the device, the latency it adds (settings: sound_latency): 40 ms
    // unless asked otherwise, never under what the device can be kept fed with (audio_limits).
    // (Billy Hatcher's [sound] latency.)
    static constexpr unsigned kDefaultLatencyMs = 40, kLeastLatencyMs = 10, kMostLatencyMs = 200;

    // Playback outages are reported and retried; the game keeps running. `device`: a playback
    // device by its name (Billy Hatcher's [sound] device); empty, one that isn't connected or
    // one that won't open: the system's default, which SDL follows when the system's changes.
    explicit AudioOut(std::string device = {}, unsigned latency_ms = kDefaultLatencyMs);
    // The playback devices' names, for the settings.
    static std::vector<std::string> playback_devices();
    struct PlaybackDevice {
        std::string name;
        int sample_rate = 0, channels = 0, period_frames = 0;
    };
    struct PlaybackInventory {
        std::string driver, error;
        PlaybackDevice automatic;
        std::vector<PlaybackDevice> devices;
    };
    static PlaybackInventory playback_inventory();
    ~AudioOut();
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    // Queue `frames` frames at `rate` Hz, each `channels` samples: 2 (left, right) or 6 (5.1: front left, front
    // right, centre, LFE, rear left, rear right). The stream is opened with that layout and SDL mixes it to the
    // device's own (a stereo device gets SDL's 5.1 downmix; a surround one each speaker). A change of layout
    // opens the stream again.
    void push(const int16_t* samples, size_t frames, unsigned rate, unsigned channels = 2);

    // Never waits: while the pushing thread opens a device (a Bluetooth headset takes half a second and more) the
    // new volume is taken at the next push.
    void set_volume(unsigned percent, bool muted = false);
    // Mono, balance and night mode (any thread, never waits: the device's thread takes it at its next piece).
    void set_shape(const AudioShape& shape);
    // How fast the sound comes against its own rate (1: as fast): it is played that much faster (AudioSteering).
    void set_speed(double speed) { speed_.store(speed, std::memory_order_relaxed); }

    // The device stopped (true) or playing again (iPadOS: an app sent to the
    // background). A device opened again meanwhile stays as asked.
    void set_paused(bool paused);
    // Tests: the device stops asking for sound, as an unplugged one does (the object isn't told).
    void stop_device_for_test();
    // SDL removed device `which` (its event watch, any thread): if the stream plays on it, the stream is opened
    // again at the next push, on the system's default (Toy Commander's).
    void device_removed(uint32_t which);
    // Tests: playing on the device asked for by name (not the system's default).
    // Tests: SDL's id of the device played on (0: none).
    uint32_t stream_device_for_test() const { return stream_device_.load(std::memory_order_acquire); }
    bool on_named_device_for_test() const { const std::lock_guard lock(device_mutex_); return stream_ && using_named_device_; }
    // Tests: the queue's limits set for a device that takes `period_ms` at a time, as after SDL moved
    // the stream to another device (push reads the device's own period again within half a second).
    void set_device_period_for_test(double period_ms);

    double target_ms() const { const std::lock_guard lock(device_mutex_); return target_ms_; }
    // Of target_ms(), what running dry has added (AudioBufferAhead).
    double buffer_ahead_ms() const { const std::lock_guard lock(device_mutex_); return ahead_.extra_ms(); }
    // The device's own buffer, played after the queue: a period, the sound it takes at a time (0: not known).
    double device_period_ms() const { const std::lock_guard lock(device_mutex_); return device_period_ms_; }
    // Asked for below what the device can be kept fed with: raised to target_ms() (for the log).
    bool latency_raised() const { const std::lock_guard lock(device_mutex_); return target_ms_ > double(latency_ms_); }

    // Since the last call (any thread): how much was queued on average and at
    // most, the playback speed, how often the queue ran dry, and how often and
    // how much of it was dropped for being over the cap.
    struct Stats {
        double average_ms = 0, max_ms = 0, ratio = 1, dropped_ms = 0;
        uint32_t pushes = 0, empty = 0, dropped = 0, callbacks = 0;
        uint32_t open_failures = 0, recoveries = 0;
        double outage_ms = 0;  // submitted sound discarded while no stream was available
    };
    Stats take_stats();

private:
    void feed(SDL_AudioStream* stream, int bytes);
    // device_mutex_ held, not the stream's lock: silent before it is stopped. Waited for so long at most, or for as long
    // as the device takes to ask three times.
    void fade_out(double at_most_ms);
    // Opening a device on a thread of its own (a Bluetooth headset waking up takes half a second and more, and push
    // is on the game's sound thread): push takes the stream over once it is there.
    struct Opening;
    std::unique_ptr<Opening> opening_;
    void run_opening(Opening& o);     // any thread: opens the device, touching nothing else of the object
    bool finish_opening(Opening& o);  // its stream taken over, or why there is none said; true: playing
    void open_aside(bool named_only);
    void collect_opening();           // the one under way, if it is done
    void look_for_preferred(uint64_t now);
    SDL_AudioStream* start_shared_stream(uint32_t device, unsigned channels, unsigned rate);
    void adopt_shared_stream(SDL_AudioStream* stream);  // construction or device_mutex_ held; no callback until resume
    void close();     // device_mutex_ held; destroy waits for the callback
    void unavailable(const char* reason, const std::string& detail);
    void mark_failed(const char* reason);
    void set_device_period(double period_ms);
    void apply_gain();
    void apply_limits();  // target and cap from the latency, the buffer-ahead and the period
    mutable std::mutex device_mutex_;  // pointer/lifecycle, then SDL stream lock
    std::string device_;                // asked for by name (empty: the default)
    unsigned latency_ms_ = kDefaultLatencyMs;  // asked for (kLeastLatencyMs to kMostLatencyMs)
    bool prefer_default_ = false;  // try the default once after a named device is lost
    bool using_named_device_ = false;
    bool audio_initialized_ = false, warned_ = false, paused_ = false;
    std::chrono::steady_clock::time_point retry_at_{};
    std::chrono::steady_clock::time_point stream_failed_at_{};  // the last stream that failed while playing
    // push's look for a device gone quiet: the callbacks seen, when they last moved, the last push.
    std::atomic<uint64_t> feeds_{0};
    uint64_t feeds_seen_ = 0;
    std::chrono::steady_clock::time_point fed_at_{}, pushed_at_{};
    std::chrono::steady_clock::time_point period_read_at_{};  // push's last look at the device's period
    std::atomic<bool> failed_{false};
    // The device the stream plays on (SDL's id; 0 with none). A device chosen by name and unplugged goes on taking
    // the sound and dropping it (SDL's zombie device), so its callback never stops: SDL says so only by an event.
    std::atomic<uint32_t> stream_device_{0};
    PlayingDevice playing_on_;  // its format, as its callbacks last had it (feed)
    uint32_t open_failures_ = 0, recoveries_ = 0;
    uint64_t outage_us_ = 0;

    SDL_AudioStream* stream_ = nullptr;
    std::atomic<SDL_AudioStream*> callback_stream_{nullptr};
    uint64_t preferred_probe_ns_ = 0;
    // Times in a row a listed preferred device failed to open, or opened and then went quiet (push's
    // look): its next look waits 1 s doubled that often (up to 32 s). Cleared only once it has played
    // for kPreferredHealthy, or when it leaves the list, so one that opens but never asks for sound
    // isn't taken back every two seconds.
    unsigned preferred_backoff_ = 0;
    std::chrono::steady_clock::time_point opened_at_{};  // the stream's adoption
    static constexpr std::chrono::seconds kPreferredHealthy{5};
    unsigned rate_ = 0;
    unsigned channels_ = 2;  // the stream's layout (push's)
    double target_ms_ = kDefaultLatencyMs, cap_ms_ = 2.0 * kDefaultLatencyMs, device_period_ms_ = 0;
    AudioSteering steering_{kDefaultLatencyMs};  // the pushing thread's own
    std::atomic<double> speed_{1.0};
    // SDL stream lock protects the queue, format and resampler state, including callbacks.
    std::atomic<float> gain_{1.0f};  // as asked for (set_volume, without a lock)
    float applied_gain_ = 1.0f;      // as given to gain_ramp_ (device_mutex_)
    AudioQueue queue_{0, 0};
    AudioTransitions transitions_;  // the gaps' edges ramped (feed)
    AudioGain gain_ramp_;           // applied_gain_ on the samples (feed)
    std::atomic<uint32_t> shape_{100};  // set_shape's: the balance + 100, then a bit for mono and one for night
    uint32_t applied_shape_ = 100;      // as shaper_ has it (feed)
    AudioShaper shaper_;                // on the samples, before the volume (feed)
    AudioBandLimit band_limit_;         // after the volume, for a device of a low rate (feed)
    unsigned device_rate_ = 0;          // the device's own (0: not known)
    bool discontinuity_ = false;    // the queue was trimmed: the next feed bridges it
    std::vector<int16_t> feeding_;  // the device thread's own
    std::vector<float> mixing_;     // and with shape and volume, as SDL gets it
    uint64_t sum_us_ = 0, dropped_us_ = 0;
    uint32_t max_us_ = 0, pushes_ = 0, dropped_ = 0;
    std::atomic<uint32_t> empty_{0}, callbacks_{0};
    std::atomic<uint64_t> dry_runs_{0};  // all time (empty_ is since the last stats)
    uint64_t dry_seen_ = 0;              // push's
    AudioBufferAhead ahead_;             // device_mutex_
};

// The queue's target and cap for the latency asked for and the device's period
// (0: not known). The device takes a period at a time, and the game's sound
// comes 5 ms at a time with the game thread's jitter on top, so the target is
// at least twice a period and 10 ms: less, and the queue runs dry before each
// read. The cap leaves room for a burst: twice the target, at least 20 ms over.
// (Billy Hatcher's.)
struct AudioLimits {
    double target_ms, cap_ms;
};
inline AudioLimits audio_limits(double latency_ms, double period_ms) {
    const double max_target = std::numeric_limits<double>::max() / 2.0;
    const double period = 2.0 * period_ms + 10.0;
    const double request = std::isfinite(latency_ms) ? std::clamp(latency_ms, 0.0, max_target) : AudioOut::kDefaultLatencyMs;
    const double target = std::max(request, std::isfinite(period) ? std::clamp(period, 10.0, max_target) : 10.0);
    return {target, std::max(2.0 * target, target + 20.0)};
}

}  // namespace qilin::host
