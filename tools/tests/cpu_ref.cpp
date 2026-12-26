// The decoder and the instruction pages of the reference model (tools/tests/cpu_ref.h).
#include "cpu_ref.h"

#include <algorithm>

namespace ref {
namespace {

using B = uint32_t;

Rnd rmode_of(int rmode) { return rmode == 0 ? Rnd::N : rmode == 1 ? Rnd::P : rmode == 2 ? Rnd::M : Rnd::Z; }

uint64_t vreg_bits(const CPU& c, int n, int esize) { return elem(c.v[n], 0, esize); }

// ---- scalar floating point -------------------------------------------------------------------------------------

bool fp_scalar(CPU& c, B w) {
    const int ftype_ = int(bits(w, 23, 22));
    if (ftype_ == 2) return false;
    const int N = ftype_ == 0 ? 32 : ftype_ == 1 ? 64 : 16;
    const int rd = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5)), rm = int(bits(w, 20, 16));
    if ((w & 0xFF000000u) == 0x1F000000u && N != 16) {  // FMADD, FMSUB, FNMADD, FNMSUB
        const int ra = int(bits(w, 14, 10)), o1 = int(bits(w, 21, 21)), o0 = int(bits(w, 15, 15));
        const Fmt f = fmt(N);
        uint64_t a = vreg_bits(c, ra, N), n = vreg_bits(c, rn, N), m = vreg_bits(c, rm, N);
        if (o0) n = fneg(n, f);
        if (o1) a = fneg(a, f);
        write_scalar(c, rd, fp_muladd(a, n, m, N), N);
        return true;
    }
    if ((w & 0x7F000000u) != 0x1E000000u) return false;
    if (!bits(w, 21, 21)) {  // FP <-> fixed point
        const int sf = int(bits(w, 31, 31)), rmode = int(bits(w, 20, 19)), opc = int(bits(w, 18, 16));
        const int fbits = 64 - int(bits(w, 15, 10)), ibits = sf ? 64 : 32;
        if (N == 16) return false;
        if (rmode == 0 && (opc == 2 || opc == 3)) {
            write_scalar(c, rd, fixed_to_fp(xr(c, rn), ibits, opc == 3, fbits, N), N);
            return true;
        }
        if (rmode == 3 && (opc == 0 || opc == 1)) {
            xw(c, rd, fp_to_fixed(vreg_bits(c, rn, N), N, fbits, opc == 1, Rnd::Z, ibits), ibits);
            return true;
        }
        return false;
    }
    const int sf = int(bits(w, 31, 31));
    if (bits(w, 15, 10) == 0) {  // FP <-> integer
        const int rmode = int(bits(w, 20, 19)), opc = int(bits(w, 18, 16)), ibits = sf ? 64 : 32;
        if (N == 16) return false;
        if (opc == 6 || opc == 7) {  // FMOV
            if (rmode != 0 || (sf ? N != 64 : N != 32)) return false;
            if (opc == 6) xw(c, rd, vreg_bits(c, rn, N), ibits);
            else write_scalar(c, rd, xr(c, rn) & mask(ibits), N);
            return true;
        }
        if (opc == 2 || opc == 3) {
            if (rmode) return false;
            write_scalar(c, rd, fixed_to_fp(xr(c, rn), ibits, opc == 3, 0, N), N);
            return true;
        }
        Rnd r;
        if (opc == 4 || opc == 5) {
            if (rmode) return false;
            r = Rnd::A;
        } else r = rmode_of(rmode);
        xw(c, rd, fp_to_fixed(vreg_bits(c, rn, N), N, 0, opc & 1, r, ibits), ibits);
        return true;
    }
    if (sf) return false;
    if (N == 16) return false;
    const Fmt f = fmt(N);
    if (bits(w, 14, 10) == 0x10) {  // 1 source
        const int opc = int(bits(w, 20, 15));
        const uint64_t a = vreg_bits(c, rn, N);
        uint64_t r;
        switch (opc) {
        case 0: r = a; break;
        case 1: r = fabs_(a, f); break;
        case 2: r = fneg(a, f); break;
        case 3: r = fp_sqrt(a, N); break;
        case 4: write_scalar(c, rd, fp_convert(a, N, 32), 32); return true;
        case 5: write_scalar(c, rd, fp_convert(a, N, 64), 64); return true;
        case 8: r = fp_round_to_int(a, N, Rnd::N); break;
        case 9: r = fp_round_to_int(a, N, Rnd::P); break;
        case 10: r = fp_round_to_int(a, N, Rnd::M); break;
        case 11: r = fp_round_to_int(a, N, Rnd::Z); break;
        case 12: r = fp_round_to_int(a, N, Rnd::A); break;
        case 14:
        case 15: r = fp_round_to_int(a, N, Rnd::N); break;  // FRINTX / FRINTI with FPCR.RMode = RN
        default: return false;
        }
        write_scalar(c, rd, r, N);
        return true;
    }
    if (bits(w, 13, 10) == 0x8 && bits(w, 15, 14) == 0) {  // compare
        const uint64_t a = vreg_bits(c, rn, N), b = bits(w, 3, 3) ? 0 : vreg_bits(c, rm, N);
        fp_compare(c, a, b, N);
        return true;
    }
    if (bits(w, 11, 10) == 1) {  // conditional compare
        if (cond_holds(c, int(bits(w, 15, 12)))) fp_compare(c, vreg_bits(c, rn, N), vreg_bits(c, rm, N), N);
        else set_nzcv(c, int(bits(w, 3, 0)));
        return true;
    }
    if (bits(w, 11, 10) == 2) {  // 2 source
        static const Op2 ops[] = {Op2::Mul, Op2::Div, Op2::Add, Op2::Sub, Op2::Max, Op2::Min, Op2::MaxNM, Op2::MinNM, Op2::NMul};
        const int opc = int(bits(w, 15, 12));
        if (opc > 8) return false;
        write_scalar(c, rd, fp_op2(ops[opc], vreg_bits(c, rn, N), vreg_bits(c, rm, N), N), N);
        return true;
    }
    if (bits(w, 11, 10) == 3) {  // FCSEL
        write_scalar(c, rd, cond_holds(c, int(bits(w, 15, 12))) ? vreg_bits(c, rn, N) : vreg_bits(c, rm, N), N);
        return true;
    }
    if (bits(w, 12, 10) == 4 && bits(w, 9, 5) == 0) {  // FMOV immediate
        write_scalar(c, rd, vfp_expand(bits(w, 20, 13), N), N);
        return true;
    }
    return false;
}

// ---- AdvSIMD ---------------------------------------------------------------------------------------------------

struct Vec {
    int q, u, size, rd, rn, rm;
    int datasize() const { return q ? 128 : 64; }
};
Vec vec(B w) {
    return {int(bits(w, 30, 30)), int(bits(w, 29, 29)), int(bits(w, 23, 22)), int(bits(w, 4, 0)), int(bits(w, 9, 5)),
            int(bits(w, 20, 16))};
}

