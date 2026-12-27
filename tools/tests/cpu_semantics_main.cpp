// The run side of tools/tests/cpu_semantics_test.py: each lifted form from random and edge-case registers, against
// the reference model (cpu_ref.h). Prints every form that differs, with its first differing input; exit 1 if any does.
//
//   cpu_semantics <runs per form>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "cpu_ref.h"
#include "cpu_semantics.h"

namespace {

uint64_t g_seed = 0x5EED5EEDull;
uint64_t next() {
    uint64_t x = (g_seed += 0x9E3779B97F4A7C15ull);
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Edge cases: zeros, infinities, quiet and signalling NaNs with payloads, denormals, the normal limits, halfway
// values for the roundings, and the saturation limits of the integer conversions.
const uint32_t kF32[] = {
    0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7FC12345, 0xFFD54321, 0x7F800001,
    0x7FA00000, 0xFF812345, 0x00000001, 0x80000001, 0x007FFFFF, 0x00400000, 0x00200000, 0x001FFFFF, 0x00800000,
    0x80800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x3F800000, 0xBF800000, 0x3F000000, 0xBF000000, 0x3FC00000, 0xBFC00000,
    0x40200000, 0xC0200000, 0x40600000, 0x3EFFFFFF, 0x4F000000, 0xCF000000, 0x4EFFFFFF, 0xCF000001, 0x4F800000,
    0x4F7FFFFF, 0x5F000000, 0xDF000000, 0x5EFFFFFF, 0x5F800000, 0x5F7FFFFF, 0x7E800000, 0x7F000000, 0x3F7FFFFF,
    0x3F800001, 0x40000000, 0x40800000, 0x3E800000, 0x4B000000, 0x4B000001, 0xCB000001, 0x4AFFFFFF, 0x3F400000,
    0x00C00000, 0x477FE000, 0x3EAAAAAB, 0x40490FDB, 0x2F800000, 0x1F800000,
};
const uint64_t kF64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull, 0x7FF8000000000000ull,
    0xFFF8000000000000ull, 0x7FF8000012345678ull, 0x7FF0000000000001ull, 0xFFF4000000000000ull, 0x0000000000000001ull,
    0x000FFFFFFFFFFFFFull, 0x0010000000000000ull, 0x7FEFFFFFFFFFFFFFull, 0x3FF0000000000000ull, 0xBFF0000000000000ull,
    0x3FE0000000000000ull, 0x3FF8000000000000ull, 0x4004000000000000ull, 0xC004000000000000ull, 0x41DFFFFFFFC00000ull,
    0x41E0000000000000ull, 0xC1E0000000000000ull, 0xC1E0000000200000ull, 0x41EFFFFFFFE00000ull, 0x41F0000000000000ull,
    0x43E0000000000000ull, 0xC3E0000000000000ull, 0x43F0000000000000ull, 0x43DFFFFFFFFFFFFFull, 0x4330000000000001ull,
    0x36A0000000000000ull, 0x380FFFFFFFFFFFFFull, 0x47EFFFFFE0000000ull, 0x47EFFFFFF0000000ull, 0x3FD5555555555555ull,
};
const uint64_t kInt[] = {0, 1, 2, 0xFFFFFFFFFFFFFFFFull, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFFF80000000ull,
                         0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, 0x100000000ull, 0x8000, 0x7FFF, 0xFFFF, 0x80, 0x7F,
                         0xFF};

uint32_t pick_f32() {
    switch (next() % 4) {
    case 0: return kF32[next() % std::size(kF32)];
    case 1: {
        float f = float(int64_t(next() % 2000001) - 1000000) / 1000.0f;
        return std::bit_cast<uint32_t>(f);
    }
    case 2: {
        float f = float(int64_t(next() % 20001) - 10000) / 4.0f;  // halves and quarters
        return std::bit_cast<uint32_t>(f);
    }
    default: return uint32_t(next());
    }
}
uint64_t pick_f64() {
    switch (next() % 4) {
    case 0: return kF64[next() % std::size(kF64)];
    case 1: return std::bit_cast<uint64_t>(double(int64_t(next() % 2000001) - 1000000) / 1000.0);
    case 2: return std::bit_cast<uint64_t>(double(int64_t(next() % 20001) - 10000) / 4.0);
    default: return next();
    }
}
uint64_t pick_int() {
    switch (next() % 3) {
    case 0: return kInt[next() % std::size(kInt)];
    case 1: return next() % 64;
    default: return next();
    }
}

uint8_t g_mem[2][4096];

void random_state(nx::CPU& c, const sem::Form& f) {
    c = nx::CPU{};
    for (int k = 0; k < 32; k++) c.x[k] = pick_int();
    for (auto& v : c.v) {
        const uint64_t kind = next() % 8;
        for (int k = 0; k < 2; k++) {
            if (kind < 3) v.u32[2 * k] = pick_f32(), v.u32[2 * k + 1] = pick_f32();
            else if (kind < 5) v.u64[k] = pick_f64();
            else if (kind < 7) v.u64[k] = pick_int();
            else v.u64[k] = next();
        }
    }
    ref::set_nzcv(c, int(next() & 15));
    for (auto& b : g_mem[0]) b = uint8_t(next());
    if (f.base >= 0) c.x[f.base] = reinterpret_cast<uint64_t>(&g_mem[0][1024]);
    if (f.index >= 0) c.x[f.index] = (next() % 32) * 4;
}

std::string hex(const void* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t k = n; k-- > 0;) {
        std::snprintf(b, sizeof b, "%02x", static_cast<const uint8_t*>(p)[k]);
        s += b;
        if (k && k % 4 == 0) s += '_';
    }
    return s;
}

