// ASTC decoding on hand-encoded blocks whose texels follow from the specification's formulas: void-extent blocks,
// a single-partition RGB direct block (CEM 8) with a 4x4 grid of 2-bit weights and 8-bit endpoints, in linear and
// sRGB decode, reserved encodings, and an image whose edge blocks are clipped.
#include <array>
#include <cstdio>
#include <vector>

#include "check.hpp"
#include "nx/gpu/astc_gpu.hpp"
#include "nx/gpu/texture.hpp"

using namespace nx::gpu;

namespace {

using Block = std::array<uint8_t, 16>;

void put(Block& b, int pos, int n, uint64_t v) {  // (n up to 64)
    for (int i = 0; i < n; i++, pos++)
        if (v >> i & 1) b[pos / 8] |= uint8_t(1u << (pos % 8));
}

Block void_extent(uint16_t r, uint16_t g, uint16_t bl, uint16_t a, bool hdr = false) {
    Block b{};
    put(b, 0, 9, 0x1FC);
    put(b, 9, 1, hdr);
    put(b, 10, 2, 3);
    put(b, 12, 52, (uint64_t{1} << 52) - 1);  // constant color, without coordinate bounds
    put(b, 64, 16, r), put(b, 80, 16, g), put(b, 96, 16, bl), put(b, 112, 16, a);
    return b;
}

constexpr int kV[6] = {10, 200, 20, 100, 250, 30};  // r0 r1 g0 g1 b0 b1: e0 = (10,20,250), e1 = (200,100,30)
int weight_index(int s, int t) { return (s + t) % 4; }

// Block mode 66: weight grid 4x4, QUANT_4 (2-bit weights), one plane. 1 partition, CEM 8, 8-bit colours.
Block direct_rgb() {
    Block b{};
    put(b, 0, 11, 66);
    put(b, 11, 2, 0);
    put(b, 13, 4, 8);
    for (int k = 0; k < 6; k++) put(b, 17 + 8 * k, 8, uint32_t(kV[k]));
    // Weights are stored from bit 127 down: weight k's bit j is block bit 127 - (2k + j).
    for (int t = 0; t < 4; t++)
        for (int s = 0; s < 4; s++) {
            const int k = t * 4 + s, q = weight_index(s, t);
            for (int j = 0; j < 2; j++) put(b, 127 - (2 * k + j), 1, uint32_t(q >> j & 1));
        }
    return b;
}

uint8_t expect(int e0, int e1, int q, bool srgb) {
    static constexpr int kW[4] = {0, 21, 43, 64};  // QUANT_4 unquantized
    const int w = kW[q];
    const uint32_t c0 = srgb ? uint32_t(e0) << 8 | 0x80 : uint32_t(e0) * 257;
    const uint32_t c1 = srgb ? uint32_t(e1) << 8 | 0x80 : uint32_t(e1) * 257;
    return uint8_t(((c0 * uint32_t(64 - w) + c1 * uint32_t(w) + 32) >> 6) >> 8);
}

// Two partitions: an LDR luminance pair and an HDR luminance pair.
Block mixed_luminance(unsigned seed) {
    Block b{};
    put(b, 0, 11, 66);
    put(b, 11, 2, 1);
    put(b, 13, 10, seed);
    put(b, 23, 6, 1);
    put(b, 94, 2, 2);
    put(b, 29, 8, 0x44);
    put(b, 37, 8, 0x44);
    return b;
}

bool is_magenta(const uint8_t* p) { return p[0] == 255 && p[1] == 0 && p[2] == 255 && p[3] == 255; }

}  // namespace

