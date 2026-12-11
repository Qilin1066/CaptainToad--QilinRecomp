// A reference model of the AArch64 instructions the game's main and sdk use that touch floating point, AdvSIMD or
// NZCV, written from the Arm Architecture Reference Manual's pseudocode (FPProcessNaNs, FPMulAdd, FPToFixed,
// FixedToFP, FPRoundInt, FPRecipEstimate, FPRSqrtEstimate, FPRecipStepFused, AddWithCarry, AdvSIMDExpandImm and the
// instruction pages). It decodes the instruction word itself and does not use nx/cpu.h's helpers, Capstone or the
// lifter, so tools/tests/cpu_semantics_test.py can hold the lifted code against it.
//
// FPCR is the state the game runs with: round to nearest even, FZ = 0, DN = 0, AH = 0 (neither module sets another
// mode, tools/tests/cpu_semantics_test.py). Floating-point exceptions (FPSR) are not modelled.
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <nx/cpu.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace ref {

__extension__ typedef __int128 i128;
__extension__ typedef unsigned __int128 u128;

using nx::CPU;
using nx::V128;

// ---- bits ---------------------------------------------------------------------------------------------------------

inline uint64_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((1ull << (hi - lo + 1)) - 1); }
inline uint64_t mask(int n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }
inline int64_t sext(uint64_t v, int n) { return n >= 64 ? int64_t(v) : int64_t(v << (64 - n)) >> (64 - n); }

inline uint64_t elem(const V128& v, int k, int esize) {
    switch (esize) {
    case 8: return v.u8[k];
    case 16: return v.u16[k];
    case 32: return v.u32[k];
    default: return v.u64[k];
    }
}
inline void set_elem(V128& v, int k, int esize, uint64_t x) {
    switch (esize) {
    case 8: v.u8[k] = uint8_t(x); break;
    case 16: v.u16[k] = uint16_t(x); break;
    case 32: v.u32[k] = uint32_t(x); break;
    default: v.u64[k] = x; break;
    }
}
inline V128 zero128() {
    V128 r;
    r.u64[0] = r.u64[1] = 0;
    return r;
}
// V[d] = result of `datasize` bits: the rest of the register is cleared.
inline void write_v(CPU& c, int d, V128 r, int datasize) {
    if (datasize < 128) r.u64[1] = 0;
    if (datasize < 64) r.u64[0] &= mask(datasize);
    c.v[d] = r;
}
inline void write_scalar(CPU& c, int d, uint64_t x, int esize) {
    V128 r = zero128();
    set_elem(r, 0, esize, x);
    c.v[d] = r;
}

// X[n] with 31 as the zero register, or as SP where the encoding says so.
inline uint64_t xr(const CPU& c, int n, bool sp = false) { return n == 31 ? (sp ? c.x[31] : 0) : c.x[n]; }
inline void xw(CPU& c, int n, uint64_t v, int datasize, bool sp = false) {
    if (n == 31 && !sp) return;
    c.x[n] = datasize == 32 ? uint32_t(v) : v;
}

// ---- floating point: values as bit patterns of N = 32 or 64 bits -------------------------------------------------

struct Fmt {
    int n, e, m;  // total, exponent and fraction bits
    uint64_t sign() const { return 1ull << (n - 1); }
    uint64_t expmask() const { return mask(e) << m; }
    uint64_t quietbit() const { return 1ull << (m - 1); }
    int bias() const { return (1 << (e - 1)) - 1; }
};
constexpr Fmt F32{32, 8, 23}, F64{64, 11, 52}, F16{16, 5, 10};
inline Fmt fmt(int n) { return n == 32 ? F32 : n == 64 ? F64 : F16; }

enum class T { Zero, Denormal, Normal, Inf, QNaN, SNaN };

