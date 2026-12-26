// AdvSIMD (NEON) operations on the host's vector unit, as the generated code calls them with --simd.
//
// Each one gives the same bits as the lane-by-lane form the lifter writes without --simd (the form
// tools/tests/lifter_opt_test.py compares against): native NEON on arm64 hosts, SSE2 (with SSSE3, FMA where the
// build enables them) on x86-64, and the lane loop everywhere else.
//
// The single-precision fused forms (FMLA, FMLS, FRSQRTS, FRECPS) on x86 without FMA compute in double: the product
// of two floats is exact there, so the sum rounded to double and then to float is the fused result except when the
// double lands on a float halfway point or in the subnormal range, or is not finite. Those lanes are rare; when a
// vector has one, all four take the scalar helper (nx::fma, nx::frsqrts, nx::frecps), which handles them. The
// test of those cases is that of musl's fmaf (MIT, see THIRD-PARTY-NOTICES.md).
#pragma once

#include "nx/cpu.h"

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define NX_SIMD_NEON 1
#elif defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER) && !defined(__clang__)
#include <immintrin.h>
#else
// SSE2, and SSSE3 where the build has it; FMA through its builtin (simd_detail::fmadd). Not <immintrin.h>: with every
// extension a -march=native build enables (the player kit's) it is about half a second of each lifted file's compile.
#include <emmintrin.h>
#if defined(__SSSE3__)
#include <tmmintrin.h>
#endif
#endif
#define NX_SIMD_SSE 1
#endif

namespace nx {

namespace simd_detail {

// The lanes past N (the 64-bit forms: .2s, .8b) are zero in the result.
template <int N>
NX_INLINE V128 clear_upper(V128 r) {
    if constexpr (N * 4 < 16) r.u64[1] = 0;
    return r;
}

#if defined(NX_SIMD_SSE)
NX_INLINE __m128 ld(const V128& v) { return _mm_load_ps(v.f32); }
NX_INLINE V128 st(__m128 x) {
    V128 r;
    _mm_store_ps(r.f32, x);
    return r;
}

#if defined(__FMA__)
// a * b + c, fused: _mm_fmadd_ps without <immintrin.h>.
NX_INLINE __m128 fmadd(__m128 a, __m128 b, __m128 c) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _mm_fmadd_ps(a, b, c);
#elif defined(__clang__) && __has_builtin(__builtin_elementwise_fma)
    return __builtin_elementwise_fma(a, b, c);
#else
    return __builtin_ia32_vfmaddps(a, b, c);
#endif
}
#endif

#if !defined(__FMA__)
// Lanes of two doubles (sums computed in double) whose rounding to float may differ from the fused result: a float
// halfway pattern in the low bits, an exponent in the float subnormal range (2^-149 to 2^-125), or not finite.
// The tests are those of nx::fma.
NX_INLINE int rare(__m128d r) {
    const __m128i i = _mm_castpd_si128(r);
    const __m128i even = _mm_set_epi32(0, -1, 0, -1), odd = _mm_set_epi32(-1, 0, -1, 0);
    const __m128i half = _mm_cmpeq_epi32(_mm_and_si128(i, _mm_set1_epi32(0x1FFFFFFF)), _mm_set1_epi32(0x10000000));
    const __m128i e = _mm_and_si128(_mm_srli_epi32(i, 20), _mm_set1_epi32(0x7FF));
    const __m128i tiny = _mm_and_si128(_mm_cmpgt_epi32(e, _mm_set1_epi32(0x3FF - 150)),
                                       _mm_cmplt_epi32(e, _mm_set1_epi32(0x3FF - 125)));
    const __m128i special = _mm_cmpeq_epi32(e, _mm_set1_epi32(0x7FF));
    const __m128i m = _mm_or_si128(_mm_and_si128(half, even), _mm_and_si128(_mm_or_si128(tiny, special), odd));
    return _mm_movemask_ps(_mm_castsi128_ps(m));
}

// k + s * a * b per lane in double, rounded to float; false when a lane needs the scalar helper.
template <int N>
NX_INLINE bool fused_in_double(__m128 a, __m128 b, __m128d k_lo, __m128d k_hi, double s, __m128& out) {
    const __m128d sv = _mm_set1_pd(s);
    const __m128d lo = _mm_add_pd(k_lo, _mm_mul_pd(_mm_mul_pd(_mm_cvtps_pd(a), _mm_cvtps_pd(b)), sv));
    if constexpr (N == 2) {
        if (rare(lo)) return false;
        out = _mm_cvtpd_ps(lo);
    } else {
        const __m128d hi = _mm_add_pd(
            k_hi, _mm_mul_pd(_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(a, a)), _mm_cvtps_pd(_mm_movehl_ps(b, b))), sv));
        if (rare(lo) | rare(hi)) return false;
        out = _mm_movelh_ps(_mm_cvtpd_ps(lo), _mm_cvtpd_ps(hi));
    }
    return true;
}
#endif
#elif defined(NX_SIMD_NEON)
NX_INLINE float32x4_t ld(const V128& v) { return vld1q_f32(v.f32); }
NX_INLINE V128 st(float32x4_t x) {
    V128 r;
    vst1q_f32(r.f32, x);
    return r;
}
#endif