// ---- the whole LDR profile once more, step by step as the specification (Khronos Data Format, ASTC) has it, for
// blocks at random. Nothing here is shared with the decoder.
namespace plain {

struct Bits {
    Block b;
    int operator()(int at, int n) const {  // bits past the end are zero
        int v = 0;
        for (int k = 0; k < n; k++)
            if (at + k >= 0 && at + k < 128) v |= (b[size_t(at + k) / 8] >> ((at + k) % 8) & 1) << k;
        return v;
    }
};

struct Range { int levels, bits, trits, quints; };
constexpr Range kRanges[21] = {{2, 1, 0, 0}, {3, 0, 1, 0}, {4, 2, 0, 0}, {5, 0, 0, 1}, {6, 1, 1, 0}, {8, 3, 0, 0}, {10, 1, 0, 1},
    {12, 2, 1, 0}, {16, 4, 0, 0}, {20, 2, 0, 1}, {24, 3, 1, 0}, {32, 5, 0, 0}, {40, 3, 0, 1}, {48, 4, 1, 0}, {64, 6, 0, 0},
    {80, 4, 0, 1}, {96, 5, 1, 0}, {128, 7, 0, 0}, {160, 5, 0, 1}, {192, 6, 1, 0}, {256, 8, 0, 0}};
int sequence_bits(int n, const Range& r) {
    return n * r.bits + (r.trits ? (8 * n + 4) / 5 : 0) + (r.quints ? (7 * n + 2) / 3 : 0);
}
struct Value { int digit, low; };
std::vector<Value> sequence(const Bits& s, int at, int n, const Range& r) {
    std::vector<Value> out;
    if (!r.trits && !r.quints) {
        for (int k = 0; k < n; k++) out.push_back({0, s(at + k * r.bits, r.bits)});
        return out;
    }
    const int group = r.trits ? 5 : 3, end = at + sequence_bits(n, r);
    constexpr int kTrit[5] = {2, 2, 1, 2, 1}, kQuint[3] = {3, 2, 2};
    while (int(out.size()) < n) {
        int packed = 0, have = 0, low[5]{};
        for (int k = 0; k < group; k++) {
            const auto take = [&](int count) {  // (a last group cut short: what is missing is zero)
                int v = 0;
                for (int j = 0; j < count; j++, at++)
                    if (at < end) v |= s(at, 1) << j;
                return v;
            };
            low[k] = take(r.bits);
            const int more = r.trits ? kTrit[k] : kQuint[k];
            packed |= take(more) << have, have += more;
        }
        int d[5]{};
        const auto bit = [](int v, int k) { return v >> k & 1; };
        if (r.trits) {
            int c;
            if ((packed >> 2 & 7) == 7) c = (packed >> 5 & 7) << 2 | (packed & 3), d[4] = d[3] = 2;
            else {
                c = packed & 31;
                if ((packed >> 5 & 3) == 3) d[4] = 2, d[3] = bit(packed, 7);
                else d[4] = bit(packed, 7), d[3] = packed >> 5 & 3;
            }
            if ((c & 3) == 3) d[2] = 2, d[1] = bit(c, 4), d[0] = bit(c, 3) << 1 | (bit(c, 2) & ~bit(c, 3) & 1);
            else if ((c >> 2 & 3) == 3) d[2] = d[1] = 2, d[0] = c & 3;
            else d[2] = bit(c, 4), d[1] = c >> 2 & 3, d[0] = bit(c, 1) << 1 | (bit(c, 0) & ~bit(c, 1) & 1);
        } else if ((packed >> 1 & 3) == 3 && (packed >> 5 & 3) == 0) {
            const int no = ~bit(packed, 0) & 1;
            d[2] = bit(packed, 0) << 2 | (bit(packed, 4) & no) << 1 | (bit(packed, 3) & no), d[1] = d[0] = 4;
        } else {
            int c;
            if ((packed >> 1 & 3) == 3) d[2] = 4, c = (packed >> 3 & 3) << 3 | (~(packed >> 5) & 3) << 1 | (packed & 1);
            else d[2] = packed >> 5 & 3, c = packed & 31;
            if ((c & 7) == 5) d[1] = 4, d[0] = c >> 3 & 3;
            else d[1] = c >> 3 & 3, d[0] = c & 7;
        }
        for (int k = 0; k < group && int(out.size()) < n; k++) out.push_back({d[k], low[k]});
    }
    return out;
}
int widen(int v, int from, int to) {  // the bits repeated from the top
    int r = 0;
    for (int k = 0; k < to; k++) r |= (v >> (from - 1 - k % from) & 1) << (to - 1 - k);
    return r;
}
// The pattern of B in the specification's tables: 'a' is the lowest bit.
int spread(const char* pattern, int low) {
    int r = 0;
    for (; *pattern; pattern++) r = r << 1 | (*pattern == '0' ? 0 : low >> (*pattern - 'a') & 1);
    return r;
}
int colour(Value v, const Range& r) {
    if (!r.trits && !r.quints) return widen(v.low, r.bits, 8);
    static constexpr const char* kB3[7] = {"", "0", "b000b0bb0", "cb000cbcb", "dcb000dcb", "edcb000ed", "fedcb000f"};
    static constexpr const char* kB5[6] = {"", "0", "b0000bb00", "cb0000cbc", "dcb0000dc", "edcb0000e"};
    constexpr int kC3[7] = {0, 204, 93, 44, 22, 11, 5}, kC5[6] = {0, 113, 54, 26, 13, 6};
    const int a = v.low & 1 ? 0x1FF : 0;
    const int t = (v.digit * (r.trits ? kC3[r.bits] : kC5[r.bits]) + spread(r.trits ? kB3[r.bits] : kB5[r.bits], v.low)) ^ a;
    return (a & 0x80) | t >> 2;
}
int weight(Value v, const Range& r) {
    int w;
    if (!r.trits && !r.quints) w = widen(v.low, r.bits, 6);
    else if (!r.bits) w = r.trits ? std::array{0, 32, 63}[size_t(v.digit)] : std::array{0, 16, 32, 47, 63}[size_t(v.digit)];
    else {
        static constexpr const char* kB3[4] = {"", "0", "b000b0b", "cb000cb"};
        static constexpr const char* kB5[3] = {"", "0", "b0000b0"};
        constexpr int kC3[4] = {0, 50, 23, 11}, kC5[3] = {0, 28, 13};
        const int a = v.low & 1 ? 0x7F : 0;
        const int t = (v.digit * (r.trits ? kC3[r.bits] : kC5[r.bits]) + spread(r.trits ? kB3[r.bits] : kB5[r.bits], v.low)) ^ a;
        w = (a & 0x20) | t >> 2;
    }
    return w > 32 ? w + 1 : w;
}
int partition_of(int index, int x, int y, int count, bool small) {
    if (count == 1) return 0;
    if (small) x *= 2, y *= 2;
    const uint32_t seed = uint32_t(index + (count - 1) * 1024);
    uint32_t p = seed;
    p ^= p >> 15, p -= p << 17, p += p << 7, p += p << 4, p ^= p >> 5;
    p += p << 16, p ^= p >> 7, p ^= p >> 3, p ^= p << 6, p ^= p >> 17;
    constexpr int kAt[8] = {0, 4, 8, 12, 16, 20, 24, 28};
    int s[8];
    const int odd = count == 3 ? 6 : 5, two = seed & 2 ? 4 : 5;
    const int first = seed & 1 ? two : odd, second = seed & 1 ? odd : two;
    for (int k = 0; k < 8; k++) s[k] = int(p >> kAt[k] & 15), s[k] = s[k] * s[k] >> (k % 2 ? second : first);
    int v[4] = {s[0] * x + s[1] * y + int(p >> 14), s[2] * x + s[3] * y + int(p >> 10), s[4] * x + s[5] * y + int(p >> 6),
                s[6] * x + s[7] * y + int(p >> 2)};
    int best = 0;
    for (int k = 0; k < 4; k++) {
        v[k] = k < count ? v[k] & 63 : 0;
        if (v[k] > v[best]) best = k;
    }
    return best;
}
struct Ends { int e[2][4]; };
bool ends_of(int mode, const int* v, Ends& out) {
    const auto clamp = [](int x) { return x < 0 ? 0 : x > 255 ? 255 : x; };
    const auto set = [&](int k, int r, int g, int b, int a) { out.e[k][0] = clamp(r), out.e[k][1] = clamp(g), out.e[k][2] = clamp(b), out.e[k][3] = clamp(a); };
    const auto contracted = [&](int k, int r, int g, int b, int a) { set(k, (r + b) >> 1, (g + b) >> 1, b, a); };
    int base[4], off[4];
    for (int k = 0; k < 4 && 2 * k + 1 < ((mode >> 2) + 1) * 2; k++) {  // bit_transfer_signed
        base[k] = v[2 * k] >> 1 | (v[2 * k + 1] & 0x80), off[k] = v[2 * k + 1] >> 1 & 63;
        if (off[k] & 32) off[k] -= 64;
    }
    switch (mode) {
    case 0: set(0, v[0], v[0], v[0], 255), set(1, v[1], v[1], v[1], 255); return true;
    case 1: {
        const int l = v[0] >> 2 | (v[1] & 0xC0), h = l + (v[1] & 63);
        set(0, l, l, l, 255), set(1, h, h, h, 255);
        return true;
    }
    case 4: set(0, v[0], v[0], v[0], v[2]), set(1, v[1], v[1], v[1], v[3]); return true;
    case 5: {
        const int h = base[0] + off[0];
        set(0, base[0], base[0], base[0], base[1]), set(1, h, h, h, base[1] + off[1]);
        return true;
    }
    case 6:
    case 10:
        set(0, v[0] * v[3] >> 8, v[1] * v[3] >> 8, v[2] * v[3] >> 8, mode == 6 ? 255 : v[4]);
        set(1, v[0], v[1], v[2], mode == 6 ? 255 : v[5]);
        return true;
    case 8:
    case 12: {
        const int a0 = mode == 8 ? 255 : v[6], a1 = mode == 8 ? 255 : v[7];
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) set(0, v[0], v[2], v[4], a0), set(1, v[1], v[3], v[5], a1);
        else contracted(0, v[1], v[3], v[5], a1), contracted(1, v[0], v[2], v[4], a0);
        return true;
    }
    case 9:
    case 13: {
        const int a0 = mode == 9 ? 255 : base[3], a1 = mode == 9 ? 255 : base[3] + off[3];
        const int r = base[0] + off[0], g = base[1] + off[1], b = base[2] + off[2];
        if (off[0] + off[1] + off[2] >= 0) set(0, base[0], base[1], base[2], a0), set(1, r, g, b, a1);
        else contracted(0, r, g, b, a1), contracted(1, base[0], base[1], base[2], a0);
        return true;
    }
    default: return false;  // HDR
    }
}