inline T ftype(uint64_t x, Fmt f) {
    uint64_t e = (x >> f.m) & mask(f.e), fr = x & mask(f.m);
    if (e == 0) return fr ? T::Denormal : T::Zero;
    if (e == mask(f.e)) return fr == 0 ? T::Inf : (fr & f.quietbit()) ? T::QNaN : T::SNaN;
    return T::Normal;
}
inline bool isnan_(uint64_t x, Fmt f) { T t = ftype(x, f); return t == T::QNaN || t == T::SNaN; }
inline bool neg(uint64_t x, Fmt f) { return (x >> (f.n - 1)) & 1; }
inline uint64_t default_nan(Fmt f) { return f.expmask() | f.quietbit(); }  // sign 0
inline uint64_t inf(Fmt f, bool s) { return (s ? f.sign() : 0) | f.expmask(); }
inline uint64_t fzero(Fmt f, bool s) { return s ? f.sign() : 0; }
inline uint64_t fneg(uint64_t x, Fmt f) { return x ^ f.sign(); }
inline uint64_t fabs_(uint64_t x, Fmt f) { return x & ~f.sign(); }
inline uint64_t process_nan(uint64_t x, Fmt f) { return x | f.quietbit(); }  // DN = 0

// FPProcessNaNs: signalling NaNs first, in operand order, then quiet ones.
inline bool process_nans(uint64_t a, uint64_t b, Fmt f, uint64_t& r) {
    T ta = ftype(a, f), tb = ftype(b, f);
    if (ta == T::SNaN) return r = process_nan(a, f), true;
    if (tb == T::SNaN) return r = process_nan(b, f), true;
    if (ta == T::QNaN) return r = a, true;
    if (tb == T::QNaN) return r = b, true;
    return false;
}
inline bool process_nans3(uint64_t a, uint64_t b, uint64_t c3, Fmt f, uint64_t& r) {
    T ta = ftype(a, f), tb = ftype(b, f), tc = ftype(c3, f);
    if (ta == T::SNaN) return r = process_nan(a, f), true;
    if (tb == T::SNaN) return r = process_nan(b, f), true;
    if (tc == T::SNaN) return r = process_nan(c3, f), true;
    if (ta == T::QNaN) return r = a, true;
    if (tb == T::QNaN) return r = b, true;
    if (tc == T::QNaN) return r = c3, true;
    return false;
}

// The host's IEEE 754 binary32 / binary64 arithmetic (SSE2 or AdvSIMD, nearest even, no flush) rounds the same as
// FPRound with FPCR = 0; it only differs in the NaN it makes, which the callers replace with the default NaN.
template <typename Fl>
inline Fl hf(uint64_t x) {
    if constexpr (sizeof(Fl) == 4) return std::bit_cast<float>(uint32_t(x));
    else return std::bit_cast<double>(x);
}
template <typename Fl>
inline uint64_t hb(Fl v) {
    if constexpr (sizeof(Fl) == 4) return std::bit_cast<uint32_t>(v);
    else return std::bit_cast<uint64_t>(v);
}

enum class Op2 { Add, Sub, Mul, Div, Max, Min, MaxNM, MinNM, NMul, Abd };