bool nan32(uint32_t x) { return (x & 0x7F800000u) == 0x7F800000u && (x & 0x7FFFFFu); }
bool nan64(uint64_t x) { return (x & 0x7FF0000000000000ull) == 0x7FF0000000000000ull && (x & 0xFFFFFFFFFFFFFull); }

// 0 equal, 1 NaN results that differ only in the sign bit, 2 NaN payloads, 3 anything else.
int compare(const nx::CPU& a, const nx::CPU& b, bool flags, std::string* what) {
    int worst = 0;
    for (int k = 0; k < 32; k++)
        if (a.x[k] != b.x[k]) {
            if (what) *what += " x" + std::to_string(k) + "=" + hex(&a.x[k], 8) + " want " + hex(&b.x[k], 8);
            worst = 3;
        }
    for (int k = 0; k < 32; k++) {
        if (!std::memcmp(&a.v[k], &b.v[k], 16)) continue;
        int kind = 1;
        for (int h = 0; h < 2; h++) {
            const uint64_t x = a.v[k].u64[h], y = b.v[k].u64[h];
            if (x == y) continue;
            int lane = 3;
            if (nan64(x) && nan64(y)) lane = ((x ^ y) == (1ull << 63)) ? 1 : 2;
            else {
                lane = 0;
                for (int w = 0; w < 2; w++) {
                    const uint32_t p = uint32_t(x >> (32 * w)), q = uint32_t(y >> (32 * w));
                    if (p == q) continue;
                    if (!(nan32(p) && nan32(q))) lane = 3;
                    else lane = std::max(lane, (p ^ q) == 0x80000000u ? 1 : 2);
                }
            }
            kind = std::max(kind, lane);
        }
        if (what) *what += " v" + std::to_string(k) + "=" + hex(&a.v[k], 16) + " want " + hex(&b.v[k], 16);
        worst = std::max(worst, kind);
    }
    if (flags && (a.nf != b.nf || a.zf != b.zf || a.cf != b.cf || a.vf != b.vf)) {
        if (what)
            *what += " nzcv=" + std::to_string(a.nf) + std::to_string(a.zf) + std::to_string(a.cf) + std::to_string(a.vf) +
                     " want " + std::to_string(b.nf) + std::to_string(b.zf) + std::to_string(b.cf) + std::to_string(b.vf);
        worst = 3;
    }
    return worst;
}

