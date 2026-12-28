// Sample decoding and the per-voice signal steps of the renderer, on their own so they can be tested exactly.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

#if defined(__SSE__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

#include "nx/audio/wire.h"

namespace nx::audio::dsp {

// While it lives, this thread's results too small to matter are 0 (below 1.2e-38): a filter or a fade dying away runs
// through denormal numbers, each of which costs a hundred times an ordinary operation on many processors, for a sound
// a thousand times below what a 16-bit sample can hold. The game's own code runs with its own setting: put back after.
class FlushDenormals {
public:
    FlushDenormals() {
#if defined(__SSE__) || defined(_M_X64)
        was_ = _mm_getcsr();
        _mm_setcsr(static_cast<unsigned>(was_) | 0x8040u);  // flush to zero, denormals are zero
#elif defined(__aarch64__) && !defined(_MSC_VER)
        __asm__ __volatile__("mrs %0, fpcr" : "=r"(was_));
        __asm__ __volatile__("msr fpcr, %0" : : "r"(was_ | (uint64_t{1} << 24)));
#endif
    }
    ~FlushDenormals() {
#if defined(__SSE__) || defined(_M_X64)
        _mm_setcsr(static_cast<unsigned>(was_));
#elif defined(__aarch64__) && !defined(_MSC_VER)
        __asm__ __volatile__("msr fpcr, %0" : : "r"(was_));
#endif
    }
    FlushDenormals(const FlushDenormals&) = delete;
    FlushDenormals& operator=(const FlushDenormals&) = delete;

private:
    [[maybe_unused]] uint64_t was_ = 0;
};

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

// Rounded to the nearest (ties to even), too loud held at the ends, not a number or endless: 0. Without a call or a
// branch, so a loop over a frame is done several samples at a time: adding 1.5 * 2^23 leaves the rounded number in the
// float's low bits.
inline int16_t mixed_pcm16(float value) {
    const float finite = std::fabs(value) <= std::numeric_limits<float>::max() ? value : 0.0f;
    const float low = finite < -32768.0f ? -32768.0f : finite;
    const float held = low > 32767.0f ? 32767.0f : low;
    return static_cast<int16_t>(std::bit_cast<int32_t>(held + 12582912.0f) - 0x4B400000);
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
// What adpcm_sample gives, a frame's header and coefficients read once for its 14 samples.
template <class Samples>
inline void adpcm_decode(const uint8_t* data, uint64_t size, uint64_t first, const AdpcmCoefficients& coef,
                         AdpcmHistory& h, Samples&& samples) {
    const std::span out{samples};
    using Out = typename decltype(out)::element_type;
    size_t k = 0;
    uint64_t frame = first / kAdpcmFrameSamples * kAdpcmFrameBytes;
    unsigned nibble = static_cast<unsigned>(first % kAdpcmFrameSamples);
    int h1 = h.h1, h2 = h.h2;
    while (k < out.size() && frame + 1 < size) {
        const uint8_t* const at = data + frame;
        const int scale = at[0] & 15, predictor = (at[0] >> 4) & 7;
        const int64_t c1 = coef.c[predictor * 2], c2 = coef.c[predictor * 2 + 1];
        // (The last frame may be cut short: its samples end with its bytes.)
        const auto there = static_cast<unsigned>(std::min<uint64_t>(size - frame - 1, kAdpcmFrameBytes - 1) * 2);
        const auto end = static_cast<unsigned>(std::min<size_t>(there, nibble + (out.size() - k)));
        for (; nibble < end; ++nibble) {
            const int n = static_cast<int8_t>(static_cast<uint8_t>(at[1 + nibble / 2] << (nibble & 1 ? 4 : 0))) >> 4;
            const int64_t v = (int64_t{n} << (scale + 11)) + 1024 + c1 * h1 + c2 * h2;
            h2 = h1;
            h1 = clamp16(v >> 11);
            out[k++] = static_cast<Out>(h1);
        }
        if (there < kAdpcmFrameSamples) break;
        frame += kAdpcmFrameBytes;
        nibble = 0;
    }
    h.h1 = static_cast<int16_t>(h1);
    h.h2 = static_cast<int16_t>(h2);
    std::fill(out.begin() + static_cast<std::ptrdiff_t>(k), out.end(), Out{0});  // past the buffer's bytes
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

// `out.size()` samples of one channel of interleaved PCM from sample frame `first`; past the buffer's bytes: silence.
inline void pcm_decode(const uint8_t* data, uint64_t size, uint64_t first, wire::SampleFormat format, unsigned channels,
                       unsigned channel, std::span<float> out) {
    const uint32_t bytes = sample_bytes(format);
    const uint64_t stride = uint64_t{bytes} * channels, lead = (uint64_t{channel} + 1) * bytes;
    // Whole samples of this channel the buffer holds.
    const uint64_t held = bytes && size >= lead ? (size - lead) / stride + 1 : 0;
    const auto n = static_cast<size_t>(held > first ? std::min<uint64_t>(held - first, out.size()) : 0);
    const uint8_t* p = n ? data + first * stride + uint64_t{channel} * bytes : nullptr;
    if (format == wire::SampleFormat::PcmInt16) {  // nearly every sound
        for (size_t k = 0; k < n; k++, p += stride) {
            int16_t s;
            std::memcpy(&s, p, 2);
            out[k] = s;
        }
    } else {
        for (size_t k = 0; k < n; k++, p += stride) out[k] = pcm_sample(p, format);
    }
    std::fill(out.begin() + static_cast<std::ptrdiff_t>(n), out.end(), 0.0f);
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
    if (!fraction && static_cast<uint32_t>(step) == 0) {
        // At whole source positions the cubic would select its middle sample.
        const size_t stride = static_cast<size_t>(step >> 32);
        if (stride == 1) std::copy_n(src.begin() + 1, out.size(), out.begin());
        else for (size_t k = 0; k < out.size(); ++k) out[k] = src[1 + k * stride];
        return 0;
    }
    uint64_t pos = fraction;
    size_t k = 0;
    // Eight at a time: their source samples gathered first, so the curve itself is worked out in vectors.
    constexpr size_t kBlock = 8;
    for (; k + kBlock <= out.size(); k += kBlock) {
        float y0[kBlock], y1[kBlock], y2[kBlock], y3[kBlock], t[kBlock];
        for (size_t j = 0; j < kBlock; j++, pos += step) {
            const float* const y = src.data() + static_cast<size_t>(pos >> 32);
            y0[j] = y[0], y1[j] = y[1], y2[j] = y[2], y3[j] = y[3];
            t[j] = static_cast<float>(static_cast<uint32_t>(pos)) * 0x1p-32f;
        }
        for (size_t j = 0; j < kBlock; j++) out[k + j] = cubic(y0[j], y1[j], y2[j], y3[j], t[j]);
    }
    for (; k < out.size(); k++, pos += step) {
        const size_t i = static_cast<size_t>(pos >> 32);
        const float t = static_cast<float>(static_cast<uint32_t>(pos)) * 0x1p-32f;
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
    float s0 = z.s0, s1 = z.s1;  // (not through memory each sample: `io` could be the state itself for all it knows)
    for (float& x : io) {
        const float y = b0 * x + s0;
        s0 = b1 * x + a1 * y + s1;
        s1 = b2 * x + a2 * y;
        x = y;
    }
    // A sound that wasn't a number, or a filter run away, must not silence the voice for the rest of its life.
    if (!std::isfinite(s0) || !std::isfinite(s1)) s0 = s1 = 0;
    z = {s0, s1};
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
    // (A 32-bit count: only that is turned into floats several at a time.)
    for (int32_t k = 0, end = static_cast<int32_t>(n); k < end; k++) dst[k] += src[k] * (from + delta * static_cast<float>(k));
}

// io *= a volume going linearly from `from` to `to` over the frame.
inline void volume_ramp(std::span<float> io, float from, float to) {
    if (from == 1 && to == 1) return;
    const float delta = (to - from) / static_cast<float>(io.size());
    for (int32_t k = 0, end = static_cast<int32_t>(io.size()); k < end; k++) io[k] *= from + delta * static_cast<float>(k);
}

// The largest of |samples| that is a number, or `least` when none is larger.
inline float peak_of(std::span<const float> samples, float least) {
    float lanes[8];
    std::fill(std::begin(lanes), std::end(lanes), least);
    const auto larger = [](float a, float was) {
        a = std::fabs(a);
        return a > was && a <= std::numeric_limits<float>::max() ? a : was;
    };
    size_t k = 0;
    for (; k + 8 <= samples.size(); k += 8)
        for (size_t lane = 0; lane < 8; lane++) lanes[lane] = larger(samples[k + lane], lanes[lane]);
    for (; k < samples.size(); k++) lanes[0] = larger(samples[k], lanes[0]);
    return *std::max_element(std::begin(lanes), std::end(lanes));
}

}  // namespace nx::audio::dsp