template <typename Fl>
uint64_t fp_op2_t(Op2 op, uint64_t a, uint64_t b) {
    const Fmt f = fmt(sizeof(Fl) * 8);
    if (op == Op2::MaxNM || op == Op2::MinNM) {  // FPMaxNum / FPMinNum
        const bool qa = ftype(a, f) == T::QNaN, qb = ftype(b, f) == T::QNaN;
        if (qa && !qb) a = inf(f, op == Op2::MaxNM);
        else if (!qa && qb) b = inf(f, op == Op2::MaxNM);
        op = op == Op2::MaxNM ? Op2::Max : Op2::Min;
    }
    uint64_t r;
    if (process_nans(a, b, f, r)) {
        if (op == Op2::NMul) r = fneg(r, f);
        if (op == Op2::Abd) r = fabs_(r, f);
        return r;
    }
    const Fl x = hf<Fl>(a), y = hf<Fl>(b);
    if (op == Op2::Max || op == Op2::Min) {
        if (x == 0 && y == 0 && neg(a, f) != neg(b, f))  // +0 is the larger zero
            return op == Op2::Max ? fzero(f, false) : fzero(f, true);
        return (op == Op2::Max ? x > y : x < y) ? a : b;
    }
    Fl v{};
    switch (op) {
    case Op2::Add: v = x + y; break;
    case Op2::Sub:
    case Op2::Abd: v = x - y; break;
    case Op2::Mul:
    case Op2::NMul: v = x * y; break;
    case Op2::Div: v = x / y; break;
    default: break;
    }
    r = hb(v);
    if (isnan_(r, f)) r = default_nan(f);  // inf - inf, 0 * inf, 0 / 0, inf / inf
    if (op == Op2::NMul) r = fneg(r, f);
    if (op == Op2::Abd) r = fabs_(r, f);
    return r;
}
inline uint64_t fp_op2(Op2 op, uint64_t a, uint64_t b, int n) {
    return n == 32 ? fp_op2_t<float>(op, a, b) : fp_op2_t<double>(op, a, b);
}

inline uint64_t fp_sqrt(uint64_t a, int n) {
    const Fmt f = fmt(n);
    T t = ftype(a, f);
    if (t == T::QNaN || t == T::SNaN) return process_nan(a, f);
    if (t == T::Zero) return a;
    if (neg(a, f)) return default_nan(f);
    return n == 32 ? hb(std::sqrt(hf<float>(a))) : hb(std::sqrt(hf<double>(a)));
}

// One rounding of a * b + c, from the host's fused multiply-add instruction (not from nx::fma or std::fma).
#if defined(__x86_64__) || defined(_M_X64)
__attribute__((target("fma"))) inline float host_fma(float a, float b, float c3) {
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c3)));
}
__attribute__((target("fma"))) inline double host_fma(double a, double b, double c3) {
    return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c3)));
}
#else
inline float host_fma(float a, float b, float c3) { return __builtin_fmaf(a, b, c3); }
inline double host_fma(double a, double b, double c3) { return __builtin_fma(a, b, c3); }
#endif

// FPMulAdd(addend, op1, op2): addend + op1 * op2 rounded once.
inline uint64_t fp_muladd(uint64_t ad, uint64_t a, uint64_t b, int n) {
    const Fmt f = fmt(n);
    const T ta = ftype(ad, f), t1 = ftype(a, f), t2 = ftype(b, f);
    const bool inf1 = t1 == T::Inf, inf2 = t2 == T::Inf, z1 = t1 == T::Zero, z2 = t2 == T::Zero;
    uint64_t r;
    const bool done = process_nans3(ad, a, b, f, r);
    if (ta == T::QNaN && ((inf1 && z2) || (z1 && inf2))) return default_nan(f);
    if (done) return r;
    r = n == 32 ? hb(host_fma(hf<float>(a), hf<float>(b), hf<float>(ad)))
                : hb(host_fma(hf<double>(a), hf<double>(b), hf<double>(ad)));
    if (isnan_(r, f)) r = default_nan(f);
    return r;
}