// False for a block that is reserved, impossible or HDR (its texels are then not looked at one by one).
bool decode(const Block& block, int bw, int bh, bool srgb, std::vector<uint8_t>& out) {
    const Bits s{block};
    out.assign(size_t(bw * bh * 4), 0);
    if (s(0, 9) == 0x1FC) {
        if (s(9, 1) || s(10, 2) != 3) return false;
        const int s0 = s(12, 13), s1 = s(25, 13), t0 = s(38, 13), t1 = s(51, 13);
        if (!(s0 == 8191 && s1 == 8191 && t0 == 8191 && t1 == 8191) && (s0 >= s1 || t0 >= t1)) return false;
        for (size_t k = 0; k < out.size(); k++) out[k] = uint8_t(s(64 + 16 * int(k % 4), 16) >> 8);
        return true;
    }
    int r, w, h, high = s(9, 1), dual = s(10, 1);
    const int a = s(5, 2), b = s(7, 2);
    if (s(0, 2)) {
        r = s(0, 2) << 1 | s(4, 1);
        switch (s(2, 2)) {
        case 0: w = b + 4, h = a + 2; break;
        case 1: w = b + 8, h = a + 2; break;
        case 2: w = a + 2, h = b + 8; break;
        default:
            if (s(8, 1)) w = s(7, 1) + 2, h = a + 2;
            else w = a + 2, h = s(7, 1) + 6;
        }
    } else {
        r = s(2, 2) << 1 | s(4, 1);
        if (!s(2, 2)) return false;
        switch (b) {
        case 0: w = 12, h = a + 2; break;
        case 1: w = a + 2, h = 12; break;
        case 2: w = a + 6, h = s(9, 2) + 6, high = dual = 0; break;
        default:
            if (a > 1) return false;
            w = a ? 10 : 6, h = a ? 6 : 10;
        }
    }
    if (r < 2) return false;
    const Range& wr = kRanges[size_t(r - 2 + (high ? 6 : 0))];
    const int planes = dual + 1, weights = w * h * planes, weight_bits = sequence_bits(weights, wr);
    const int parts = s(11, 2) + 1;
    if (w > bw || h > bh || weights > 64 || weight_bits < 24 || weight_bits > 96 || (dual && parts == 4)) return false;
    int modes[4]{}, at = 17, below = 128 - weight_bits;
    if (parts == 1) modes[0] = s(13, 4);
    else {
        at = 29;
        const int field = s(23, 6);
        if (!(field & 3)) for (int& m : modes) m = field >> 2;
        else {
            const int extra = 3 * parts - 4;
            below -= extra;
            const int all = field | s(below, extra) << 6;
            for (int k = 0; k < parts; k++)
                modes[k] = ((all & 3) - 1 + (all >> (2 + k) & 1)) * 4 + (all >> (2 + parts + 2 * k) & 3);
        }
    }
    if (dual) below -= 2;
    const int second = dual ? s(below, 2) : -1;
    int count = 0;
    for (int k = 0; k < parts; k++) count += (modes[k] / 4 + 1) * 2;
    if (count > 18) return false;
    int range = 20;
    while (range >= 0 && sequence_bits(count, kRanges[size_t(range)]) > below - at) range--;
    if (range < 4) return false;  // fewer than six levels
    const auto values = sequence(s, at, count, kRanges[size_t(range)]);
    std::vector<int> v;
    for (const Value& x : values) v.push_back(colour(x, kRanges[size_t(range)]));
    v.resize(26);
    Ends ends[4]{};
    for (int k = 0, from = 0; k < parts; from += (modes[k++] / 4 + 1) * 2)
        if (!ends_of(modes[k], v.data() + from, ends[k])) return false;
    Bits turned{};
    for (int k = 0; k < 128; k++) turned.b[size_t(k) / 8] |= uint8_t(s(127 - k, 1) << (k % 8));
    std::vector<int> grid;
    for (const Value& x : sequence(turned, 0, weights, wr)) grid.push_back(weight(x, wr));
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) {
            const int gs = ((1024 + bw / 2) / (bw - 1) * x * (w - 1) + 32) >> 6, gt = ((1024 + bh / 2) / (bh - 1) * y * (h - 1) + 32) >> 6;
            const int fs = gs & 15, ft = gt & 15, w11 = (fs * ft + 8) >> 4, w10 = ft - w11, w01 = fs - w11, w00 = 16 - fs - ft + w11;
            const auto at_grid = [&](int gx, int gy, int plane, int part) {  // (a corner with no weight can lie outside)
                return part ? grid[size_t((gy * w + gx) * planes + plane)] * part : 0;
            };
            const Ends& e = ends[partition_of(s(13, 10), x, y, parts, bw * bh < 31)];
            for (int c = 0; c < 4; c++) {
                const int plane = c == second, i = gs >> 4, j = gt >> 4;
                const int f = (at_grid(i, j, plane, w00) + at_grid(i + 1, j, plane, w01) + at_grid(i, j + 1, plane, w10) +
                               at_grid(i + 1, j + 1, plane, w11) + 8) >> 4;
                const auto wide = [&](int value) { return srgb && c < 3 ? value << 8 | 0x80 : value * 257; };
                out[size_t((y * bw + x) * 4 + c)] = uint8_t(((wide(e.e[0][c]) * (64 - f) + wide(e.e[1][c]) * f + 32) >> 6) >> 8);
            }
        }
    return true;
}

