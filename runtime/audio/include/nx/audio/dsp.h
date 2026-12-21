// Sample decoding and the per-voice signal steps of the renderer, on their own so they can be tested exactly.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "nx/audio/wire.h"

namespace nx::audio::dsp {

// ---- DSP-ADPCM ---------------------------------------------------------------------------------------------------
// 8-byte frames: a header byte (predictor index in the high nibble, scale exponent in the low one) and 14 signed
// 4-bit samples, high nibble first. Each sample is
//   clamp16((nibble << scale << 11) + 1024 + c0 * h1 + c1 * h2) >> 11)
// with the predictor's two coefficients (Q11) and the two previous output samples.
constexpr int kAdpcmFrameBytes = 8;
constexpr int kAdpcmFrameSamples = 14;

struct AdpcmCoefficients {
    int16_t c[16];  // 8 predictors, two coefficients each
};
struct AdpcmHistory {
    int16_t h1 = 0, h2 = 0;
};

// The bytes a buffer of `samples` ADPCM samples takes.
constexpr uint64_t adpcm_bytes(uint64_t samples) {
    return samples / kAdpcmFrameSamples * kAdpcmFrameBytes +
           (samples % kAdpcmFrameSamples ? 1 + (samples % kAdpcmFrameSamples + 1) / 2 : 0);
}

inline int16_t clamp16(int64_t v) { return static_cast<int16_t>(std::clamp<int64_t>(v, -32768, 32767)); }

inline int16_t mixed_pcm16(float value) {
    if (!std::isfinite(value)) return 0;
    return static_cast<int16_t>(std::lrint(std::clamp(value, -32768.0f, 32767.0f)));
}

// Sample `index` (counted from the start of `data`) given the history before it; the history moves on.
inline int16_t adpcm_sample(const uint8_t* data, uint64_t size, uint64_t index, const AdpcmCoefficients& coef,
                            AdpcmHistory& h) {
    const uint64_t frame = index / kAdpcmFrameSamples, nibble = index % kAdpcmFrameSamples;
    const uint64_t at = frame * kAdpcmFrameBytes + 1 + nibble / 2;
    if (at >= size) return 0;
    const uint8_t header = data[frame * kAdpcmFrameBytes];
    const int scale = header & 15, predictor = (header >> 4) & 7;
    int n = (data[at] >> (nibble & 1 ? 0 : 4)) & 15;
    if (n >= 8) n -= 16;
    const int64_t v = ((static_cast<int64_t>(n) * (int64_t{1} << scale)) << 11) + 1024 +
                      int64_t{coef.c[predictor * 2]} * h.h1 + int64_t{coef.c[predictor * 2 + 1]} * h.h2;
    const int16_t s = clamp16(v >> 11);
    h.h2 = h.h1;
    h.h1 = s;
    return s;
}

// Decodes samples [first, first + out.size()) of a buffer, the history being that before `first`.
inline void adpcm_decode(const uint8_t* data, uint64_t size, uint64_t first, const AdpcmCoefficients& coef,
                         AdpcmHistory& h, std::span<int16_t> out) {
    for (size_t k = 0; k < out.size(); k++) out[k] = adpcm_sample(data, size, first + k, coef, h);
}

// ---- PCM ---------------------------------------------------------------------------------------------------------
constexpr uint32_t sample_bytes(wire::SampleFormat f) {
    switch (f) {
    case wire::SampleFormat::PcmInt8: return 1;
    case wire::SampleFormat::PcmInt16: return 2;
    case wire::SampleFormat::PcmInt24: return 3;
    case wire::SampleFormat::PcmInt32:
    case wire::SampleFormat::PcmFloat: return 4;
    default: return 0;
    }
}

// One PCM sample as a float in the PCM16 range (the mix buffers' scale).
inline float pcm_sample(const uint8_t* p, wire::SampleFormat f) {
    switch (f) {
    case wire::SampleFormat::PcmInt8: return static_cast<float>(static_cast<int8_t>(p[0])) * 256.0f;
    case wire::SampleFormat::PcmInt16: {
        int16_t s;
        std::memcpy(&s, p, 2);
        return s;
    }
    case wire::SampleFormat::PcmInt24: {
        const uint32_t w = uint32_t{p[0]} << 8 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 24;
        return static_cast<float>(static_cast<int32_t>(w) >> 8) / 256.0f;
    }
    case wire::SampleFormat::PcmInt32: {
        int32_t s;
        std::memcpy(&s, p, 4);
        return static_cast<float>(static_cast<double>(s) / 65536.0);
    }
    case wire::SampleFormat::PcmFloat: {
        float s;
        std::memcpy(&s, p, 4);
        return s * 32768.0f;
    }
    default: return 0;
    }
}

// ---- resampling --------------------------------------------------------------------------------------------------
// The source position moves in 32.32 fixed point. Each output sample is a 4-point cubic (Catmull-Rom) between the
// middle two of four consecutive source samples.
inline float cubic(float y0, float y1, float y2, float y3, float t) {
    const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
    const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c = -0.5f * y0 + 0.5f * y2;
    return ((a * t + b) * t + c) * t + y1;
}

constexpr int kResampleHistory = 4;  // source samples carried from one frame to the next

// The source samples a frame of `out_count` needs from position `fraction` (0..2^32) at `step` per output sample.
constexpr uint64_t resample_need(uint64_t fraction, uint64_t step, uint32_t out_count) {
    return (fraction + step * out_count) >> 32;
}

// `src` holds kResampleHistory carried samples, then resample_need(...) new ones. Writes `out`; returns the new
// fraction. The last kResampleHistory samples of `src` are the next frame's history.
inline uint64_t resample(std::span<const float> src, uint64_t fraction, uint64_t step, std::span<float> out) {
    uint64_t pos = fraction;
    for (size_t k = 0; k < out.size(); k++, pos += step) {
        const size_t i = static_cast<size_t>(pos >> 32);
        const float t = static_cast<float>(static_cast<double>(pos & 0xFFFFFFFFu) / 4294967296.0);
        out[k] = cubic(src[i], src[i + 1], src[i + 2], src[i + 3], t);
    }
    return pos & 0xFFFFFFFFu;
}

// ---- filters and ramps -------------------------------------------------------------------------------------------
struct BiquadState {
    float s0 = 0, s1 = 0;
};

// Transposed direct form II with the Q14 coefficients of a voice's filter (denominators stored negated).
inline void biquad(const wire::BiquadIn& f, BiquadState& z, std::span<float> io) {
    const float b0 = f.numerator[0] / 16384.0f, b1 = f.numerator[1] / 16384.0f, b2 = f.numerator[2] / 16384.0f;
    const float a1 = f.denominator[0] / 16384.0f, a2 = f.denominator[1] / 16384.0f;
    for (float& x : io) {
        const float y = b0 * x + z.s0;
        z.s0 = b1 * x + a1 * y + z.s1;
        z.s1 = b2 * x + a2 * y;
        x = y;
    }
}

// dst += src * a volume going linearly from `from` to `to` over the frame.
inline void mix_ramp(std::span<float> dst, std::span<const float> src, float from, float to) {
    if (from == 0 && to == 0) return;
    const size_t n = std::min(dst.size(), src.size());
    if (from == to) {
        for (size_t k = 0; k < n; k++) dst[k] += src[k] * to;
        return;
    }
    const float delta = (to - from) / static_cast<float>(n);
    for (size_t k = 0; k < n; k++) dst[k] += src[k] * (from + delta * static_cast<float>(k));
}

}  // namespace nx::audio::dsp