// FRECPS / FRSQRTS (FPRecipStepFused, FPRSqrtStepFused): op1 is negated before anything else.
inline uint64_t fp_recip_step(uint64_t a, uint64_t b, int n, bool rsqrt) {
    const Fmt f = fmt(n);
    a = fneg(a, f);
    uint64_t r;
    if (process_nans(a, b, f, r)) return r;
    const T t1 = ftype(a, f), t2 = ftype(b, f);
    if ((t1 == T::Inf && t2 == T::Zero) || (t1 == T::Zero && t2 == T::Inf))
        return n == 32 ? hb(rsqrt ? 1.5f : 2.0f) : hb(rsqrt ? 1.5 : 2.0);
    if (t1 == T::Inf || t2 == T::Inf) return inf(f, neg(a, f) != neg(b, f));
    if (n == 64) {  // not used by the game: halve an operand (exact for normal ones) and fuse once
        const double x = hf<double>(a), y = hf<double>(b);
        if (!rsqrt) return hb(host_fma(x, y, 2.0));
        if (std::fabs(x) >= 0x1p-1021) return hb(host_fma(x * 0.5, y, 1.5));
        return hb(host_fma(x, y * 0.5, 1.5));
    }
    // Single precision: the product is exact in double; the sum, rounded to odd in double (an error-free TwoSum
    // gives the bit the rounding dropped), then rounds once more to single exactly as the exact sum would.
    const double p = double(hf<float>(a)) * double(hf<float>(b)), k = rsqrt ? 3.0 : 2.0;
    const double sum = k + p, bv = sum - k, err = (k - (sum - bv)) + (p - bv);
    uint64_t u = std::bit_cast<uint64_t>(sum);
    if (err != 0 && std::isfinite(sum)) {
        if ((err < 0) != (sum < 0)) u -= 1;  // rounded away from zero: step back toward it
        u |= 1;
    }
    double v = std::bit_cast<double>(u);
    if (rsqrt) v /= 2;  // exact: a normal double
    if (v == 0) return fzero(f, false);
    return hb(float(v));
}

// FPRecipEstimate / FPRSqrtEstimate (no FEAT_RPRES), FPCR = 0.
inline int recip_estimate(int a) {
    a = a * 2 + 1;
    int b = (1 << 19) / a;
    return (b + 1) / 2;
}
inline int rsqrt_estimate(int a) {
    if (a < 256) a = a * 2 + 1;
    else a = ((a >> 1) << 1), a = (a + 1) * 2;
    int b = 512;
    while (int64_t(a) * (b + 1) * (b + 1) < (int64_t(1) << 28)) b++;
    return (b + 1) / 2;
}
inline uint64_t fp_recpe(uint64_t x, int n) {
    const Fmt f = fmt(n);
    const T t = ftype(x, f);
    const bool s = neg(x, f);
    if (t == T::QNaN || t == T::SNaN) return process_nan(x, f);
    if (t == T::Inf) return fzero(f, s);
    if (t == T::Zero) return inf(f, s);
    // |x| < 2^-128 (single) / 2^-1024 (double): the estimate overflows; to infinity when rounding to nearest.
    const uint64_t ax = fabs_(x, f);
    if ((n == 32 && ax < 0x00200000u) || (n == 64 && ax < 0x0004000000000000ull)) return inf(f, s);
    uint64_t frac = (x & mask(f.m)) << (52 - f.m);  // fraction<51:0>
    int exp = int((x >> f.m) & mask(f.e));
    if (exp == 0) {
        if (!((frac >> 51) & 1)) exp = -1, frac = (frac << 2) & mask(52);
        else frac = (frac << 1) & mask(52);
    }
    const int scaled = int(0x100 | (frac >> 44));
    int rexp = (n == 32 ? 253 : 2045) - exp;
    const int est = recip_estimate(scaled);
    uint64_t rf = uint64_t(est & 0xFF) << 44;
    if (rexp == 0) rf = (1ull << 51) | (rf >> 1);
    else if (rexp == -1) rf = (1ull << 50) | (rf >> 2), rexp = 0;
    return (s ? f.sign() : 0) | (uint64_t(rexp) << f.m) | (rf >> (52 - f.m));
}
inline uint64_t fp_rsqrte(uint64_t x, int n) {
    const Fmt f = fmt(n);
    const T t = ftype(x, f);
    const bool s = neg(x, f);
    if (t == T::QNaN || t == T::SNaN) return process_nan(x, f);
    if (t == T::Zero) return inf(f, s);
    if (s) return default_nan(f);
    if (t == T::Inf) return fzero(f, false);
    uint64_t frac = (x & mask(f.m)) << (52 - f.m);
    int exp = int((x >> f.m) & mask(f.e));
    if (exp == 0) {
        while (!((frac >> 51) & 1)) frac = (frac << 1) & mask(52), exp--;
        frac = (frac << 1) & mask(52);
    }
    // Scaled to 0.25 <= x < 1.0 keeping the exponent's parity: an even exponent gives 0.5 .. 1.0.
    const int scaled = (exp & 1) ? int(0x80 | (frac >> 45)) : int(0x100 | (frac >> 44));
    const int rexp = ((n == 32 ? 380 : 3068) - exp) / 2;
    const int est = rsqrt_estimate(scaled);
    return (uint64_t(rexp) << f.m) | ((uint64_t(est & 0xFF) << 44) >> (52 - f.m));
}