bool simd_three_same(CPU& c, B w) {
    const Vec v = vec(w);
    const int opc = int(bits(w, 15, 11));
    const V128 A = c.v[v.rn], Bm = c.v[v.rm], D = c.v[v.rd];
    V128 r = zero128();
    if (opc >= 0x18) {  // floating point: size<1> is a, size<0> is sz
        const int a = v.size >> 1, N = (v.size & 1) ? 64 : 32;
        if (N == 64 && !v.q) return false;
        const int lanes = v.datasize() / N;
        const Fmt f = fmt(N);
        auto pick = [&](int k) { return elem(A, k, N); };
        auto pickm = [&](int k) { return elem(Bm, k, N); };
        for (int k = 0; k < lanes; k++) {
            uint64_t x = pick(k), y = pickm(k), res;
            const int key = (v.u << 6) | (a << 5) | opc;
            switch (key) {
            case (0 << 6) | (0 << 5) | 0x18: res = fp_op2(Op2::MaxNM, x, y, N); break;
            case (0 << 6) | (1 << 5) | 0x18: res = fp_op2(Op2::MinNM, x, y, N); break;
            case (0 << 6) | (0 << 5) | 0x19: res = fp_muladd(elem(D, k, N), x, y, N); break;
            case (0 << 6) | (1 << 5) | 0x19: res = fp_muladd(elem(D, k, N), fneg(x, f), y, N); break;
            case (0 << 6) | (0 << 5) | 0x1A: res = fp_op2(Op2::Add, x, y, N); break;
            case (0 << 6) | (1 << 5) | 0x1A: res = fp_op2(Op2::Sub, x, y, N); break;
            case (1 << 6) | (1 << 5) | 0x1A: res = fp_op2(Op2::Abd, x, y, N); break;
            case (1 << 6) | (0 << 5) | 0x1A: {  // FADDP: pairs of the concatenation m:n
                const int idx = 2 * k;
                auto cat = [&](int j) { return j < lanes ? pick(j) : pickm(j - lanes); };
                res = fp_op2(Op2::Add, cat(idx), cat(idx + 1), N);
                break;
            }
            case (1 << 6) | (0 << 5) | 0x1B: res = fp_op2(Op2::Mul, x, y, N); break;
            case (0 << 6) | (0 << 5) | 0x1C:
            case (1 << 6) | (0 << 5) | 0x1C:
            case (1 << 6) | (1 << 5) | 0x1C: {
                if (isnan_(x, f) || isnan_(y, f)) { res = 0; break; }
                const double X = N == 32 ? double(hf<float>(x)) : hf<double>(x), Y = N == 32 ? double(hf<float>(y)) : hf<double>(y);
                res = (!v.u ? X == Y : a ? X > Y : X >= Y) ? mask(N) : 0;
                break;
            }
            case (0 << 6) | (0 << 5) | 0x1E: res = fp_op2(Op2::Max, x, y, N); break;
            case (0 << 6) | (1 << 5) | 0x1E: res = fp_op2(Op2::Min, x, y, N); break;
            case (0 << 6) | (0 << 5) | 0x1F: res = fp_recip_step(x, y, N, false); break;
            case (0 << 6) | (1 << 5) | 0x1F: res = fp_recip_step(x, y, N, true); break;
            case (1 << 6) | (0 << 5) | 0x1F: res = fp_op2(Op2::Div, x, y, N); break;
            default: return false;
            }
            set_elem(r, k, N, res);
        }
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    if (opc == 3) {  // logical
        const uint64_t mlo = mask(v.datasize() >= 64 ? 64 : v.datasize());
        for (int h = 0; h < v.datasize() / 64; h++) {
            const uint64_t n = A.u64[h], m = Bm.u64[h], d = D.u64[h];
            uint64_t x = 0;
            switch ((v.u << 2) | v.size) {
            case 0: x = n & m; break;
            case 1: x = n & ~m; break;
            case 2: x = n | m; break;
            case 3: x = n | ~m; break;
            case 4: x = n ^ m; break;
            case 5: x = (d & n) | (~d & m); break;        // BSL
            case 6: x = (d & ~m) | (n & m); break;        // BIT
            case 7: x = (d & m) | (n & ~m); break;        // BIF
            }
            r.u64[h] = x & mlo;
        }
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    const int es = 8 << v.size, lanes = v.datasize() / es;
    if (es == 64 && !v.q) return false;
    for (int k = 0; k < lanes; k++) {
        const uint64_t x = elem(A, k, es), y = elem(Bm, k, es), d = elem(D, k, es);
        const int64_t sx = sext(x, es), sy = sext(y, es);
        uint64_t res;
        switch ((v.u << 5) | opc) {
        case 0x01: res = ssat(i128(sx) + sy, es); break;                                         // SQADD
        case 0x05: res = ssat(i128(sx) - sy, es); break;                                         // SQSUB
        case 0x06: res = sx > sy ? mask(es) : 0; break;                                          // CMGT
        case 0x07: res = sx >= sy ? mask(es) : 0; break;                                         // CMGE
        case 0x26: res = x > y ? mask(es) : 0; break;                                            // CMHI
        case 0x27: res = x >= y ? mask(es) : 0; break;                                           // CMHS
        case 0x0C: res = (sx > sy ? x : y); break;                                               // SMAX
        case 0x10: res = (x + y) & mask(es); break;                                              // ADD
        case 0x30: res = (x - y) & mask(es); break;                                              // SUB
        case 0x31: res = x == y ? mask(es) : 0; break;                                           // CMEQ
        case 0x12: res = (d + x * y) & mask(es); break;                                          // MLA
        case 0x13: res = (x * y) & mask(es); break;                                              // MUL
        case 0x08:
        case 0x28: {                                                                             // SSHL / USHL
            const int sh = int(int8_t(y & 0xFF));
            if (v.u) {
                if (sh >= es || sh <= -es) res = 0;
                else res = sh >= 0 ? (x << sh) & mask(es) : x >> -sh;
            } else {
                if (sh >= es) res = 0;
                else if (sh <= -es) res = sx < 0 ? mask(es) : 0;
                else res = sh >= 0 ? (x << sh) & mask(es) : uint64_t(sx >> -sh) & mask(es);
            }
            break;
        }
        default: return false;
        }
        set_elem(r, k, es, res);
    }
    write_v(c, v.rd, r, v.datasize());
    return true;
}

bool simd_two_misc(CPU& c, B w) {
    const Vec v = vec(w);
    const int opc = int(bits(w, 16, 12));
    const V128 A = c.v[v.rn];
    V128 r = zero128();
    const bool fpop = opc >= 0x0C && opc != 0x12 && opc != 0x13 && opc != 0x14 && opc != 0x16 && opc != 0x17;
    if (opc == 0x16 || opc == 0x17) {  // FCVTN / FCVTL (size<0>: 1 = double <-> single)
        if (v.u || !(v.size & 1)) return false;
        if (opc == 0x16) {
            r = v.q ? c.v[v.rd] : zero128();
            for (int k = 0; k < 2; k++) r.u32[(v.q ? 2 : 0) + k] = uint32_t(fp_convert(A.u64[k], 64, 32));
            write_v(c, v.rd, r, v.q ? 128 : 64);
        } else {
            for (int k = 0; k < 2; k++) r.u64[k] = fp_convert(A.u32[(v.q ? 2 : 0) + k], 32, 64);
            write_v(c, v.rd, r, 128);
        }
        return true;
    }
    if (fpop) {
        const int a = v.size >> 1, N = (v.size & 1) ? 64 : 32;
        if (N == 64 && !v.q) return false;
        const int lanes = v.datasize() / N;
        const Fmt f = fmt(N);
        for (int k = 0; k < lanes; k++) {
            const uint64_t x = elem(A, k, N);
            uint64_t res;
            switch ((v.u << 6) | (a << 5) | opc) {
            case (0 << 6) | (0 << 5) | 0x18: res = fp_round_to_int(x, N, Rnd::N); break;
            case (0 << 6) | (1 << 5) | 0x18: res = fp_round_to_int(x, N, Rnd::P); break;
            case (0 << 6) | (0 << 5) | 0x19: res = fp_round_to_int(x, N, Rnd::M); break;
            case (0 << 6) | (1 << 5) | 0x19: res = fp_round_to_int(x, N, Rnd::Z); break;
            case (1 << 6) | (0 << 5) | 0x18: res = fp_round_to_int(x, N, Rnd::A); break;
            case (0 << 6) | (0 << 5) | 0x1A: res = fp_to_fixed(x, N, 0, false, Rnd::N, N); break;
            case (0 << 6) | (1 << 5) | 0x1A: res = fp_to_fixed(x, N, 0, false, Rnd::P, N); break;
            case (0 << 6) | (0 << 5) | 0x1B: res = fp_to_fixed(x, N, 0, false, Rnd::M, N); break;
            case (0 << 6) | (1 << 5) | 0x1B: res = fp_to_fixed(x, N, 0, false, Rnd::Z, N); break;
            case (1 << 6) | (1 << 5) | 0x1B: res = fp_to_fixed(x, N, 0, true, Rnd::Z, N); break;
            case (0 << 6) | (0 << 5) | 0x1C: res = fp_to_fixed(x, N, 0, false, Rnd::A, N); break;
            case (0 << 6) | (0 << 5) | 0x1D: res = fixed_to_fp(x, N, false, 0, N); break;
            case (1 << 6) | (0 << 5) | 0x1D: res = fixed_to_fp(x, N, true, 0, N); break;
            case (0 << 6) | (1 << 5) | 0x1D: res = fp_recpe(x, N); break;
            case (1 << 6) | (1 << 5) | 0x1D: res = fp_rsqrte(x, N); break;
            case (0 << 6) | (1 << 5) | 0x0F: res = fabs_(x, f); break;
            case (1 << 6) | (1 << 5) | 0x0F: res = fneg(x, f); break;
            case (1 << 6) | (1 << 5) | 0x1F: res = fp_sqrt(x, N); break;
            case (0 << 6) | (1 << 5) | 0x0D:
            case (1 << 6) | (1 << 5) | 0x0D:
            case (0 << 6) | (1 << 5) | 0x0C:
            case (1 << 6) | (1 << 5) | 0x0C:
            case (0 << 6) | (1 << 5) | 0x0E: {  // FCMEQ / FCMLE / FCMGT / FCMGE / FCMLT against zero
                if (isnan_(x, f)) { res = 0; break; }
                const double X = N == 32 ? double(hf<float>(x)) : hf<double>(x);
                bool t = false;
                switch ((v.u << 5) | opc) {
                case 0x0D: t = X == 0; break;
                case 0x2D: t = X <= 0; break;
                case 0x0C: t = X > 0; break;
                case 0x2C: t = X >= 0; break;
                case 0x0E: t = X < 0; break;
                }
                res = t ? mask(N) : 0;
                break;
            }
            default: return false;
            }
            set_elem(r, k, N, res);
        }
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    const int es = 8 << v.size;
    if (opc == 0x12 && !v.u) {  // XTN, XTN2: from 2 * es
        const int lanes = 64 / es;
        r = v.q ? c.v[v.rd] : zero128();
        for (int k = 0; k < lanes; k++) set_elem(r, (v.q ? lanes : 0) + k, es, elem(A, k, 2 * es) & mask(es));
        write_v(c, v.rd, r, v.q ? 128 : 64);
        return true;
    }
    if (opc == 0x13 && v.u) {  // SHLL, SHLL2
        const int lanes = 64 / es;
        for (int k = 0; k < lanes; k++) set_elem(r, k, 2 * es, elem(A, (v.q ? lanes : 0) + k, es) << es);
        write_v(c, v.rd, r, 128);
        return true;
    }
    const int lanes = v.datasize() / es;
    if (opc <= 1) {  // REV64 / REV32 / REV16: reverse the elements inside each container
        const int container = opc == 1 ? 16 : v.u ? 32 : 64;
        const int per = container / es;
        if (per < 1) return false;
        for (int k = 0; k < lanes; k++) set_elem(r, k, es, elem(A, (k / per) * per + (per - 1 - k % per), es));
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    for (int k = 0; k < lanes; k++) {
        const uint64_t x = elem(A, k, es);
        const int64_t sx = sext(x, es);
        uint64_t res;
        switch ((v.u << 5) | opc) {
        case 0x05: res = uint64_t(std::popcount(x)); break;          // CNT
        case 0x25: res = ~x & mask(es); break;                       // NOT
        case 0x09: res = sx == 0 ? mask(es) : 0; break;              // CMEQ #0
        case 0x29: res = sx <= 0 ? mask(es) : 0; break;              // CMLE #0
        case 0x08: res = sx > 0 ? mask(es) : 0; break;               // CMGT #0
        case 0x28: res = sx >= 0 ? mask(es) : 0; break;              // CMGE #0
        case 0x0A: res = sx < 0 ? mask(es) : 0; break;               // CMLT #0
        case 0x0B: res = uint64_t(sx < 0 ? -sx : sx) & mask(es); break;  // ABS
        case 0x2B: res = uint64_t(-sx) & mask(es); break;            // NEG
        default: return false;
        }
        set_elem(r, k, es, res);
    }
    write_v(c, v.rd, r, v.datasize());
    return true;
}

bool simd_across(CPU& c, B w) {
    const Vec v = vec(w);
    const int opc = int(bits(w, 16, 12)), es = 8 << v.size, lanes = v.datasize() / es;
    const V128 A = c.v[v.rn];
    uint64_t acc = 0;
    int outbits = es;
    switch ((v.u << 5) | opc) {
    case 0x1B: for (int k = 0; k < lanes; k++) acc += elem(A, k, es); break;  // ADDV
    case 0x23: for (int k = 0; k < lanes; k++) acc += elem(A, k, es); outbits = 2 * es; break;  // UADDLV
    case 0x0A: {  // SMAXV
        int64_t m = sext(elem(A, 0, es), es);
        for (int k = 1; k < lanes; k++) m = std::max(m, sext(elem(A, k, es), es));
        acc = uint64_t(m);
        break;
    }
    case 0x1A: {  // SMINV
        int64_t m = sext(elem(A, 0, es), es);
        for (int k = 1; k < lanes; k++) m = std::min(m, sext(elem(A, k, es), es));
        acc = uint64_t(m);
        break;
    }
    case 0x2A: for (int k = 0; k < lanes; k++) acc = std::max(acc, elem(A, k, es)); break;  // UMAXV
    default: return false;
    }
    write_scalar(c, v.rd, acc & mask(outbits), outbits);
    return true;
}

bool simd_three_diff(CPU& c, B w) {
    const Vec v = vec(w);
    const int opc = int(bits(w, 15, 12)), es = 8 << v.size, lanes = 64 / es, part = v.q ? lanes : 0;
    if (es == 64) return false;
    const V128 A = c.v[v.rn], Bm = c.v[v.rm], D = c.v[v.rd];
    V128 r = zero128();
    for (int k = 0; k < lanes; k++) {
        const uint64_t y = elem(Bm, part + k, es);
        const i128 sy = v.u ? i128(y) : i128(sext(y, es));
        i128 res;
        if (opc == 1 || opc == 3) {  // SADDW / UADDW / SSUBW / USUBW: wide first operand
            const uint64_t x = elem(A, k, 2 * es);
            res = i128(x) + (opc == 1 ? sy : -sy);
        } else {
            const uint64_t x = elem(A, part + k, es);
            const i128 sx = v.u ? i128(x) : i128(sext(x, es));
            switch (opc) {
            case 0x8: res = i128(elem(D, k, 2 * es)) + sx * sy; break;  // SMLAL / UMLAL
            case 0xA: res = i128(elem(D, k, 2 * es)) - sx * sy; break;  // SMLSL / UMLSL
            case 0xC: res = sx * sy; break;                             // SMULL / UMULL
            case 0x0: res = sx + sy; break;                             // SADDL / UADDL
            default: return false;
            }
        }
        set_elem(r, k, 2 * es, uint64_t(res) & mask(2 * es));
    }
    write_v(c, v.rd, r, 128);
    return true;
}

// By element: the index is H:L:M for 16-bit elements, H:L for 32-bit, H for 64-bit; Rm is M:Rm except for halves.
bool simd_by_elem(CPU& c, B w, bool scalar) {
    const Vec v = vec(w);
    const int opc = int(bits(w, 15, 12)), L = int(bits(w, 21, 21)), M = int(bits(w, 20, 20)), H = int(bits(w, 11, 11));
    int idx, rm = int(bits(w, 19, 16));
    const bool fp = opc == 1 || opc == 5 || (opc == 9 && !v.u);
    int es;
    if (fp) {
        if (v.size == 2) es = 32, idx = (H << 1) | L, rm |= M << 4;
        else if (v.size == 3) es = 64, idx = H, rm |= M << 4;
        else return false;
    } else {
        if (v.size == 1) es = 16, idx = (H << 2) | (L << 1) | M;
        else if (v.size == 2) es = 32, idx = (H << 1) | L, rm |= M << 4;
        else return false;
    }
    const V128 A = c.v[v.rn], D = c.v[v.rd];
    const uint64_t e2 = elem(c.v[rm], idx, es);
    V128 r = zero128();
    if (fp) {
        const int lanes = scalar ? 1 : v.datasize() / es;
        const Fmt f = fmt(es);
        for (int k = 0; k < lanes; k++) {
            const uint64_t x = elem(A, k, es);
            uint64_t res;
            if (opc == 1) res = fp_muladd(elem(D, k, es), x, e2, es);
            else if (opc == 5) res = fp_muladd(elem(D, k, es), fneg(x, f), e2, es);
            else res = fp_op2(Op2::Mul, x, e2, es);
            set_elem(r, k, es, res);
        }
        write_v(c, v.rd, r, scalar ? es : v.datasize());
        return true;
    }
    if (scalar) return false;
    if (opc == 8 && !v.u) {  // MUL
        const int lanes = v.datasize() / es;
        for (int k = 0; k < lanes; k++) set_elem(r, k, es, (elem(A, k, es) * e2) & mask(es));
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    if (opc == 2 || opc == 0xA || opc == 6) {  // SMLAL / SMULL / SMLSL (and unsigned), element 2 broadcast
        const int lanes = 64 / es, part = v.q ? lanes : 0;
        const i128 sy = v.u ? i128(e2) : i128(sext(e2, es));
        for (int k = 0; k < lanes; k++) {
            const uint64_t x = elem(A, part + k, es);
            const i128 sx = v.u ? i128(x) : i128(sext(x, es));
            i128 res = opc == 0xA ? sx * sy : opc == 2 ? i128(elem(D, k, 2 * es)) + sx * sy : i128(elem(D, k, 2 * es)) - sx * sy;
            set_elem(r, k, 2 * es, uint64_t(res) & mask(2 * es));
        }
        write_v(c, v.rd, r, 128);
        return true;
    }
    return false;
}

bool simd_shift_imm(CPU& c, B w, bool scalar) {
    const Vec v = vec(w);
    const int immh = int(bits(w, 22, 19)), immb = int(bits(w, 18, 16)), opc = int(bits(w, 15, 11));
    if (!immh) return false;
    const int hsb = 31 - std::countl_zero(uint32_t(immh)), es = 8 << hsb, immhb = (immh << 3) | immb;
    const V128 A = c.v[v.rn], D = c.v[v.rd];
    V128 r = zero128();
    const int rshift = 2 * es - immhb, lshift = immhb - es;
    auto narrow = [&](auto fn) {  // destination elements of es bits from 2 * es
        const int lanes = scalar ? 1 : 64 / es;
        r = (v.q && !scalar) ? D : zero128();
        const int part = (v.q && !scalar) ? lanes : 0;
        const int sh = es - (immhb - es);  // shift = (2 * esize) - immh:immb with esize the narrow size
        for (int k = 0; k < lanes; k++) set_elem(r, part + k, es, fn(elem(A, k, 2 * es), sh) & mask(es));
        write_v(c, v.rd, r, scalar ? es : (v.q ? 128 : 64));
    };
    switch ((v.u << 5) | opc) {
    case 0x00:
    case 0x20: {  // SSHR / USHR
        if (scalar) return false;
        if (es == 64 && !v.q) return false;
        for (int k = 0; k < v.datasize() / es; k++) {
            const uint64_t x = elem(A, k, es);
            const uint64_t res = v.u ? (rshift >= 64 ? 0 : x >> rshift) : uint64_t(sext(x, es) >> std::min(rshift, 63));
            set_elem(r, k, es, res & mask(es));
        }
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    case 0x04: case 0x06: case 0x24: case 0x26: {  // SRSHR, SRSRA, URSHR, URSRA (by up to the whole lane)
        if (es == 64 && !v.q && !scalar) return false;
        for (int k = 0; k < (scalar ? 1 : v.datasize() / es); k++) {
            const uint64_t x = elem(A, k, es);
            const i128 sum = (v.u ? i128(x) : i128(sext(x, es))) + (i128(1) << (rshift - 1));
            set_elem(r, k, es, (uint64_t(sum >> rshift) + (opc == 0x06 ? elem(D, k, es) : 0)) & mask(es));
        }
        write_v(c, v.rd, r, scalar ? 64 : v.datasize());
        return true;
    }
    case 0x0A: {  // SHL
        if (scalar) return false;
        for (int k = 0; k < v.datasize() / es; k++) set_elem(r, k, es, (elem(A, k, es) << lshift) & mask(es));
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    case 0x10:  // SHRN
        if (scalar) return false;
        narrow([](uint64_t x, int sh) { return x >> sh; });
        return true;
    case 0x12: {  // SQSHRN
        const int n = es;
        narrow([n](uint64_t x, int sh) { return ssat(i128(sext(x, 2 * n)) >> sh, n); });
        return true;
    }
    case 0x13: {  // SQRSHRN
        const int n = es;
        narrow([n](uint64_t x, int sh) { return ssat((i128(sext(x, 2 * n)) + (i128(1) << (sh - 1))) >> sh, n); });
        return true;
    }
    case 0x14:
    case 0x34: {  // SSHLL / USHLL (and the 2 forms)
        if (scalar) return false;
        const int lanes = 64 / es, part = v.q ? lanes : 0;
        for (int k = 0; k < lanes; k++) {
            const uint64_t x = elem(A, part + k, es);
            const uint64_t ext = v.u ? x : uint64_t(sext(x, es));
            set_elem(r, k, 2 * es, (ext << lshift) & mask(2 * es));
        }
        write_v(c, v.rd, r, 128);
        return true;
    }
    case 0x1F:
    case 0x3F: {  // FCVTZS / FCVTZU (fixed point)
        if (es < 32) return false;
        const int lanes = scalar ? 1 : v.datasize() / es;
        for (int k = 0; k < lanes; k++) set_elem(r, k, es, fp_to_fixed(elem(A, k, es), es, rshift, v.u, Rnd::Z, es));
        write_v(c, v.rd, r, scalar ? es : v.datasize());
        return true;
    }
    case 0x1C:
    case 0x3C: {  // SCVTF / UCVTF (fixed point)
        if (es < 32) return false;
        const int lanes = scalar ? 1 : v.datasize() / es;
        for (int k = 0; k < lanes; k++) set_elem(r, k, es, fixed_to_fp(elem(A, k, es), es, v.u, rshift, es));
        write_v(c, v.rd, r, scalar ? es : v.datasize());
        return true;
    }
    default: return false;
    }
}

bool simd_modified_imm(CPU& c, B w) {
    const int q = int(bits(w, 30, 30)), op = int(bits(w, 29, 29)), cmode = int(bits(w, 15, 12)), rd = int(bits(w, 4, 0));
    const uint64_t imm8 = (bits(w, 18, 16) << 5) | bits(w, 9, 5);
    if (op && cmode == 15 && !q) return false;
    const uint64_t imm = expand_imm(op, cmode, imm8);
    V128 r = zero128();
    const bool orr_bic = (cmode < 12 && (cmode & 1)) ;
    if (orr_bic) {  // ORR (op 0) / BIC (op 1) immediate
        r = c.v[rd];
        for (int h = 0; h < (q ? 2 : 1); h++) r.u64[h] = op ? r.u64[h] & ~imm : r.u64[h] | imm;
        write_v(c, rd, r, q ? 128 : 64);
        return true;
    }
    const bool mvni = op && cmode != 14 && cmode != 15;
    const uint64_t val = mvni ? ~imm : imm;
    r.u64[0] = val;
    if (q) r.u64[1] = val;
    write_v(c, rd, r, q ? 128 : 64);
    return true;
}

bool simd_permute(CPU& c, B w) {
    const Vec v = vec(w);
    const int opc = int(bits(w, 14, 12)), es = 8 << v.size, lanes = v.datasize() / es, half = lanes / 2;
    if (es == 64 && !v.q) return false;
    const V128 A = c.v[v.rn], Bm = c.v[v.rm];
    V128 r = zero128();
    const int part = opc >> 2;
    for (int p = 0; p < half; p++) {
        switch (opc & 3) {
        case 1:  // UZP
            set_elem(r, p, es, elem(A, 2 * p + part, es));
            set_elem(r, half + p, es, elem(Bm, 2 * p + part, es));
            break;
        case 2:  // TRN
            set_elem(r, 2 * p, es, elem(A, 2 * p + part, es));
            set_elem(r, 2 * p + 1, es, elem(Bm, 2 * p + part, es));
            break;
        case 3: {  // ZIP
            const int base = part * half;
            set_elem(r, 2 * p, es, elem(A, base + p, es));
            set_elem(r, 2 * p + 1, es, elem(Bm, base + p, es));
            break;
        }
        default: return false;
        }
    }
    write_v(c, v.rd, r, v.datasize());
    return true;
}

bool simd_ext(CPU& c, B w) {
    const Vec v = vec(w);
    const int pos = int(bits(w, 14, 11)), bytes = v.datasize() / 8;
    if (!v.q && pos >= 8) return false;
    uint8_t cat[32];
    std::memcpy(cat, &c.v[v.rn], 16);
    std::memcpy(cat + bytes, &c.v[v.rm], 16);  // m above n
    V128 r = zero128();
    std::memcpy(&r, cat + pos, size_t(bytes));
    write_v(c, v.rd, r, v.datasize());
    return true;
}

bool simd_tbl(CPU& c, B w) {
    const Vec v = vec(w);
    const int len = int(bits(w, 14, 13)) + 1, tbx = int(bits(w, 12, 12));
    uint8_t table[64];
    for (int k = 0; k < len; k++) std::memcpy(table + 16 * k, &c.v[(v.rn + k) % 32], 16);
    const V128 I = c.v[v.rm];
    V128 r = tbx ? c.v[v.rd] : zero128();
    for (int k = 0; k < v.datasize() / 8; k++)
        if (I.u8[k] < 16 * len) r.u8[k] = table[I.u8[k]];
    write_v(c, v.rd, r, v.datasize());
    return true;
}

bool simd_copy(CPU& c, B w, bool scalar) {
    const Vec v = vec(w);
    const int op = int(bits(w, 29, 29)), imm5 = int(bits(w, 20, 16)), imm4 = int(bits(w, 14, 11));
    const int sz = std::countr_zero(uint32_t(imm5));
    if (sz > 3) return false;
    const int es = 8 << sz, idx = imm5 >> (sz + 1);
    V128 r = zero128();
    if (scalar) {  // DUP (element), scalar: MOV s0, v1.s[1]
        if (op || imm4) return false;
        write_scalar(c, v.rd, elem(c.v[v.rn], idx, es), es);
        return true;
    }
    if (op) {  // INS (element)
        r = c.v[v.rd];
        set_elem(r, idx, es, elem(c.v[v.rn], imm4 >> sz, es));
        c.v[v.rd] = r;
        return true;
    }
    switch (imm4) {
    case 0: {  // DUP (element)
        const uint64_t e = elem(c.v[v.rn], idx, es);
        for (int k = 0; k < v.datasize() / es; k++) set_elem(r, k, es, e);
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    case 1: {  // DUP (general)
        const uint64_t e = xr(c, v.rn) & mask(es);
        for (int k = 0; k < v.datasize() / es; k++) set_elem(r, k, es, e);
        write_v(c, v.rd, r, v.datasize());
        return true;
    }
    case 3:  // INS (general)
        r = c.v[v.rd];
        set_elem(r, idx, es, xr(c, v.rn) & mask(es));
        c.v[v.rd] = r;
        return true;
    case 5:  // SMOV
        xw(c, v.rd, uint64_t(sext(elem(c.v[v.rn], idx, es), es)), v.q ? 64 : 32);
        return true;
    case 7:  // UMOV
        xw(c, v.rd, elem(c.v[v.rn], idx, es), v.q ? 64 : 32);
        return true;
    }
    return false;
}

bool simd_scalar(CPU& c, B w) {
    const int u = int(bits(w, 29, 29)), size = int(bits(w, 23, 22)), rd = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5));
    if ((w & 0xDF3E0C00u) == 0x5E200800u) {  // scalar two-register misc: SCVTF / UCVTF (integer)
        const int opc = int(bits(w, 16, 12));
        if (opc == 0x1D && !(size >> 1)) {
            const int N = (size & 1) ? 64 : 32;
            write_scalar(c, rd, fixed_to_fp(vreg_bits(c, rn, N), N, u, 0, N), N);
            return true;
        }
        return false;
    }
    if ((w & 0xDF200400u) == 0x5E200400u) {  // scalar three same: FABD
        const int opc = int(bits(w, 15, 11));
        if (u && (size >> 1) && opc == 0x1A) {
            const int N = (size & 1) ? 64 : 32;
            write_scalar(c, rd, fp_op2(Op2::Abd, vreg_bits(c, rn, N), vreg_bits(c, int(bits(w, 20, 16)), N), N), N);
            return true;
        }
        return false;
    }
    if ((w & 0xDF3E0C00u) == 0x5E300800u) {  // scalar pairwise: ADDP, FADDP
        const int opc = int(bits(w, 16, 12));
        if (!u && opc == 0x1B && size == 3) {
            write_scalar(c, rd, c.v[rn].u64[0] + c.v[rn].u64[1], 64);
            return true;
        }
        if (u && opc == 0x0D && !(size >> 1)) {
            const int N = (size & 1) ? 64 : 32;
            write_scalar(c, rd, fp_op2(Op2::Add, elem(c.v[rn], 0, N), elem(c.v[rn], 1, N), N), N);
            return true;
        }
        return false;
    }
    if ((w & 0xDF000400u) == 0x5F000000u) return simd_by_elem(c, w, true);
    if ((w & 0xDF800400u) == 0x5F000400u) return simd_shift_imm(c, w, true);
    if ((w & 0xDFE08400u) == 0x5E000400u) return simd_copy(c, w, true);
    return false;
}

// ---- loads and stores of SIMD registers --------------------------------------------------------------------------

bool simd_ldst_struct(CPU& c, B w) {
    const int q = int(bits(w, 30, 30)), L = int(bits(w, 22, 22)), post = int(bits(w, 23, 23)), rm = int(bits(w, 20, 16));
    const int rt = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5)), single = int(bits(w, 24, 24));
    if (!post && rm) return false;
    const uint64_t base = xr(c, rn, true);
    uint64_t a = base;
    int bytes = 0;
    if (!single) {
        const int opc = int(bits(w, 15, 12)), size = int(bits(w, 11, 10));
        int rpt, selem;
        switch (opc) {
        case 0: rpt = 1, selem = 4; break;
        case 2: rpt = 4, selem = 1; break;
        case 4: rpt = 1, selem = 3; break;
        case 6: rpt = 3, selem = 1; break;
        case 7: rpt = 1, selem = 1; break;
        case 8: rpt = 1, selem = 2; break;
        case 10: rpt = 2, selem = 1; break;
        default: return false;
        }
        const int es = 8 << size, ebytes = es / 8, datasize = q ? 128 : 64, elements = datasize / es;
        if (size == 3 && !q && selem != 1) return false;
        V128 regs[4];
        for (int r = 0; r < rpt; r++) {
            for (int s = 0; s < selem; s++) regs[s] = L ? zero128() : c.v[(rt + r + s) % 32];
            for (int e = 0; e < elements; e++)
                for (int s = 0; s < selem; s++) {
                    uint64_t x = 0;
                    if (L) std::memcpy(&x, reinterpret_cast<const void*>(a), size_t(ebytes)), set_elem(regs[s], e, es, x);
                    else x = elem(regs[s], e, es), std::memcpy(reinterpret_cast<void*>(a), &x, size_t(ebytes));
                    a += uint64_t(ebytes);
                }
            if (L)
                for (int s = 0; s < selem; s++) write_v(c, (rt + r + s) % 32, regs[s], datasize);
        }
        bytes = int(a - base);
    } else {
        const int opc = int(bits(w, 15, 13)), R = int(bits(w, 21, 21)), S = int(bits(w, 12, 12)), size = int(bits(w, 11, 10));
        const int selem = ((opc & 1) << 1 | R) + 1;
        int scale = opc >> 1, index;
        bool replicate = false;
        switch (scale) {
        case 3:
            if (!L || S) return false;
            scale = size, replicate = true, index = 0;
            break;
        case 0: index = (q << 3) | (S << 2) | size; break;
        case 1:
            if (size & 1) return false;
            index = (q << 2) | (S << 1) | (size >> 1);
            break;
        default:
            if (size & 2) return false;
            if (!(size & 1)) index = (q << 1) | S;
            else {
                if (S) return false;
                index = q, scale = 3;
            }
            break;
        }
        const int es = 8 << scale, ebytes = es / 8;
        for (int s = 0; s < selem; s++) {
            const int t = (rt + s) % 32;
            if (replicate) {
                uint64_t x = 0;
                std::memcpy(&x, reinterpret_cast<const void*>(a), size_t(ebytes));
                V128 r = zero128();
                for (int k = 0; k < (q ? 128 : 64) / es; k++) set_elem(r, k, es, x);
                write_v(c, t, r, q ? 128 : 64);
            } else if (L) {
                uint64_t x = 0;
                std::memcpy(&x, reinterpret_cast<const void*>(a), size_t(ebytes));
                set_elem(c.v[t], index, es, x);
            } else {
                const uint64_t x = elem(c.v[t], index, es);
                std::memcpy(reinterpret_cast<void*>(a), &x, size_t(ebytes));
            }
            a += uint64_t(ebytes);
        }
        bytes = int(a - base);
    }
    if (post) c.x[rn] = base + (rm == 31 ? uint64_t(bytes) : c.x[rm]);  // rn as SP when 31: c.x[31]
    return true;
}

// LDR/STR/LDUR/STUR/LDP/STP of SIMD and FP registers.
bool simd_ldst_reg(CPU& c, B w) {
    const int rt = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5));
    if ((w & 0x3E000000u) == 0x2C000000u) {  // pair: opc V=1 0 1 1 0 type L imm7 Rt2 Rn Rt
        const int opc = int(bits(w, 31, 30)), type = int(bits(w, 24, 23)), L = int(bits(w, 22, 22));
        const int rt2 = int(bits(w, 14, 10));
        if (opc == 3 || type == 0) return false;
        const int bytes = 4 << opc;
        const int64_t off = sext(bits(w, 21, 15), 7) * bytes;
        const uint64_t base = xr(c, rn, true);
        const uint64_t a = type == 1 ? base : base + uint64_t(off);  // 1 post, 2 offset, 3 pre
        if (L) {
            V128 r1 = zero128(), r2 = zero128();
            std::memcpy(&r1, reinterpret_cast<const void*>(a), size_t(bytes));
            std::memcpy(&r2, reinterpret_cast<const void*>(a + uint64_t(bytes)), size_t(bytes));
            c.v[rt] = r1, c.v[rt2] = r2;
        } else {
            std::memcpy(reinterpret_cast<void*>(a), &c.v[rt], size_t(bytes));
            std::memcpy(reinterpret_cast<void*>(a + uint64_t(bytes)), &c.v[rt2], size_t(bytes));
        }
        if (type != 2) c.x[rn] = base + uint64_t(off);
        return true;
    }
    if ((w & 0x3F000000u) == 0x3D000000u || (w & 0x3F200000u) == 0x3C000000u || (w & 0x3F200C00u) == 0x3C200800u) {
        const int size = int(bits(w, 31, 30)), opc = int(bits(w, 23, 22));
        const int scale = (opc & 2) ? 4 : size, bytes = 1 << scale;
        if ((opc & 2) && size) return false;
        const bool load = opc & 1;
        const uint64_t base = xr(c, rn, true);
        uint64_t a;
        bool wb = false;
        uint64_t newbase = 0;
        if ((w & 0x3F000000u) == 0x3D000000u) a = base + (bits(w, 21, 10) << scale);  // unsigned offset
        else if ((w & 0x3F200000u) == 0x3C000000u) {
            const int64_t imm = sext(bits(w, 20, 12), 9);
            const int kind = int(bits(w, 11, 10));  // 0 unscaled, 1 post, 3 pre
            if (kind == 2) return false;
            a = kind == 1 ? base : base + uint64_t(imm);
            if (kind) wb = true, newbase = base + uint64_t(imm);
        } else {  // register offset
            const int option = int(bits(w, 15, 13)), S = int(bits(w, 12, 12));
            a = base + extend_reg(xr(c, int(bits(w, 20, 16))), option, S ? scale : 0, 64);
        }
        if (load) {
            V128 r = zero128();
            std::memcpy(&r, reinterpret_cast<const void*>(a), size_t(bytes));
            c.v[rt] = r;
        } else std::memcpy(reinterpret_cast<void*>(a), &c.v[rt], size_t(bytes));
        if (wb) c.x[rn] = newbase;
        return true;
    }
    return false;
}

// ---- integer forms that set NZCV ---------------------------------------------------------------------------------

bool int_flags(CPU& c, B w) {
    const int sf = int(bits(w, 31, 31)), n = sf ? 64 : 32, rd = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5));
    if ((w & 0x1F800000u) == 0x11000000u) {  // add/sub immediate
        const int op = int(bits(w, 30, 30)), S = int(bits(w, 29, 29));
        const uint64_t imm = bits(w, 21, 10) << (bits(w, 22, 22) ? 12 : 0);
        const uint64_t x = xr(c, rn, true);
        const uint64_t r = op ? add_with_carry(c, x, ~imm, 1, n, S) : add_with_carry(c, x, imm, 0, n, S);
        xw(c, rd, r, n, !S);
        return true;
    }
    if ((w & 0x1F200000u) == 0x0B000000u || (w & 0x1F200000u) == 0x0B200000u) {  // add/sub shifted / extended
        const int op = int(bits(w, 30, 30)), S = int(bits(w, 29, 29)), rm = int(bits(w, 20, 16));
        const bool ext = bits(w, 21, 21);
        uint64_t x, y;
        if (ext) {
            x = xr(c, rn, true);
            y = extend_reg(xr(c, rm), int(bits(w, 15, 13)), int(bits(w, 12, 10)), n);
        } else {
            if (bits(w, 23, 22) == 3) return false;
            x = xr(c, rn);
            y = shift_reg(xr(c, rm), int(bits(w, 23, 22)), int(bits(w, 15, 10)), n);
        }
        const uint64_t r = op ? add_with_carry(c, x, ~y, 1, n, S) : add_with_carry(c, x, y, 0, n, S);
        xw(c, rd, r, n, ext && !S);
        return true;
    }
    if ((w & 0x1FE0FC00u) == 0x1A000000u) {  // ADC / ADCS / SBC / SBCS
        const int op = int(bits(w, 30, 30)), S = int(bits(w, 29, 29));
        uint64_t y = xr(c, int(bits(w, 20, 16)));
        if (op) y = ~y;
        xw(c, rd, add_with_carry(c, xr(c, rn), y, c.cf, n, S), n);
        return true;
    }
    if ((w & 0x3FE00410u) == 0x3A400000u) {  // CCMN / CCMP (register or immediate)
        const int op = int(bits(w, 30, 30)), cond = int(bits(w, 15, 12));
        const uint64_t y = bits(w, 11, 11) ? bits(w, 20, 16) : xr(c, int(bits(w, 20, 16)));
        if (cond_holds(c, cond)) {
            if (op) add_with_carry(c, xr(c, rn), ~y, 1, n, true);
            else add_with_carry(c, xr(c, rn), y, 0, n, true);
        } else set_nzcv(c, int(bits(w, 3, 0)));
        return true;
    }
    if ((w & 0x1F000000u) == 0x0A000000u && bits(w, 30, 29) == 3) {  // ANDS / BICS (shifted register)
        uint64_t y = shift_reg(xr(c, int(bits(w, 20, 16))), int(bits(w, 23, 22)), int(bits(w, 15, 10)), n);
        if (bits(w, 21, 21)) y = ~y & mask(n);
        const uint64_t r = xr(c, rn) & y & mask(n);
        c.nf = (r >> (n - 1)) & 1, c.zf = r == 0, c.cf = 0, c.vf = 0;
        xw(c, rd, r, n);
        return true;
    }
    if ((w & 0x1F800000u) == 0x12000000u && bits(w, 30, 29) == 3) {  // ANDS (immediate)
        uint64_t wm;
        if (!decode_bitmask(int(bits(w, 22, 22)), int(bits(w, 15, 10)), int(bits(w, 21, 16)), n, wm)) return false;
        const uint64_t r = xr(c, rn) & wm & mask(n);
        c.nf = (r >> (n - 1)) & 1, c.zf = r == 0, c.cf = 0, c.vf = 0;
        xw(c, rd, r, n);
        return true;
    }
    if ((w & 0x7FE00000u) == 0x1A800000u && bits(w, 11, 10) == 1) {  // CSINC (CSET, the flag readers)
        const int rm = int(bits(w, 20, 16));
        xw(c, rd, cond_holds(c, int(bits(w, 15, 12))) ? xr(c, rn) : xr(c, rm) + 1, n);
        return true;
    }
    return false;
}

