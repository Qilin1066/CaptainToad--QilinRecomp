#include "nx/hid/vibration.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace nx::hid {

namespace {

uint32_t read32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint16_t read16(const uint8_t* p) {
    return uint16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

constexpr uint16_t kFormat = 3;
constexpr uint16_t kSamplingRate = 200;

float frequency(uint8_t code) {
    // 10 Hz times a power of two (the top three bits) times one of 32 steps of the octave above it.
    static const auto steps = [] {
        std::array<float, 32> values{};
        for (size_t i = 0; i < values.size(); ++i) values[i] = std::exp2(float(i) / 32.0f);
        return values;
    }();
    return float(10 << (code >> 5)) * steps[code & 0x1f];
}

}  // namespace

bool parse_vibration_file(std::span<const uint8_t> file, VibrationFile& out) {
    out = {};
    const size_t size = file.size();
    if (size < 8) return false;
    const uint8_t* p = file.data();
    VibrationFileInfo info{};
    info.metadata_size = read32(p);
    info.format_id = read16(p + 4);
    info.sampling_rate = read16(p + 6);
    if (info.metadata_size < 4 || info.format_id != kFormat || info.sampling_rate != kSamplingRate) return false;
    if (info.metadata_size >= 0xc) {
        if (size < 0x10) return false;
        info.is_loop = 1;
        info.loop_start = read32(p + 8);
        info.loop_end = read32(p + 0xc);
        if (info.loop_start > info.loop_end) return false;
        if (info.metadata_size >= 0x10) {
            if (size < 0x14) return false;
            info.loop_interval = int32_t(read32(p + 0x10));
            if (info.loop_interval < 0) return false;
        }
    }
    const uint64_t data_at = uint64_t(info.metadata_size) + 8;
    if (data_at > size) return false;
    info.data_size = read32(p + info.metadata_size + 4);
    info.sample_length = int32_t(info.data_size / 4);
    if (info.data_size % 4 != 0 || data_at + info.data_size > size) return false;
    if (info.is_loop) {
        if (info.loop_end > uint32_t(info.sample_length)) return false;
    } else {
        info.loop_start = 0;
        info.loop_end = uint32_t(info.sample_length);
        info.loop_interval = 0;
    }
    out = {info, p + data_at};
    return true;
}

VibrationValue decode_vibration_sample(const uint8_t s[4]) {
    return {float(s[0]) / 255.0f, frequency(s[1]), float(s[2]) / 255.0f, frequency(s[3])};
}

VibrationValue modulate(const VibrationValue& v, const VibrationModulation& m) {
    return {v.amplitude_low * m.gain_low, v.frequency_low * m.frequency_ratio_low, v.amplitude_high * m.gain_high,
            v.frequency_high * m.frequency_ratio_high};
}

VibrationValue mix(VibrationMixMode mode, std::span<const VibrationValue> inputs) {
    VibrationValue out = kVibrationNeutral;
    switch (mode) {
    case VibrationMixMode::None:
        break;
    case VibrationMixMode::MaxAmplitude: {
        float loudest = out.amplitude_low + out.amplitude_high;
        for (const VibrationValue& v : inputs) {
            const float amplitude = v.amplitude_low + v.amplitude_high;
            if (amplitude >= loudest) {
                loudest = amplitude;
                out = v;
            }
        }
        break;
    }
    case VibrationMixMode::MaxAmplitudePerSubband:
        for (const VibrationValue& v : inputs) {
            if (v.amplitude_low >= out.amplitude_low) out.amplitude_low = v.amplitude_low, out.frequency_low = v.frequency_low;
            if (v.amplitude_high >= out.amplitude_high)
                out.amplitude_high = v.amplitude_high, out.frequency_high = v.frequency_high;
        }
        break;
    case VibrationMixMode::AmplitudeSum: {
        if (inputs.empty()) break;
        float low = 0, high = 0, low_weighted = 0, high_weighted = 0;
        for (const VibrationValue& v : inputs) {
            low += v.amplitude_low;
            high += v.amplitude_high;
            low_weighted += v.amplitude_low * v.frequency_low;
            high_weighted += v.amplitude_high * v.frequency_high;
        }
        out.amplitude_low = low;
        out.amplitude_high = high;
        if (low > 0) out.frequency_low = low_weighted / low;
        if (high > 0) out.frequency_high = high_weighted / high;
        break;
    }
    }
    return out;
}

bool VibrationFilePlayer::load(std::span<const uint8_t> file) {
    *this = VibrationFilePlayer{};
    if (!parse_vibration_file(file, file_)) return false;
    loaded_ = true;
    loop_start_ = int(file_.info.loop_start);
    loop_end_ = int(file_.info.loop_end);
    loop_interval_ = file_.info.loop_interval;
    set_loop(file_.info.is_loop != 0);
    return true;
}

void VibrationFilePlayer::play() {
    if (loaded_ && file_.info.sample_length > 0) playing_ = true;
}

void VibrationFilePlayer::stop() {
    if (!loaded_) return;
    last_ = position_;
    playing_ = false;
}

void VibrationFilePlayer::set_loop(bool loop) {
    if (loaded_) loop_ = loop && loop_start_ < loop_end_;
}

void VibrationFilePlayer::set_position(int position) {
    if (loaded_)
        last_ = position_ = std::clamp(position, loop_ ? -loop_interval_ : 0, file_.info.sample_length);
}

VibrationValue VibrationFilePlayer::at(int position) const {
    if (!loaded_ || position < 0 || position >= file_.info.sample_length) return kVibrationNeutral;
    return decode_vibration_sample(file_.samples + size_t(position) * 4);
}

VibrationValue VibrationFilePlayer::next(const VibrationValue& current) {
    if (!loaded_) return kVibrationNeutral;
    if (!playing_) return current;
    VibrationValue v = current;
    if (loop_) {
        // Past the loop's end: a pause first (negative positions, silent) when it has an interval, then its start.
        if (position_ < -loop_interval_ || position_ >= loop_end_)
            position_ = loop_interval_ >= 1 ? -loop_interval_ : loop_start_;
    } else if (position_ >= file_.info.sample_length) {
        last_ = position_ = 0;
        playing_ = false;
        v = kVibrationNeutral;
    }
    // The pause is over: on to the loop's start.
    if (loop_ && last_ < 0 && position_ == 0) position_ = loop_start_;
    if (!playing_) return v;
    v = at(position_);
    last_ = position_++;
    return v;
}

}  // namespace nx::hid