enum class Rnd { N, P, M, Z, A };  // TieEven, +inf, -inf, zero, TieAway

// The value of x * 2^fbits rounded to an integer, exactly (x not NaN or infinite). `big` when it does not fit 100 bits.
inline i128 fp_round_int(uint64_t x, Fmt f, int fbits, Rnd rm, bool& big) {
    big = false;
    const bool s = neg(x, f);
    int exp = int((x >> f.m) & mask(f.e));
    uint64_t mant = x & mask(f.m);
    if (exp) mant |= 1ull << f.m;
    else exp = 1;
    int sh = exp - f.bias() - f.m + fbits;  // value = mant * 2^sh
    u128 q, rem = 0, half = 0;
    if (sh >= 0) {
        if (sh > 100 - 53) return big = true, 0;
        q = u128(mant) << sh;
    } else if (-sh > 100) {
        q = 0, rem = mant, half = u128(1) << 100;  // below one half, inexact unless zero
    } else {
        const int r = -sh;
        q = u128(mant) >> r;
        rem = u128(mant) & ((u128(1) << r) - 1);
        half = u128(1) << (r - 1);
    }
    const bool inexact = rem != 0;
    bool up = false;
    switch (rm) {
    case Rnd::N: up = rem > half || (rem == half && half && (q & 1)); break;
    case Rnd::A: up = half && rem >= half; break;
    case Rnd::P: up = inexact && !s; break;
    case Rnd::M: up = inexact && s; break;
    case Rnd::Z: break;
    }
    if (up) q++;
    return s ? -i128(q) : i128(q);
}

// FPToFixed: rounding, then saturation to `ibits` signed or unsigned; NaN gives 0.
inline uint64_t fp_to_fixed(uint64_t x, int n, int fbits, bool is_unsigned, Rnd rm, int ibits) {
    const Fmt f = fmt(n);
    const T t = ftype(x, f);
    if (t == T::QNaN || t == T::SNaN) return 0;
    const i128 lo = is_unsigned ? 0 : -(i128(1) << (ibits - 1));
    const i128 hi = is_unsigned ? (i128(1) << ibits) - 1 : (i128(1) << (ibits - 1)) - 1;
    i128 v;
    if (t == T::Inf) v = neg(x, f) ? lo : hi;
    else {
        bool big;
        v = fp_round_int(x, f, fbits, rm, big);
        if (big) v = neg(x, f) ? lo : hi;
    }
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return uint64_t(v) & mask(ibits);
}

// FixedToFP: the integer / 2^fbits rounded once, to nearest even, built bit by bit.
inline uint64_t fixed_to_fp(uint64_t raw, int ibits, bool is_unsigned, int fbits, int n) {
    const Fmt f = fmt(n);
    bool s = false;
    uint64_t mag = raw & mask(ibits);
    if (!is_unsigned && ((mag >> (ibits - 1)) & 1)) s = true, mag = (~mag + 1) & mask(ibits);
    if (mag == 0) return 0;
    const int top = 63 - std::countl_zero(mag);  // value = mag * 2^-fbits, leading bit at 2^(top - fbits)
    int exp = top - fbits;
    uint64_t m;
    if (top <= f.m) m = mag << (f.m - top);
    else {
        const int r = top - f.m;
        m = mag >> r;
        const uint64_t rem = mag & mask(r), half = 1ull << (r - 1);
        if (rem > half || (rem == half && (m & 1))) m++;
        if (m >> (f.m + 1)) m >>= 1, exp++;
    }
    return (s ? f.sign() : 0) | (uint64_t(exp + f.bias()) << f.m) | (m & mask(f.m));
}