void test() {
    constexpr int kSizes[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    uint32_t seed = 5;
    int good = 0, wrong = 0;
    for (const auto& size : kSizes)
        for (int round = 0; round < 6000; round++) {
            Block b;
            for (auto& x : b) seed = seed * 1664525u + 1013904223u, x = uint8_t(seed >> 24);
            if (round % 50 == 0) b[0] = 0xFC, b[1] = uint8_t(b[1] | 0x0D), b[1] &= uint8_t(0xFD);  // void extents
            const bool srgb = round % 2;
            std::vector<uint8_t> want, got(size_t(size[0] * size[1] * 4));
            const bool ok = decode(b, size[0], size[1], srgb, want);
            const bool said = decode_astc_block(b.data(), uint32_t(size[0]), uint32_t(size[1]), srgb, got.data());
            good += ok;
            if (ok == said && (!ok || want == got)) continue;
            if (wrong++ < 12) {
                size_t k = 0;
                while (k + 1 < got.size() && got[k] == want[k]) k++;
                std::printf("astc_test: %dx%d round %d, mode %d, %d parts, first ends %d: %s", size[0], size[1], round,
                            Bits{b}(0, 11), Bits{b}(11, 2) + 1, Bits{b}(13, 4), ok != said ? (ok ? "refused\n" : "taken\n") : "");
                if (ok == said) std::printf("texel %zu part %zu: %d, want %d\n", k / 4, k % 4, got[k], want[k]);
            }
        }
    std::printf("astc_test: %d of %d random blocks valid, %d differ\n", good, 14 * 6000, wrong);
    CHECK(!wrong);
    CHECK(good > 5000);
}

}  // namespace plain