// The lane forms through the scalar helpers. Out of line where they are the rare path, so the common one stays small
// at each of the many call sites.
template <int N>
NX_INLINE V128 fma_lanes(V128 o, V128 a, V128 b) {
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.f32[k] = nx::fma(a.f32[k], b.f32[k], o.f32[k]);
    return r;
}
template <int N>
NX_INLINE V128 frsqrts_lanes(V128 a, V128 b) {
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.f32[k] = nx::frsqrts(a.f32[k], b.f32[k]);
    return r;
}
template <int N>
NX_INLINE V128 frecps_lanes(V128 a, V128 b) {
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.f32[k] = nx::frecps(a.f32[k], b.f32[k]);
    return r;
}
template <int N>
NX_COLD V128 fma_lanes_cold(V128 o, V128 a, V128 b) { return fma_lanes<N>(o, a, b); }
template <int N>
NX_COLD V128 frsqrts_lanes_cold(V128 a, V128 b) { return frsqrts_lanes<N>(a, b); }
template <int N>
NX_COLD V128 frecps_lanes_cold(V128 a, V128 b) { return frecps_lanes<N>(a, b); }

}  // namespace simd_detail

// Lane `idx` of a, in every 32-bit lane (the by-element operand of FMLA, FMUL ...).
NX_INLINE V128 vdup32(V128 a, int idx) {
    V128 r;
    const uint32_t e = a.u32[idx & 3];
    r.u32[0] = r.u32[1] = r.u32[2] = r.u32[3] = e;
    return r;
}

// FMLA (vector, single precision): o + a * b, fused.
template <int N>
NX_INLINE V128 vfmla(V128 o, V128 a, V128 b) {
    using namespace simd_detail;
#if defined(NX_SIMD_NEON)
    return clear_upper<N>(st(vfmaq_f32(ld(o), ld(a), ld(b))));
#elif defined(NX_SIMD_SSE) && defined(__FMA__)
    return clear_upper<N>(st(fmadd(ld(a), ld(b), ld(o))));
#elif defined(NX_SIMD_SSE)
    const __m128 ov = ld(o);
    __m128 r;
    if (fused_in_double<N>(ld(a), ld(b), _mm_cvtps_pd(ov), _mm_cvtps_pd(_mm_movehl_ps(ov, ov)), 1.0, r)) [[likely]]
        return clear_upper<N>(st(r));
    return fma_lanes_cold<N>(o, a, b);
#else
    return fma_lanes<N>(o, a, b);
#endif
}

// FMLS (vector, single precision): o - a * b, fused (the sign of a flipped, as the lane form does).
template <int N>
NX_INLINE V128 vfmls(V128 o, V128 a, V128 b) {
    V128 na = a;
    for (int k = 0; k < 4; k++) na.u32[k] ^= 0x80000000u;
    return vfmla<N>(o, na, b);
}

#if defined(NX_SIMD_SSE) && defined(__FMA__)
namespace simd_detail {
// Whether FRSQRTS / FRECPS can be computed in one go: b finite, a finite and no smaller than twice the least normal
// number (halving it is exact). The rest (0 * infinity, NaNs, tiny numbers) goes lane by lane.
template <int N>
NX_INLINE bool plain_step(__m128 a, __m128 b) {
    const __m128i inf = _mm_set1_epi32(0x7F800000);
    const __m128i ea = _mm_and_si128(_mm_castps_si128(a), inf), eb = _mm_and_si128(_mm_castps_si128(b), inf);
    const __m128i ok = _mm_and_si128(_mm_cmpgt_epi32(ea, _mm_set1_epi32(0x00800000)),
                                     _mm_and_si128(_mm_cmplt_epi32(ea, inf), _mm_cmplt_epi32(eb, inf)));
    constexpr int all = (1 << N) - 1;
    return (_mm_movemask_ps(_mm_castsi128_ps(ok)) & all) == all;
}
NX_INLINE __m128 negated(__m128 a) { return _mm_xor_ps(a, _mm_set1_ps(-0.0f)); }
}  // namespace simd_detail
#endif