// ---- integer forms that leave NZCV alone (tools/tests/cpu_semantics_test.py's random ones) ------------------------

uint64_t reversed(uint64_t v, int n, int container, int unit) {  // the units of each container in turned order
    uint64_t r = 0;
    for (int k = 0; k < n; k += unit) {
        const int in = k % container, to = k - in + (container - unit - in);
        r |= ((v >> k) & mask(unit)) << to;
    }
    return r;
}
uint32_t crc32(uint32_t crc, uint64_t v, int bytes, uint32_t poly) {  // a bit at a time, least significant first
    for (int k = 0; k < bytes * 8; k++) {
        const uint32_t out = (crc ^ uint32_t(v >> k)) & 1;
        crc = (crc >> 1) ^ (out ? poly : 0);
    }
    return crc;
}

// ---- the crypto extension: FIPS 197 (AES), FIPS 180-4 (SHA-1, SHA-256), carry-less multiplication -----------------

uint8_t field_multiply(uint8_t a, uint8_t b) {  // in GF(2^8) with x^8 + x^4 + x^3 + x + 1
    int r = 0, x = a;
    for (int k = 0; k < 8; k++, x = x & 0x80 ? (x << 1) ^ 0x11B : x << 1)
        if (b >> k & 1) r ^= x;
    return uint8_t(r);
}
uint8_t s_box(uint8_t v) {  // the inverse in the field, then the affine map
    int inverse = 0;
    for (int k = 1; k < 256 && !inverse; k++)
        if (field_multiply(v, uint8_t(k)) == 1) inverse = k;
    int r = 0x63;
    for (int k = 0; k < 5; k++) r ^= (inverse << k | inverse >> (8 - k)) & 0xFF;
    return uint8_t(r);
}
struct Boxes {
    uint8_t to[256], from[256];
    Boxes() {
        for (int k = 0; k < 256; k++) to[k] = s_box(uint8_t(k)), from[to[k]] = uint8_t(k);
    }
};
V128 mix_columns(const V128& s, const uint8_t (&row)[4]) {
    V128 r = zero128();
    for (int column = 0; column < 4; column++)
        for (int k = 0; k < 4; k++)
            for (int j = 0; j < 4; j++) r.u8[column * 4 + k] ^= field_multiply(s.u8[column * 4 + j], row[(j - k + 4) % 4]);
    return r;
}
uint32_t rotl(uint32_t v, int n) { return v << n | v >> (32 - n); }
uint32_t rotr(uint32_t v, int n) { return v >> n | v << (32 - n); }