int main() {
    plain::test();
    uint8_t px[12 * 12 * 4];
    // Void extent: the top byte of each 16-bit channel, every texel.
    Block ve = void_extent(0xAB00, 0x1200, 0xFF00, 0x8000);
    CHECK(decode_astc_block(ve.data(), 6, 5, false, px));
    CHECK(px[0] == 0xAB && px[1] == 0x12 && px[2] == 0xFF && px[3] == 0x80);
    CHECK(px[4 * 29] == 0xAB && px[4 * 29 + 3] == 0x80);
    Block hdr = void_extent(0, 0, 0, 0, true);
    CHECK(!decode_astc_block(hdr.data(), 4, 4, false, px));
    CHECK(is_magenta(px));
    Block reserved = ve;
    reserved[1] &= 0xFBu;
    CHECK(!decode_astc_block(reserved.data(), 4, 4, false, px) && is_magenta(px));
    Block extent = ve;
    extent[1] &= 0x0F;
    for (size_t i = 2; i < 8; ++i) extent[i] = 0;
    CHECK(!decode_astc_block(extent.data(), 4, 4, false, px) && is_magenta(px));
    put(extent, 25, 13, 256);
    put(extent, 51, 13, 256);
    CHECK(decode_astc_block(extent.data(), 4, 4, false, px) && px[0] == 0xAB);
    CHECK(!decode_astc_block(nullptr, 4, 4, false, px) && !decode_astc_block(ve.data(), 4, 4, false, nullptr));

    bool found_mixed = false;
    for (unsigned seed = 0; seed < 1024 && !found_mixed; ++seed) {
        const auto mixed = mixed_luminance(seed);
        const bool pure_ldr = decode_astc_block(mixed.data(), 4, 4, false, px);
        size_t ordinary = 0, magenta = 0;
        for (size_t i = 0; i < 16; ++i) {
            const uint8_t* texel = px + 4 * i;
            ordinary += texel[0] == 0x44 && texel[1] == 0x44 && texel[2] == 0x44 && texel[3] == 0xFF;
            magenta += is_magenta(texel);
        }
        found_mixed = !pure_ldr && ordinary != 0 && magenta != 0 && ordinary + magenta == 16;
    }
    CHECK(found_mixed);

    // Direct RGB, linear and sRGB.
    const int e0[3] = {kV[0], kV[2], kV[4]}, e1[3] = {kV[1], kV[3], kV[5]};
    Block d = direct_rgb();
    for (bool srgb : {false, true}) {
        CHECK(decode_astc_block(d.data(), 4, 4, srgb, px));
        bool all = true;
        for (int t = 0; t < 4; t++)
            for (int s = 0; s < 4; s++) {
                const uint8_t* p = px + 4 * (t * 4 + s);
                for (int c = 0; c < 3; c++) all &= p[c] == expect(e0[c], e1[c], weight_index(s, t), srgb);
                all &= p[3] == 255;
            }
        CHECK(all);
    }
    // The same 4x4 weight grid on a bigger block is legal (the grid is interpolated): corners are exact.
    CHECK(decode_astc_block(d.data(), 8, 8, false, px));
    CHECK(px[0] == expect(e0[0], e1[0], weight_index(0, 0), false));
    CHECK(px[4 * 63] == expect(e0[0], e1[0], weight_index(3, 3), false));

    // Reserved block mode (all zero) and a block size outside 4..12.
    Block zero{};
    CHECK(!decode_astc_block(zero.data(), 4, 4, false, px));
    CHECK(is_magenta(px));
    CHECK(!decode_astc_block(ve.data(), 3, 3, false, px));

    // An image of 10x7 texels in 4x4 blocks (3x2 blocks, the last column and row clipped), 2 slices.
    std::vector<uint8_t> blocks;
    for (int z = 0; z < 2; z++)
        for (int by = 0; by < 2; by++)
            for (int bx = 0; bx < 3; bx++) {
                Block b = void_extent(uint16_t((bx * 50) << 8), uint16_t((by * 100) << 8), uint16_t((z * 200) << 8), 0xFF00);
                blocks.insert(blocks.end(), b.begin(), b.end());
            }
    blocks.insert(blocks.end(), zero.begin(), zero.end());  // a 13th block the image does not use
    std::vector<uint8_t> rgba(10 * 7 * 2 * 4);
    CHECK(decode_astc(blocks, 10, 7, 2, 4, 4, false, rgba) == 0);
    auto at = [&](int x, int y, int z) { return rgba.data() + ((z * 7 + y) * 10 + x) * 4; };
    CHECK(at(0, 0, 0)[0] == 0 && at(0, 0, 0)[1] == 0);
    CHECK(at(9, 6, 0)[0] == 100 && at(9, 6, 0)[1] == 100 && at(9, 6, 0)[2] == 0);
    CHECK(at(4, 3, 1)[0] == 50 && at(4, 3, 1)[1] == 0 && at(4, 3, 1)[2] == 200);
    CHECK(at(5, 4, 1)[1] == 100);
    // Too few blocks: nothing decoded, every block counted bad.
    CHECK(decode_astc(std::span(blocks).first(16), 10, 7, 2, 4, 4, false, rgba) == 12);
    CHECK(decode_astc({}, UINT32_MAX, UINT32_MAX, UINT32_MAX, 4, 4, false, rgba) == UINT64_MAX);
    std::vector<uint8_t> shared(64, 0x42);
    const auto original = shared;
    CHECK(decode_astc(std::span(shared).first(16), 4, 4, 1, 4, 4, false, shared) == 1);
    CHECK(shared == original);

    // The GPU decoder's module is there and is SPIR-V.
    auto spv = astc_decode_spirv();
    CHECK(spv.size() > 100 && spv[0] == 0x07230203);
    return test::check_result();
}