// FRSQRTS / FRECPS (vector, single precision): (3 - a * b) / 2 and 2 - a * b, fused, as nx::frsqrts / nx::frecps.
template <int N>
NX_INLINE V128 vfrsqrts(V128 a, V128 b) {
    using namespace simd_detail;
#if defined(NX_SIMD_SSE) && !defined(__FMA__)
    __m128 r;
    const __m128d c3 = _mm_set1_pd(1.5);
    if (fused_in_double<N>(ld(a), ld(b), c3, c3, -0.5, r)) [[likely]]
        return clear_upper<N>(st(r));
    return frsqrts_lanes_cold<N>(a, b);
#elif defined(NX_SIMD_SSE)
    const __m128 x = ld(a), y = ld(b);
    if (plain_step<N>(x, y)) [[likely]]
        return clear_upper<N>(st(fmadd(negated(_mm_mul_ps(x, _mm_set1_ps(0.5f))), y, _mm_set1_ps(1.5f))));
    return frsqrts_lanes_cold<N>(a, b);
#elif defined(NX_SIMD_NEON)
    return clear_upper<N>(st(vrsqrtsq_f32(ld(a), ld(b))));
#else
    return frsqrts_lanes<N>(a, b);
#endif
}

template <int N>
NX_INLINE V128 vfrecps(V128 a, V128 b) {
    using namespace simd_detail;
#if defined(NX_SIMD_SSE) && !defined(__FMA__)
    __m128 r;
    const __m128d c3 = _mm_set1_pd(2.0);
    if (fused_in_double<N>(ld(a), ld(b), c3, c3, -1.0, r)) [[likely]]
        return clear_upper<N>(st(r));
    return frecps_lanes_cold<N>(a, b);
#elif defined(NX_SIMD_SSE)
    const __m128 x = ld(a), y = ld(b);
    if (plain_step<N>(x, y)) [[likely]]
        return clear_upper<N>(st(fmadd(negated(x), y, _mm_set1_ps(2.0f))));
    return frecps_lanes_cold<N>(a, b);
#elif defined(NX_SIMD_NEON)
    return clear_upper<N>(st(vrecpsq_f32(ld(a), ld(b))));
#else
    return frecps_lanes<N>(a, b);
#endif
}

// FSQRT (vector, single precision).
template <int N>
NX_INLINE V128 vfsqrt(V128 a) {
    using namespace simd_detail;
#if defined(NX_SIMD_SSE)
    return clear_upper<N>(st(_mm_sqrt_ps(ld(a))));
#elif defined(NX_SIMD_NEON)
    return clear_upper<N>(st(vsqrtq_f32(ld(a))));
#else
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.f32[k] = std::sqrt(a.f32[k]);
    return r;
#endif
}

// ---- whole vectors as the compiler's own vector types ------------------------------------------------------------
// What the lifter writes for the plain lane operations (recomp/emit_vector.py): `c.v[0] = vp<16>(vl<float>(c.v[1]) +
// vl<float>(c.v[2]))` is one instruction on any host. (Not for MSVC, which has no such types and compiles no lifted code.)
#if defined(__GNUC__) || defined(__clang__)
template <typename T>
struct LanesOf {
    typedef T full __attribute__((vector_size(16)));
    typedef T half __attribute__((vector_size(8)));
};
template <typename T>
using Lanes = typename LanesOf<T>::full;

// A register as lanes of T.
template <typename T>
NX_INLINE Lanes<T> vl(const V128& v) {
    Lanes<T> r;
    std::memcpy(&r, &v, 16);
    return r;
}

// Lanes as a register; the 64-bit forms (size 8) clear its upper half.
template <int size, typename L>
NX_INLINE V128 vp(L x) {
    V128 r;
    if constexpr (size == 8) {
        Lanes<uint64_t> y;
        std::memcpy(&y, &x, 16);
        y = __builtin_shufflevector(y, Lanes<uint64_t>{0, 0}, 0, 2);
        std::memcpy(&r, &y, 16);
    } else {
        std::memcpy(&r, &x, 16);
    }
    return r;
}

