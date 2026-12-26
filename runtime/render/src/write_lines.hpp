#pragma once
// Bytes written into memory the CPU doesn't cache, the graphics card's own above all: in whole lines and past the
// cache. The CPU gathers such writes line by line; one that isn't full goes across the bus in pieces of eight bytes.
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace nx::render::detail {

inline constexpr size_t kLine = 64;
template <class T>
constexpr T lines(T size) { return (size + (kLine - 1)) / kLine * kLine; }

// `size` bytes, and zeros up to the end of the last line. `to` is at the start of one, with room for lines(size).
// `held`: what is there already, kept in ordinary memory: a line that is the same isn't written again.
inline void write_lines(uint8_t* to, uint8_t* held, const uint8_t* from, size_t size) {
    const auto line = [](uint8_t* at, uint8_t* old, const uint8_t* bytes) {
#if defined(__SSE2__) || defined(_M_X64)
        const auto in = [](const uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); };
        const __m128i a = in(bytes), b = in(bytes + 16), c = in(bytes + 32), d = in(bytes + 48);
        const __m128i same = _mm_and_si128(_mm_and_si128(_mm_cmpeq_epi8(a, in(old)), _mm_cmpeq_epi8(b, in(old + 16))),
                                           _mm_and_si128(_mm_cmpeq_epi8(c, in(old + 32)), _mm_cmpeq_epi8(d, in(old + 48))));
        if (_mm_movemask_epi8(same) == 0xffff) return;
        const auto out = [&](size_t n, __m128i v) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(old + n), v);
            _mm_stream_si128(reinterpret_cast<__m128i*>(at + n), v);
        };
        out(0, a), out(16, b), out(32, c), out(48, d);
#else
        if (!std::memcmp(old, bytes, kLine)) return;
        std::memcpy(old, bytes, kLine);
        std::memcpy(at, bytes, kLine);
#endif
    };
    size_t at = 0;
    for (; at + kLine <= size; at += kLine) line(to + at, held + at, from + at);
    if (at == size) return;
    uint8_t last[kLine]{};
    std::memcpy(last, from + at, size - at);
    line(to + at, held + at, last);
}

}  // namespace nx::render::detail
