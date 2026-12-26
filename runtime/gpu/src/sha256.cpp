// SHA-256 as FIPS 180-4 defines it: 64-byte chunks, 64 rounds, big-endian words. By the processor's own instructions
// where it has them (five to eight times as fast), else as written.
#include "sha256.hpp"

#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#define TOAD_SHA_X86 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define TOAD_SHA_TARGET
#else
#include <cpuid.h>
#define TOAD_SHA_TARGET __attribute__((target("sha,sse4.1")))
#endif
#elif defined(__aarch64__) && (defined(__ARM_FEATURE_SHA2) || defined(__linux__))
#define TOAD_SHA_ARM 1
#include <arm_neon.h>
#if defined(__ARM_FEATURE_SHA2)
#define TOAD_SHA_TARGET
#else
#include <sys/auxv.h>
#define TOAD_SHA_TARGET __attribute__((target("+sha2")))
#endif
#endif

namespace nx::gpu {

namespace {

constexpr uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

constexpr uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void compress(uint32_t h[8], const uint8_t* chunk) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = uint32_t(chunk[4 * i]) << 24 | uint32_t(chunk[4 * i + 1]) << 16 | uint32_t(chunk[4 * i + 2]) << 8 |
               chunk[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = k + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + kRound[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += k;
}

void compress_plain(uint32_t h[8], const uint8_t* chunk, size_t count) {
    for (; count; --count, chunk += 64) compress(h, chunk);
}

#if defined(TOAD_SHA_X86)
bool has_instructions() {
#if defined(_MSC_VER) && !defined(__clang__)
    int r[4] = {};
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    const auto c = unsigned(r[2]);
    __cpuidex(r, 7, 0);
    const auto b7 = unsigned(r[1]);
#else
    unsigned a = 0, b = 0, c = 0, d = 0, b7 = 0, c7 = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !__get_cpuid_count(7, 0, &a, &b7, &c7, &d)) return false;
#endif
    return (c >> 19 & 1) != 0 && (c >> 9 & 1) != 0 && (b7 >> 29 & 1) != 0;  // SSE4.1, SSSE3, SHA
}

TOAD_SHA_TARGET void compress_fast(uint32_t h[8], const uint8_t* chunk, size_t count) {
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0b, 0x0405060700010203);
    // The instructions hold the eight words as (a b e f) and (c d g h), the first in the highest place.
    const __m128i low = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h)), 0xB1);
    const __m128i high = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h + 4)), 0x1B);
    __m128i abef = _mm_alignr_epi8(low, high, 8);
    __m128i cdgh = _mm_blend_epi16(high, low, 0xF0);
    for (; count; --count, chunk += 64) {
        const __m128i abef0 = abef, cdgh0 = cdgh;
        __m128i w[4] = {};
        for (int i = 0; i < 16; ++i) {
            __m128i& now = w[i & 3];
            if (i < 4) {
                now = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(chunk + 16 * i)), swap);
            } else {
                const __m128i &b1 = w[(i + 3) & 3], &b2 = w[(i + 2) & 3], &b3 = w[(i + 1) & 3];
                now = _mm_sha256msg2_epu32(_mm_add_epi32(_mm_sha256msg1_epu32(now, b3), _mm_alignr_epi8(b1, b2, 4)), b1);
            }
            const __m128i wk = _mm_add_epi32(now, _mm_loadu_si128(reinterpret_cast<const __m128i*>(kRound + 4 * i)));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, wk);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(wk, 0x0E));
        }
        abef = _mm_add_epi32(abef, abef0);
        cdgh = _mm_add_epi32(cdgh, cdgh0);
    }
    const __m128i feba = _mm_shuffle_epi32(abef, 0x1B), dchg = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h), _mm_blend_epi16(feba, dchg, 0xF0));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h + 4), _mm_alignr_epi8(dchg, feba, 8));
}
#elif defined(TOAD_SHA_ARM)
bool has_instructions() {
#if defined(__ARM_FEATURE_SHA2)
    return true;
#else
    return (getauxval(AT_HWCAP) >> 6 & 1) != 0;  // HWCAP_SHA2
#endif
}

TOAD_SHA_TARGET void compress_fast(uint32_t h[8], const uint8_t* chunk, size_t count) {
    uint32x4_t abcd = vld1q_u32(h), efgh = vld1q_u32(h + 4);
    for (; count; --count, chunk += 64) {
        const uint32x4_t abcd0 = abcd, efgh0 = efgh;
        uint32x4_t w[4] = {};
        for (int i = 0; i < 16; ++i) {
            uint32x4_t& now = w[i & 3];
            if (i < 4) now = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(chunk + 16 * i)));
            else now = vsha256su1q_u32(vsha256su0q_u32(now, w[(i + 1) & 3]), w[(i + 2) & 3], w[(i + 3) & 3]);
            const uint32x4_t wk = vaddq_u32(now, vld1q_u32(kRound + 4 * i)), before = abcd;
            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, before, wk);
        }
        abcd = vaddq_u32(abcd, abcd0);
        efgh = vaddq_u32(efgh, efgh0);
    }
    vst1q_u32(h, abcd);
    vst1q_u32(h + 4, efgh);
}
#endif

using Compress = void (*)(uint32_t[8], const uint8_t*, size_t);
Compress best() {
#if defined(TOAD_SHA_X86) || defined(TOAD_SHA_ARM)
    static const Compress found = has_instructions() ? compress_fast : compress_plain;
    return found;
#else
    return compress_plain;
#endif
}

}  // namespace

Sha256::Sha256(bool plain) : compress_(plain ? compress_plain : best()) {}

void Sha256::update(std::span<const uint8_t> data) {
    if (data.empty()) return;
    const size_t held = static_cast<size_t>(size_ % 64);
    size_ += data.size();
    size_t at = 0;
    if (held) {
        at = data.size() < 64 - held ? data.size() : 64 - held;
        std::memcpy(rest_.data() + held, data.data(), at);
        if (held + at < 64) return;
        compress_(h_.data(), rest_.data(), 1);
    }
    if (const size_t whole = (data.size() - at) / 64) {
        compress_(h_.data(), data.data() + at, whole);
        at += whole * 64;
    }
    if (at < data.size()) std::memcpy(rest_.data(), data.data() + at, data.size() - at);
}

std::array<uint8_t, 32> Sha256::finish() {
    // The tail, the 0x80 marker, zeros and the bit length (big endian) in one or two final chunks.
    const size_t rest = static_cast<size_t>(size_ % 64), chunks = rest < 56 ? 1 : 2;
    std::memset(rest_.data() + rest, 0, rest_.size() - rest);
    rest_[rest] = 0x80;
    for (size_t i = 0; i < 8; i++) rest_[chunks * 64 - 1 - i] = uint8_t(size_ * 8 >> (8 * i));
    compress_(h_.data(), rest_.data(), chunks);
    std::array<uint8_t, 32> out{};
    for (size_t i = 0; i < 8; i++)
        for (size_t j = 0; j < 4; j++) out[4 * i + j] = uint8_t(h_[i] >> (24 - 8 * j));
    return out;
}

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    Sha256 sum;
    sum.update(data);
    return sum.finish();
}

}  // namespace nx::gpu