// e in every lane.
template <typename T>
NX_INLINE Lanes<T> vs(T e) {
    if constexpr (sizeof(T) == 8) return Lanes<T>{e, e};
    else if constexpr (sizeof(T) == 4) return Lanes<T>{e, e, e, e};
    else if constexpr (sizeof(T) == 2) return Lanes<T>{e, e, e, e, e, e, e, e};
    else return Lanes<T>{e, e, e, e, e, e, e, e, e, e, e, e, e, e, e, e};
}

NX_INLINE V128 vk(uint64_t low, uint64_t high) {
    V128 r;
    r.u64[0] = low, r.u64[1] = high;
    return r;
}

// Integer lanes to floating-point ones of their size.
template <typename F, typename L>
NX_INLINE Lanes<F> vc(L x) {
    return __builtin_convertvector(x, Lanes<F>);
}

// Eight bytes of a register (from byte `from`) as lanes of T, each widened to W.
template <typename W, typename T, int from>
NX_INLINE Lanes<W> vw(const V128& v) {
    typename LanesOf<T>::half h;
    std::memcpy(&h, v.u8 + from, 8);
    return __builtin_convertvector(h, Lanes<W>);
}

// Lanes narrowed to T: the lower half of a register, the upper one zero; or the upper half of `low`.
template <typename T, typename L>
NX_INLINE V128 vn(L x) {
    const typename LanesOf<T>::half h = __builtin_convertvector(x, typename LanesOf<T>::half);
    uint64_t e;
    std::memcpy(&e, &h, 8);
    return vu64(e);
}
template <typename T, typename L>
NX_INLINE V128 vn_high(V128 low, L x) {
    low.u64[1] = vn<T>(x).u64[0];
    return low;
}

// Lanes kept within the range of T.
template <typename T, typename L>
NX_INLINE L vsat(L x) {
    using W = std::remove_cvref_t<decltype(x[0])>;
    const L high = vs<W>(W(std::numeric_limits<T>::max()));
    x = x > high ? high : x;
    if constexpr (std::is_signed_v<W>) {
        const L low = vs<W>(W(std::numeric_limits<T>::min()));
        x = x < low ? low : x;
    }
    return x;
}

template <typename T>
NX_INLINE Lanes<T> vsqadd(Lanes<T> a, Lanes<T> b) {
    using U = std::make_unsigned_t<T>;
    const Lanes<U> x = (Lanes<U>)a, y = (Lanes<U>)b, r = x + y;
    const Lanes<U> limit = (Lanes<U>)(a >> int(sizeof(T) * 8 - 1)) ^ vs<U>(U(std::numeric_limits<T>::max()));
    return (Lanes<T>)((x ^ r) & (y ^ r)) < vs<T>(0) ? (Lanes<T>)limit : (Lanes<T>)r;
}
template <typename T>
NX_INLINE Lanes<T> vsqsub(Lanes<T> a, Lanes<T> b) {
    using U = std::make_unsigned_t<T>;
    const Lanes<U> x = (Lanes<U>)a, y = (Lanes<U>)b, r = x - y;
    const Lanes<U> limit = (Lanes<U>)(a >> int(sizeof(T) * 8 - 1)) ^ vs<U>(U(std::numeric_limits<T>::max()));
    return (Lanes<T>)((x ^ y) & (x ^ r)) < vs<T>(0) ? (Lanes<T>)limit : (Lanes<T>)r;
}
template <typename T>
NX_INLINE Lanes<T> vuqadd(Lanes<T> a, Lanes<T> b) {
    const Lanes<T> r = a + b;
    return r | (Lanes<T>)(r < a);
}
template <typename T>
NX_INLINE Lanes<T> vuqsub(Lanes<T> a, Lanes<T> b) {
    return (a - b) & (Lanes<T>)(a > b);
}

// The lanes of a and b (counted on from a's) named by I.
template <int size, typename T, int... I>
NX_INLINE V128 vshuf(const V128& a, const V128& b) {
    return vp<size>(__builtin_shufflevector(vl<T>(a), vl<T>(b), I...));
}