bool crypto(CPU& c, B w) {
    const int rd = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5)), rm = int(bits(w, 20, 16));
    const V128 D = c.v[rd], N = c.v[rn], M = c.v[rm];
    V128 r = D;
    if ((w & 0xFFFFCC00u) == 0x4E284800u) {
        static const Boxes boxes;
        const int op = int(bits(w, 13, 12));
        if (op < 2) {  // AESE, AESD: the key added, the rows shifted (back), each byte through the box
            for (int column = 0; column < 4; column++)
                for (int row = 0; row < 4; row++) {
                    const int from = ((column + (op ? 4 - row : row)) % 4) * 4 + row;
                    const uint8_t v = uint8_t(D.u8[from] ^ N.u8[from]);
                    r.u8[column * 4 + row] = op ? boxes.from[v] : boxes.to[v];
                }
        } else {
            r = op == 2 ? mix_columns(N, {2, 3, 1, 1}) : mix_columns(N, {14, 11, 13, 9});
        }
        return c.v[rd] = r, true;
    }
    if ((w & 0xBFE0FC00u) == 0x0EE0E000u) {  // PMULL, PMULL2 of 64 bits
        const uint64_t a = N.u64[bits(w, 30, 30)], b = M.u64[bits(w, 30, 30)];
        r = zero128();
        for (int k = 0; k < 64; k++)
            if (b >> k & 1) r.u64[0] ^= a << k, r.u64[1] ^= k ? a >> (64 - k) : 0;
        return c.v[rd] = r, true;
    }
    if ((w & 0xFFFFFC00u) == 0x5E280800u) return write_scalar(c, rd, rotl(N.u32[0], 30), 32), true;  // SHA1H
    if ((w & 0xFFFFFC00u) == 0x5E281800u) {  // SHA1SU1: the last of the four new words needs the first
        for (int k = 0; k < 4; k++) r.u32[k] = rotl(D.u32[k] ^ (k < 3 ? N.u32[k + 1] : r.u32[0]), 1);
        return c.v[rd] = r, true;
    }
    if ((w & 0xFFFFFC00u) == 0x5E282800u) {  // SHA256SU0
        for (int k = 0; k < 4; k++) {
            const uint32_t next = k < 3 ? D.u32[k + 1] : N.u32[0];
            r.u32[k] = D.u32[k] + (rotr(next, 7) ^ rotr(next, 18) ^ next >> 3);
        }
        return c.v[rd] = r, true;
    }
    if ((w & 0xFFE08C00u) != 0x5E000000u) return false;
    const int op = int(bits(w, 14, 12));
    if (op < 3) {  // SHA1C, SHA1P, SHA1M: four rounds on a, b, c, d in D and e in N
        uint32_t s[5] = {D.u32[0], D.u32[1], D.u32[2], D.u32[3], N.u32[0]};
        for (int k = 0; k < 4; k++) {
            const uint32_t f = op == 0 ? (s[1] & s[2]) | (~s[1] & s[3]) : op == 1 ? s[1] ^ s[2] ^ s[3]
                                       : (s[1] & s[2]) | (s[1] & s[3]) | (s[2] & s[3]);
            const uint32_t t = rotl(s[0], 5) + f + s[4] + M.u32[k];
            s[4] = s[3], s[3] = s[2], s[2] = rotl(s[1], 30), s[1] = s[0], s[0] = t;
        }
        std::memcpy(&r, s, 16);
    } else if (op == 3) {  // SHA1SU0
        for (int k = 0; k < 4; k++) r.u32[k] = D.u32[k] ^ (k < 2 ? D.u32[k + 2] : N.u32[k - 2]) ^ M.u32[k];
    } else if (op < 6) {  // SHA256H, SHA256H2: a-d in one and e-h in the other, four rounds
        uint32_t s[8];
        std::memcpy(s, op == 4 ? &D : &N, 16);
        std::memcpy(s + 4, op == 4 ? &N : &D, 16);
        for (int k = 0; k < 4; k++) {
            const uint32_t t1 = s[7] + (rotr(s[4], 6) ^ rotr(s[4], 11) ^ rotr(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + M.u32[k];
            const uint32_t t2 = (rotr(s[0], 2) ^ rotr(s[0], 13) ^ rotr(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            for (int j = 7; j > 0; j--) s[j] = s[j - 1];
            s[4] += t1, s[0] = t1 + t2;
        }
        std::memcpy(&r, op == 4 ? s : s + 4, 16);
    } else if (op == 6) {  // SHA256SU1
        for (int k = 0; k < 4; k++) {
            const uint32_t before = k < 2 ? M.u32[k + 2] : r.u32[k - 2], seventh = k < 3 ? N.u32[k + 1] : M.u32[0];
            r.u32[k] = D.u32[k] + seventh + (rotr(before, 17) ^ rotr(before, 19) ^ before >> 10);
        }
    } else {
        return false;
    }
    return c.v[rd] = r, true;
}

bool int_plain(CPU& c, B w) {
    const int sf = int(bits(w, 31, 31)), n = sf ? 64 : 32;
    const int rd = int(bits(w, 4, 0)), rn = int(bits(w, 9, 5)), rm = int(bits(w, 20, 16)), ra = int(bits(w, 14, 10));
    const uint64_t N = xr(c, rn) & mask(n), M = xr(c, rm) & mask(n), A = xr(c, ra) & mask(n);
    if ((w & 0x1F800000u) == 0x12000000u && bits(w, 30, 29) != 3) {  // AND, ORR, EOR (immediate)
        uint64_t wm;
        if (!sf && bits(w, 22, 22)) return false;
        if (!decode_bitmask(int(bits(w, 22, 22)), int(bits(w, 15, 10)), int(bits(w, 21, 16)), n, wm)) return false;
        const int op = int(bits(w, 30, 29));
        xw(c, rd, op == 0 ? N & wm : op == 1 ? N | wm : N ^ wm, n, true);
        return true;
    }
    if ((w & 0x1F800000u) == 0x12800000u) {  // MOVN, MOVZ, MOVK
        const int op = int(bits(w, 30, 29)), at = int(bits(w, 22, 21)) * 16;
        if (op == 1 || at >= n) return false;
        const uint64_t imm = bits(w, 20, 5) << at;
        xw(c, rd, op == 0 ? ~imm & mask(n) : op == 2 ? imm : (xr(c, rd) & mask(n) & ~(0xFFFFull << at)) | imm, n);
        return true;
    }
    if ((w & 0x1F800000u) == 0x13000000u) {  // SBFM, BFM, UBFM
        const int op = int(bits(w, 30, 29)), r = int(bits(w, 21, 16)), s = int(bits(w, 15, 10));
        if (op == 3 || int(bits(w, 22, 22)) != sf || (!sf && (r > 31 || s > 31))) return false;
        // s >= r: the field [s:r] to the bottom; otherwise the low s + 1 bits to n - r.
        const int length = s >= r ? s - r + 1 : s + 1, to = s >= r ? 0 : n - r;
        const uint64_t field = (s >= r ? N >> r : N) & mask(length);
        uint64_t v = field << to;
        if (op == 0 && (field >> (length - 1) & 1)) v |= mask(n) & ~mask(to + length);
        if (op == 1) v |= xr(c, rd) & mask(n) & ~(mask(length) << to);
        xw(c, rd, v, n);
        return true;
    }
    if ((w & 0x7FA00000u) == 0x13800000u) {  // EXTR
        const int lsb = int(bits(w, 15, 10));
        if (int(bits(w, 22, 22)) != sf || lsb >= n) return false;
        xw(c, rd, lsb ? (M >> lsb) | (N << (n - lsb)) : M, n);
        return true;
    }
    if ((w & 0x1F000000u) == 0x0A000000u && bits(w, 30, 29) != 3) {  // AND, BIC, ORR, ORN, EOR, EON (shifted)
        const int op = int(bits(w, 30, 29)), by = int(bits(w, 15, 10));
        if (by >= n) return false;
        uint64_t y = shift_reg(M, int(bits(w, 23, 22)), by, n);
        if (bits(w, 21, 21)) y = ~y & mask(n);
        xw(c, rd, op == 0 ? N & y : op == 1 ? N | y : N ^ y, n);
        return true;
    }
    if ((w & 0x3FE00800u) == 0x1A800000u) {  // CSEL, CSINC, CSINV, CSNEG
        uint64_t other = M;
        if (bits(w, 30, 30)) other = ~other;
        if (bits(w, 10, 10)) other++;
        xw(c, rd, cond_holds(c, int(bits(w, 15, 12))) ? N : other, n);
        return true;
    }
    if ((w & 0x1F000000u) == 0x1B000000u && bits(w, 30, 29) == 0) {  // multiply
        const int op = int(bits(w, 23, 21)), minus = int(bits(w, 15, 15));
        if (op == 0) return xw(c, rd, minus ? A - N * M : A + N * M, n), true;
        if (!sf) return false;
        const bool is_signed = !(op & 4);
        if ((op & 3) == 1) {  // the long ones: 32 by 32 bits
            const uint64_t p = is_signed ? uint64_t(sext(N, 32) * sext(M, 32)) : (N & mask(32)) * (M & mask(32));
            return xw(c, rd, minus ? A - p : A + p, 64), true;
        }
        if ((op & 3) != 2 || minus || ra != 31) return false;
        return xw(c, rd, is_signed ? uint64_t((i128(int64_t(N)) * int64_t(M)) >> 64) : uint64_t((u128(N) * M) >> 64), 64), true;
    }
    if ((w & 0x7FE00000u) == 0x1AC00000u) {  // two sources
        const int op = int(bits(w, 15, 10));
        if (op == 2) return xw(c, rd, M ? N / M : 0, n), true;
        if (op == 3) {
            const int64_t a = sext(N, n), b = sext(M, n);
            return xw(c, rd, !b ? 0 : b == -1 ? 0 - uint64_t(a) : uint64_t(a / b), n), true;
        }
        if (op >= 8 && op < 12) return xw(c, rd, shift_reg(N, op & 3, int(M % unsigned(n)), n), n), true;
        if (op >= 16 && op < 24) {
            const int size = op & 3;
            if ((size == 3) != (sf == 1)) return false;
            xw(c, rd, crc32(uint32_t(xr(c, rn)), xr(c, rm), 1 << size, op & 4 ? 0x82F63B78u : 0xEDB88320u), 32);
            return true;
        }
        return false;
    }
    if ((w & 0x7FFF0000u) == 0x5AC00000u) {  // one source
        const int op = int(bits(w, 15, 10));
        if (op == 0) return xw(c, rd, reversed(N, n, n, 1), n), true;             // RBIT
        if (op == 1) return xw(c, rd, reversed(N, n, 16, 8), n), true;            // REV16
        if (op == 2) return xw(c, rd, reversed(N, n, 32, 8), n), true;            // REV (32 bits), REV32
        if (op == 3 && sf) return xw(c, rd, reversed(N, 64, 64, 8), 64), true;    // REV
        if (op != 4 && op != 5) return false;
        int count = 0;
        if (op == 4) while (count < n && !(N >> (n - 1 - count) & 1)) count++;  // CLZ
        else while (count < n - 1 && (N >> (n - 1 - count) & 1) == (N >> (n - 2 - count) & 1)) count++;  // CLS
        return xw(c, rd, uint64_t(count), n), true;
    }
    return false;
}

}  // namespace

bool step(CPU& c, uint32_t w) {
    if (crypto(c, w)) return true;
    if ((w & 0x5F000000u) == 0x1E000000u || (w & 0xFF000000u) == 0x1F000000u) return fp_scalar(c, w);
    if ((w & 0xDF000000u) == 0x5E000000u || (w & 0xDF000000u) == 0x5F000000u) return simd_scalar(c, w);
    if ((w & 0x9F200400u) == 0x0E200400u) return simd_three_same(c, w);
    if ((w & 0x9F3E0C00u) == 0x0E200800u) return simd_two_misc(c, w);
    if ((w & 0x9F3E0C00u) == 0x0E300800u) return simd_across(c, w);
    if ((w & 0x9F200C00u) == 0x0E200000u) return simd_three_diff(c, w);
    if ((w & 0x9FF80400u) == 0x0F000400u) return simd_modified_imm(c, w);
    if ((w & 0x9F800400u) == 0x0F000400u) return simd_shift_imm(c, w, false);
    if ((w & 0x9F000400u) == 0x0F000000u) return simd_by_elem(c, w, false);
    if ((w & 0xBF208C00u) == 0x0E000800u) return simd_permute(c, w);
    if ((w & 0xBFE08400u) == 0x2E000000u) return simd_ext(c, w);
    if ((w & 0xBFE08C00u) == 0x0E000000u) return simd_tbl(c, w);
    if ((w & 0x9FE08400u) == 0x0E000400u) return simd_copy(c, w, false);
    if ((w & 0xBFBF0000u) == 0x0C000000u || (w & 0xBFA00000u) == 0x0C800000u || (w & 0xBF9F0000u) == 0x0D000000u ||
        (w & 0xBF800000u) == 0x0D800000u)
        return simd_ldst_struct(c, w);
    if ((w & 0x04000000u) && ((w & 0x3A000000u) == 0x28000000u || (w & 0x3B000000u) == 0x39000000u ||
                              (w & 0x3B200000u) == 0x38000000u || (w & 0x3B200C00u) == 0x38200800u))
        return simd_ldst_reg(c, w);
    return int_flags(c, w) || int_plain(c, w);
}

}  // namespace ref