std::string inputs(const nx::CPU& c, const sem::Form& f) {
    std::string s;
    for (int k = 0; k < 32; k++)
        if (f.vin >> k & 1) s += " v" + std::to_string(k) + "=" + hex(&c.v[k], 16);
    for (int k = 0; k < 32; k++)
        if (f.xin >> k & 1) s += " x" + std::to_string(k) + "=" + hex(&c.x[k], 8);
    s += " nzcv=" + std::to_string(c.nf) + std::to_string(c.zf) + std::to_string(c.cf) + std::to_string(c.vf);
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::atoi(argv[1]) : 2000;
    int bad = 0, nan_sign = 0, nan_payload = 0, noref = 0;
    static const char* kKinds[] = {"", "default-NaN sign", "NaN payload", "VALUE"};
    // Estimates the architecture documents (1/1, 1/3, 1/sqrt(1), 1/sqrt(2), 1/sqrt(4)), for both models.
    static const uint32_t kRecpe[][2] = {{0x3F800000, 0x3F7F8000}, {0x40400000, 0x3EAA8000}};
    static const uint32_t kRsqrte[][2] = {{0x3F800000, 0x3F7F8000}, {0x40000000, 0x3F348000}, {0x40800000, 0x3EFF8000}};
    for (const auto& k : kRecpe)
        if (ref::fp_recpe(k[0], 32) != k[1] || std::bit_cast<uint32_t>(nx::frecpe(std::bit_cast<float>(k[0]))) != k[1])
            std::printf("FAIL   frecpe(%08x) is not %08x\n", k[0], k[1]), bad++;
    for (const auto& k : kRsqrte)
        if (ref::fp_rsqrte(k[0], 32) != k[1] || std::bit_cast<uint32_t>(nx::frsqrte(std::bit_cast<float>(k[0]))) != k[1])
            std::printf("FAIL   frsqrte(%08x) is not %08x\n", k[0], k[1]), bad++;
    // Older generated files pass the CRC polynomial as an argument. Check both instruction families.
    constexpr uint64_t first_eight = 0x3837363534333231ull;  // "12345678" in the instruction's byte order
    const auto ieee = nx::crc32<8>(0xFFFFFFFFu, first_eight, 0xEDB88320u);
    const auto castagnoli = nx::crc32<8>(0xFFFFFFFFu, first_eight, 0x82F63B78u);
    if (~nx::crc32<1>(ieee, '9', 0xEDB88320u) != 0xCBF43926u ||
        ~nx::crc32<1>(castagnoli, '9', 0x82F63B78u) != 0xE3069283u)
        std::printf("FAIL   old CRC calls disagree with the standard check values\n"), bad++;
    for (size_t i = 0; i < sem::count; i++) {
        const sem::Form& f = sem::forms[i];
        for (int variant = 0; variant < 2; variant++) {
            const nx::Fn fn = variant ? f.opt : f.plain;
            int worst = 0, hits = 0;
            std::string first;
            for (int r = 0; r < runs; r++) {
                nx::CPU in, a, b;
                random_state(in, f);
                std::memcpy(g_mem[1], g_mem[0], sizeof g_mem[0]);
                // The reference, on the copy of memory (its address registers are moved over).
                b = in;
                const uint64_t shift = reinterpret_cast<uint64_t>(g_mem[1]) - reinterpret_cast<uint64_t>(g_mem[0]);
                if (f.base >= 0) b.x[f.base] += shift;
                bool ok = true;
                for (int k = 0; k < f.nwords && ok; k++) ok = ref::step(b, f.words[k]);
                if (!ok) {
                    if (variant == 0) std::printf("NOREF  %08x %s\n", f.words[0], f.text);
                    noref++;
                    break;
                }
                if (f.base >= 0) b.x[f.base] -= shift;
                a = in;
                fn(a);
                std::string what;
                int kind = compare(a, b, !variant || f.flags_kept, &what);
                if (std::memcmp(g_mem[0], g_mem[1], sizeof g_mem[0])) {
                    kind = 3;
                    for (size_t k = 0; k < sizeof g_mem[0]; k++)
                        if (g_mem[0][k] != g_mem[1][k]) {
                            what += " mem[" + std::to_string(int(k) - 1024) + "]=" + hex(&g_mem[0][k], 1) + " want " +
                                    hex(&g_mem[1][k], 1);
                            break;
                        }
                }
                if (kind) {
                    hits++;
                    if (kind > worst) {
                        worst = kind;
                        first = "  in:" + inputs(in, f) + "\n  got/want:" + what;
                    }
                }
            }
            if (worst) {
                std::printf("%-6s %08x %-40s %s: %s in %d of %d runs\n%s\n", worst == 3 ? "FAIL" : "note", f.words[0],
                            f.text, variant ? "opt" : "plain", kKinds[worst], hits, runs, first.c_str());
                if (worst == 3) bad++;
                else if (worst == 1) nan_sign++;
                else nan_payload++;
            }
        }
    }
    std::printf("cpu semantics: %zu forms x %d runs x 2 variants: %d differ in value, %d only in a default NaN's sign, "
                "%d only in NaN payloads, %d without a reference\n",
                sem::count, runs, bad, nan_sign, nan_payload, noref);
    return bad || noref ? 1 : 0;
}