// CNT: the bits set in each byte.
NX_INLINE Lanes<uint64_t> vcnt(const V128& v) {
    Lanes<uint64_t> x = vl<uint64_t>(v);
    x = x - ((x >> 1) & vs<uint64_t>(0x5555555555555555ull));
    x = (x & vs<uint64_t>(0x3333333333333333ull)) + ((x >> 2) & vs<uint64_t>(0x3333333333333333ull));
    return (x + (x >> 4)) & vs<uint64_t>(0x0F0F0F0F0F0F0F0Full);
}
#endif

// The sum of eight bytes, modulo 256.
NX_INLINE uint8_t sum_bytes(uint64_t v) {
    // Pairs first: the bytes' carries must not reach their neighbours.
    v = (v & 0x00FF00FF00FF00FFull) + (v >> 8 & 0x00FF00FF00FF00FFull);
    return uint8_t(v * 0x0001000100010001ull >> 48);
}

// FCVTZS (vector, single precision to int32): towards zero, saturating, NaN to 0.
template <int N>
NX_INLINE V128 vfcvtzs(V128 a) {
    using namespace simd_detail;
#if defined(NX_SIMD_SSE)
    // CVTTPS2DQ gives 0x80000000 for what does not fit: right for the negative ones, one more than INT32_MAX (all bits
    // flipped below) for the positive ones, and NaNs are masked out.
    const __m128 x = ld(a);
    const __m128i high = _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f)));
    const __m128i r = _mm_and_si128(_mm_xor_si128(_mm_cvttps_epi32(x), high), _mm_castps_si128(_mm_cmpord_ps(x, x)));
    return clear_upper<N>(st(_mm_castsi128_ps(r)));
#elif defined(NX_SIMD_NEON)
    return clear_upper<N>(st(vreinterpretq_f32_s32(vcvtq_s32_f32(ld(a)))));
#else
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.s32[k] = nx::fcvt_sat<int32_t>(a.f32[k]);
    return r;
#endif
}

// TBL: byte k of the table at each index, 0 for indexes past its end. N is 8 or 16 bytes.
template <int N>
NX_INLINE V128 vtbl1(V128 t, V128 idx) {
#if defined(NX_SIMD_NEON)
    V128 r;
    vst1q_u8(r.u8, vqtbl1q_u8(vld1q_u8(t.u8), vld1q_u8(idx.u8)));
    if constexpr (N == 8) r.u64[1] = 0;
    return r;
#elif defined(NX_SIMD_SSE) && defined(__SSSE3__)
    // PSHUFB gives 0 where an index's top bit is set: added 0x70 (saturating), any index past 15 has it.
    const __m128i i = _mm_adds_epu8(_mm_load_si128(reinterpret_cast<const __m128i*>(idx.u8)), _mm_set1_epi8(0x70));
    V128 r;
    _mm_store_si128(reinterpret_cast<__m128i*>(r.u8),
                    _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(t.u8)), i));
    if constexpr (N == 8) r.u64[1] = 0;
    return r;
#else
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.u8[k] = idx.u8[k] < 16 ? t.u8[idx.u8[k]] : 0;
    return r;
#endif
}

// ... with two registers, t0 and t1.
template <int N>
NX_INLINE V128 vtbl2(V128 t0, V128 t1, V128 idx) {
#if defined(NX_SIMD_NEON)
    V128 r;
    vst1q_u8(r.u8, vqtbl2q_u8(uint8x16x2_t{{vld1q_u8(t0.u8), vld1q_u8(t1.u8)}}, vld1q_u8(idx.u8)));
    if constexpr (N == 8) r.u64[1] = 0;
    return r;
#elif defined(NX_SIMD_SSE) && defined(__SSSE3__)
    const __m128i i = _mm_load_si128(reinterpret_cast<const __m128i*>(idx.u8)), past = _mm_set1_epi8(0x70);
    const __m128i low = _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(t0.u8)), _mm_adds_epu8(i, past));
    const __m128i high = _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(t1.u8)),
                                          _mm_adds_epu8(_mm_sub_epi8(i, _mm_set1_epi8(16)), past));
    V128 r;
    _mm_store_si128(reinterpret_cast<__m128i*>(r.u8), _mm_or_si128(low, high));
    if constexpr (N == 8) r.u64[1] = 0;
    return r;
#else
    V128 r = vzero();
    for (int k = 0; k < N; k++) r.u8[k] = idx.u8[k] < 16 ? t0.u8[idx.u8[k]] : idx.u8[k] < 32 ? t1.u8[idx.u8[k] - 16] : 0;
    return r;
#endif
}

}  // namespace nx