// FPRoundInt.
inline uint64_t fp_round_to_int(uint64_t x, int n, Rnd rm) {
    const Fmt f = fmt(n);
    const T t = ftype(x, f);
    if (t == T::QNaN || t == T::SNaN) return process_nan(x, f);
    if (t == T::Zero || t == T::Inf) return x;
    if (int((x >> f.m) & mask(f.e)) - f.bias() >= f.m) return x;  // already an integer
    bool big;
    const i128 v = fp_round_int(x, f, 0, rm, big);
    if (v == 0) return fzero(f, neg(x, f));
    return fixed_to_fp(uint64_t(v), 64, false, 0, n);
}

// FPConvert between precisions (to nearest even), and FPConvertNaN.
inline uint64_t fp_convert(uint64_t x, int from, int to) {
    const Fmt a = fmt(from), b = fmt(to);
    const T t = ftype(x, a);
    const bool s = neg(x, a);
    if (t == T::QNaN || t == T::SNaN) {
        const uint64_t payload = (x & mask(a.m - 1));  // below the quiet bit
        uint64_t p = a.m > b.m ? payload >> (a.m - b.m) : payload << (b.m - a.m);
        return (s ? b.sign() : 0) | b.expmask() | b.quietbit() | p;
    }
    if (t == T::Inf) return inf(b, s);
    if (t == T::Zero) return fzero(b, s);
    if (from == 32 && to == 64) return hb(double(hf<float>(x)));
    if (from == 64 && to == 32) return hb(float(hf<double>(x)));
    return 0;
}

inline void set_nzcv(CPU& c, int nzcv) { c.nf = (nzcv >> 3) & 1, c.zf = (nzcv >> 2) & 1, c.cf = (nzcv >> 1) & 1, c.vf = nzcv & 1; }

inline void fp_compare(CPU& c, uint64_t a, uint64_t b, int n) {
    const Fmt f = fmt(n);
    if (isnan_(a, f) || isnan_(b, f)) return set_nzcv(c, 0b0011);
    double x = n == 32 ? double(hf<float>(a)) : hf<double>(a), y = n == 32 ? double(hf<float>(b)) : hf<double>(b);
    set_nzcv(c, x == y ? 0b0110 : x < y ? 0b1000 : 0b0010);
}

inline bool cond_holds(const CPU& c, int cond) {
    bool r = false;
    switch (cond >> 1) {
    case 0: r = c.zf; break;
    case 1: r = c.cf; break;
    case 2: r = c.nf; break;
    case 3: r = c.vf; break;
    case 4: r = c.cf && !c.zf; break;
    case 5: r = c.nf == c.vf; break;
    case 6: r = c.nf == c.vf && !c.zf; break;
    case 7: r = true; break;
    }
    if ((cond & 1) && cond != 15) r = !r;
    return r;
}

// AddWithCarry.
inline uint64_t add_with_carry(CPU& c, uint64_t x, uint64_t y, int carry, int n, bool setflags) {
    x &= mask(n), y &= mask(n);
    const u128 usum = u128(x) + y + unsigned(carry);
    const i128 ssum = i128(sext(x, n)) + sext(y, n) + carry;
    const uint64_t r = uint64_t(usum) & mask(n);
    if (setflags) {
        c.nf = (r >> (n - 1)) & 1;
        c.zf = r == 0;
        c.cf = u128(r) != usum;
        c.vf = i128(sext(r, n)) != ssum;
    }
    return r;
}

// ---- integer operand helpers ----------------------------------------------------------------------------------

