// The vector helpers of nx/simd.h against the lane-by-lane forms the lifter writes without --simd, on random lanes
// and on lanes made to hit the cases the fast paths hand to the scalar helpers (float halfway points, subnormal
// results, infinities, NaNs, zeros). Built and run by tools/tests/lifter_opt_test.py; exit status 1 on a difference.
//
//   simd_check [iterations]
#include "nx/cpu.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace {

uint64_t g_state = 0x9E3779B97F4A7C15ull;
uint64_t next() {
    uint64_t z = (g_state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

float special(uint64_t r) {
    static const uint32_t s[] = {0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7FA00001u,
                                 0x00000001u, 0x007FFFFFu, 0x00800000u, 0x3F800000u, 0x7F7FFFFFu, 0x3FC00000u};
    return std::bit_cast<float>(s[r % std::size(s)]);
}

// One lane: random bits, a value near 1, a special value, or a small integer (exact products, ties).
float lane(uint64_t r) {
    switch (r >> 60) {
    case 0: case 1: case 2: return std::bit_cast<float>(uint32_t(r));
    case 3: return special(r);
    case 4: case 5: return float(int(r % 64) - 32) * 0.25f;
    case 6: return std::bit_cast<float>(uint32_t(0x00800000u + (r & 0x00FFFFFFu)));  // near the smallest normals
    default: return 1.0f + float(r & 0xFFFFFF) * 0x1p-24f;
    }
}

nx::V128 vec(bool narrow = false) {
    nx::V128 v;
    for (int k = 0; k < 4; k++) v.f32[k] = lane(next());
    if (narrow && (next() & 1)) v.u64[1] = next();  // the .2s forms ignore the upper half
    return v;
}

// A third operand that makes o + a * b land on a float halfway point: o = -(a * b rounded) + half an ulp.
nx::V128 halfway(nx::V128 a, nx::V128 b) {
    nx::V128 o;
    for (int k = 0; k < 4; k++) {
        const double p = double(a.f32[k]) * b.f32[k];
        const float pf = float(p);
        const float ulp = std::nextafter(std::fabs(pf), INFINITY) - std::fabs(pf);
        o.f32[k] = (next() & 1) ? -pf + ulp * 0.5f : float(next() & 0xFF) * ulp;
    }
    return o;
}

// Exact float ties and their neighbours: o a float, a half its ulp, b 1 or just above or below it.
void ties(nx::V128& a, nx::V128& b, nx::V128& o) {
    for (int k = 0; k < 4; k++) {
        const float x = std::bit_cast<float>(uint32_t(0x01000000u + next() % 0x7D000000u)) * ((next() & 1) ? 1 : -1);
        const float ulp = std::nextafter(std::fabs(x), INFINITY) - std::fabs(x);
        o.f32[k] = x;
        a.f32[k] = ulp * 0.5f;
        static const float bs[] = {1.0f, 1.0f + 0x1p-23f, 1.0f - 0x1p-24f, -1.0f, 3.0f};
        b.f32[k] = bs[next() % std::size(bs)];
    }
}

bool same(const nx::V128& x, const nx::V128& y) {
    for (int k = 0; k < 4; k++) {
        if (x.u32[k] == y.u32[k]) continue;
        // Which input NaN comes out of a lane with two of them is the host compiler's choice in either form.
        if (std::isnan(x.f32[k]) && std::isnan(y.f32[k])) continue;
        return false;
    }
    return true;
}

int g_failed = 0;
void check(const char* what, const nx::V128& got, const nx::V128& want, const nx::V128& a, const nx::V128& b,
           const nx::V128& o) {
    if (same(got, want) || g_failed > 20) return;
    g_failed++;
    std::printf("FAIL %s\n", what);
    for (int k = 0; k < 4; k++)
        std::printf("  lane %d: a %08x b %08x o %08x: got %08x want %08x\n", k, a.u32[k], b.u32[k], o.u32[k],
                    got.u32[k], want.u32[k]);
}

template <int N>
void one(const nx::V128& a, const nx::V128& b, const nx::V128& o) {
    nx::V128 w;
    const auto lanes = [&](auto fn) {
        w = nx::vzero();
        for (int k = 0; k < N; k++) w.f32[k] = fn(k);
        return w;
    };
    check("vfmla", nx::vfmla<N>(o, a, b), lanes([&](int k) { return std::fma(a.f32[k], b.f32[k], o.f32[k]); }), a, b, o);
    check("vfmls", nx::vfmls<N>(o, a, b), lanes([&](int k) { return std::fma(-a.f32[k], b.f32[k], o.f32[k]); }), a, b, o);
    check("vfrsqrts", nx::vfrsqrts<N>(a, b), lanes([&](int k) { return nx::frsqrts(a.f32[k], b.f32[k]); }), a, b, o);
    check("vfrecps", nx::vfrecps<N>(a, b), lanes([&](int k) { return nx::frecps(a.f32[k], b.f32[k]); }), a, b, o);
    check("vfsqrt", nx::vfsqrt<N>(a), lanes([&](int k) { return std::sqrt(a.f32[k]); }), a, b, o);
    nx::V128 toward = nx::vzero();
    for (int k = 0; k < N; k++) toward.s32[k] = nx::fcvt_sat_any<int32_t>(a.f32[k]);
    check("vfcvtzs", nx::vfcvtzs<N>(a), toward, a, b, o);
    nx::V128 t;
    for (int k = 0; k < 4; k++) t.u32[k] = uint32_t(next());
    nx::V128 idx;
    for (int k = 0; k < 16; k++) idx.u8[k] = uint8_t(next() % 40);
    nx::V128 tw = nx::vzero();
    for (int k = 0; k < N * 4; k++) tw.u8[k] = idx.u8[k] < 16 ? t.u8[idx.u8[k]] : 0;
    check("vtbl1", nx::vtbl1<N * 4>(t, idx), tw, t, idx, o);
}

template <typename T>
void expect(const char* what, T got, T want, double a, double b) {
    if (!std::memcmp(&got, &want, sizeof got) || g_failed > 20) return;
    g_failed++;
    std::printf("FAIL %s(%a, %a)\n", what, a, b);
}

// The scalar conversions and extremes against the cases written out as the architecture lists them.
template <typename F>
void scalars(F a, F b) {
    expect("fcvtzs w", nx::fcvt_sat<int32_t>(a), nx::fcvt_sat_any<int32_t>(a), a, b);
    expect("fcvtzu w", nx::fcvt_sat<uint32_t>(a), nx::fcvt_sat_any<uint32_t>(a), a, b);
    expect("fcvtzs x", nx::fcvt_sat<int64_t>(b), nx::fcvt_sat_any<int64_t>(b), a, b);
    expect("fcvtzu x", nx::fcvt_sat<uint64_t>(b), nx::fcvt_sat_any<uint64_t>(b), a, b);
    const bool nan_a = std::isnan(a), nan_b = std::isnan(b), zeros = a == 0 && b == 0;
    F high = a > b ? a : b, low = a < b ? a : b;
    if (zeros) high = std::signbit(a) ? b : a, low = std::signbit(a) ? a : b;
    const bool bad_a = nx::is_snan(a), bad_b = nx::is_snan(b);
    const F nan = bad_a ? nx::quiet(a) : bad_b ? nx::quiet(b) : nan_a ? a : b;
    const F number = bad_a || bad_b || (nan_a && nan_b) ? nan : nan_a ? b : a;
    expect("fmax", nx::fmax_(a, b), nan_a || nan_b ? nan : high, a, b);
    expect("fmin", nx::fmin_(a, b), nan_a || nan_b ? nan : low, a, b);
    expect("fmaxnm", nx::fmaxnm(a, b), nan_a || nan_b ? number : high, a, b);
    expect("fminnm", nx::fminnm(a, b), nan_a || nan_b ? number : low, a, b);
}

template <typename T>
void saturating(T a, T b) {
    using U = std::make_unsigned_t<T>;
    T r;
    const T end = a < 0 ? std::numeric_limits<T>::min() : std::numeric_limits<T>::max();
    expect("sqadd", nx::sqadd(a, b), __builtin_add_overflow(a, b, &r) ? end : r, double(a), double(b));
    expect("sqsub", nx::sqsub(a, b), __builtin_sub_overflow(a, b, &r) ? end : r, double(a), double(b));
    U u;
    expect("uqadd", nx::uqadd(U(a), U(b)), __builtin_add_overflow(U(a), U(b), &u) ? U(~U(0)) : u, double(a), double(b));
    expect("uqsub", nx::uqsub(U(a), U(b)), __builtin_sub_overflow(U(a), U(b), &u) ? U(0) : u, double(a), double(b));
}

}  // namespace

int main(int argc, char** argv) {
    const long n = argc > 1 ? std::atol(argv[1]) : 2000000;
    for (long it = 0; it < n; it++) {
        nx::V128 a = vec(), b = vec(true);
        nx::V128 o = (it & 3) == 0 ? halfway(a, b) : vec();
        if ((it & 3) == 1) ties(a, b, o);
        one<4>(a, b, o);
        one<2>(a, b, o);
        scalars(a.f32[0], b.f32[0]);
        scalars(double(a.f32[1]) * 4294967296.0, std::bit_cast<double>(next()));
        saturating(int8_t(next()), int8_t(next()));
        saturating(int32_t(next()) >> (next() & 31), int32_t(next()));
        saturating(int64_t(next()) >> (next() & 63), int64_t(next()));
        const nx::V128 d = nx::vdup32(b, int(it & 3));
        one<4>(a, d, o);
    }
    std::printf("simd: %ld vectors, %s\n", n, g_failed ? "DIFFERENCES" : "all the same");
    return g_failed ? 1 : 0;
}