inline uint64_t shift_reg(uint64_t v, int type, int amount, int n) {
    v &= mask(n);
    if (!amount) return v;
    switch (type) {
    case 0: return (v << amount) & mask(n);
    case 1: return v >> amount;
    case 2: return uint64_t(sext(v, n) >> amount) & mask(n);
    default: return ((v >> amount) | (v << (n - amount))) & mask(n);
    }
}
inline uint64_t extend_reg(uint64_t v, int option, int sh, int n) {
    const int len = 8 << (option & 3);
    uint64_t x = v & mask(len);
    if (option & 4) x = uint64_t(sext(x, len));
    return (x << sh) & mask(n);
}
// DecodeBitMasks (the wmask of a logical immediate).
inline bool decode_bitmask(int nbit, int imms, int immr, int datasize, uint64_t& wmask) {
    const int len = 31 - std::countl_zero(uint32_t((nbit << 6) | (~imms & 0x3F)));
    if (len < 1) return false;
    const int levels = (1 << len) - 1;
    const int s = imms & levels, r = immr & levels, esize = 1 << len;
    if (s == levels) return false;
    uint64_t welem = mask(s + 1);
    if (r) welem = ((welem >> r) | (welem << (esize - r))) & mask(esize);
    wmask = 0;
    for (int k = 0; k < datasize; k += esize) wmask |= welem << k;
    wmask &= mask(datasize);
    return true;
}

// AdvSIMDExpandImm.
inline uint64_t expand_imm(int op, int cmode, uint64_t imm8) {
    auto rep32 = [](uint64_t v) { return v | (v << 32); };
    auto rep16 = [](uint64_t v) { return v | (v << 16) | (v << 32) | (v << 48); };
    switch (cmode >> 1) {
    case 0: return rep32(imm8);
    case 1: return rep32(imm8 << 8);
    case 2: return rep32(imm8 << 16);
    case 3: return rep32(imm8 << 24);
    case 4: return rep16(imm8);
    case 5: return rep16(imm8 << 8);
    case 6: return (cmode & 1) ? rep32((imm8 << 16) | 0xFFFF) : rep32((imm8 << 8) | 0xFF);
    default:
        if (!(cmode & 1) && !op) {
            uint64_t r = 0;
            for (int k = 0; k < 8; k++) r |= imm8 << (8 * k);
            return r;
        }
        if (!(cmode & 1) && op) {
            uint64_t r = 0;
            for (int k = 0; k < 8; k++)
                if ((imm8 >> k) & 1) r |= 0xFFull << (8 * k);
            return r;
        }
        if ((cmode & 1) && !op) {  // FMOV single
            const uint64_t a = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1;
            const uint64_t v = (a << 31) | ((b ? 0x1Full : 0x20ull) << 25) | ((imm8 & 0x3F) << 19);
            return rep32(v);
        }
        const uint64_t a = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1;  // FMOV double
        return (a << 63) | ((b ? 0xFFull : 0x100ull) << 54) | ((imm8 & 0x3F) << 48);
    }
}
inline uint64_t vfp_expand(uint64_t imm8, int n) {  // VFPExpandImm
    const Fmt f = fmt(n);
    const uint64_t sgn = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1;
    const int e = f.e;
    uint64_t exp = ((b ? 0 : 1ull) << (e - 1)) | ((b ? mask(e - 3) : 0) << 2) | ((imm8 >> 4) & 3);
    const uint64_t frac = (imm8 & 0xF) << (f.m - 4);
    return (sgn << (f.n - 1)) | (exp << f.m) | frac;
}

template <typename S>
S sat_s(i128 v, int n) {
    const i128 lo = -(i128(1) << (n - 1)), hi = (i128(1) << (n - 1)) - 1;
    return S(v < lo ? lo : v > hi ? hi : v);
}
inline uint64_t ssat(i128 v, int n) { return uint64_t(sat_s<i128>(v, n)) & mask(n); }

// ---- the instructions ------------------------------------------------------------------------------------------

// Runs instruction `w` on `c` (guest memory is host memory). False when the model does not cover the encoding.
bool step(CPU& c, uint32_t w);

}  // namespace ref
