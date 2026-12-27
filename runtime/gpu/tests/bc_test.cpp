// BCn decoding on blocks built by hand: the colours follow from the BC1-BC5 rules (DirectX's block compression
// documentation); BC6H and BC7 from blocks whose mode makes every texel one known colour.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "check.hpp"
#include "nx/gpu/texture.hpp"

using namespace nx::gpu;

namespace {

std::vector<uint8_t> decode(BcFormat f, std::vector<uint8_t> blocks, uint32_t w, uint32_t h) {
    std::vector<uint8_t> out(size_t(w) * h * bc_decoded_bytes(f), 0xCD);
    CHECK(decode_bc(f, blocks, w, h, 1, out));
    return out;
}

// BC1 with colour0 = red (0xF800), colour1 = blue (0x001F) and index rows 0,1,2,3.
std::vector<uint8_t> bc1_block(bool punch_through) {
    std::vector<uint8_t> b(8);
    const uint16_t c0 = punch_through ? 0x001F : 0xF800, c1 = punch_through ? 0xF800 : 0x001F;  // c0 <= c1: 3 colours
    std::memcpy(b.data(), &c0, 2);
    std::memcpy(b.data() + 2, &c1, 2);
    b[4] = 0x00, b[5] = 0x55, b[6] = 0xAA, b[7] = 0xFF;  // row y: every texel index y
    return b;
}

// The rules of BC1 to BC5 written out plainly, in exact fractions rounded at the end (a decoder may round what
// lies between the ends otherwise, by one step; the ends and the fixed values must be the nearest, as `exact` says).
struct Texel {
    double v[4];
    bool exact[4];
};
Texel plain_colour(const uint8_t* b, int texel, bool four_only, bool alpha) {
    const int c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, index = b[4 + texel / 4] >> (2 * (texel % 4)) & 3;
    const auto part = [](int c, int k) {  // red, green, blue of 5, 6, 5 bits, as fractions of 255
        return k == 0 ? (c >> 11) * 255 / 31.0 : k == 1 ? (c >> 5 & 63) * 255 / 63.0 : (c & 31) * 255 / 31.0;
    };
    Texel t{{0, 0, 0, 255}, {true, true, true, true}};
    const bool four = four_only || c0 > c1;
    if (index == 3 && !four) {
        t.v[3] = alpha ? 0 : 255;
        return t;
    }
    for (int k = 0; k < 3; ++k) {
        const double a = part(c0, k), z = part(c1, k);
        t.v[k] = index == 0 ? a : index == 1 ? z : !four ? (a + z) / 2 : index == 2 ? (2 * a + z) / 3 : (a + 2 * z) / 3;
        t.exact[k] = index < 2;
    }
    return t;
}
void plain_channel(const uint8_t* b, int texel, bool is_signed, double& v, bool& exact) {
    uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) bits |= uint64_t(b[2 + k]) << (8 * k);
    const int index = int(bits >> (3 * texel) & 7);
    const auto end = [&](uint8_t x) { return is_signed ? std::max(double(int8_t(x)), -127.0) : double(x); };
    const double a = end(b[0]), z = end(b[1]);
    exact = index < 2;
    if (index == 0) v = a;
    else if (index == 1) v = z;
    else if (is_signed ? int8_t(b[0]) > int8_t(b[1]) : b[0] > b[1]) v = ((8 - index) * a + (index - 1) * z) / 7;
    else if (index < 6) v = ((6 - index) * a + (index - 1) * z) / 5;
    else v = index == 6 ? (is_signed ? -127 : 0) : (is_signed ? 127 : 255), exact = true;
}
Texel plain(BcFormat f, const uint8_t* b, int texel) {
    const bool is_signed = f == BcFormat::bc4_signed || f == BcFormat::bc5_signed;
    if (f == BcFormat::bc1 || f == BcFormat::bc1_alpha) return plain_colour(b, texel, false, f == BcFormat::bc1_alpha);
    if (f == BcFormat::bc2 || f == BcFormat::bc3) {
        Texel t = plain_colour(b + 8, texel, true, false);
        if (f == BcFormat::bc2) t.v[3] = (b[texel / 2] >> (4 * (texel % 2)) & 15) * 17;
        else plain_channel(b, texel, false, t.v[3], t.exact[3]);
        return t;
    }
    Texel t{{0, 0, 0, is_signed ? 127.0 : 255.0}, {true, true, true, true}};
    plain_channel(b, texel, is_signed, t.v[0], t.exact[0]);
    if (f == BcFormat::bc5 || f == BcFormat::bc5_signed) plain_channel(b + 8, texel, is_signed, t.v[1], t.exact[1]);
    return t;
}
void test_random_blocks() {
    uint32_t seed = 7;
    for (const BcFormat f : {BcFormat::bc1, BcFormat::bc1_alpha, BcFormat::bc2, BcFormat::bc3, BcFormat::bc4,
                             BcFormat::bc4_signed, BcFormat::bc5, BcFormat::bc5_signed}) {
        const bool is_signed = f == BcFormat::bc4_signed || f == BcFormat::bc5_signed;
        double worst = 0;
        int wrong = 0;
        for (int round = 0; round < 20000; ++round) {
            std::vector<uint8_t> b(bc_block_bytes(f));
            for (auto& x : b) seed = seed * 1664525u + 1013904223u, x = uint8_t(seed >> 24);
            if (round % 8 == 0) b[1] = b[0], b[b.size() - 5] = b[b.size() - 7];  // equal ends now and then
            // (Ends of -127 and -128 are the same value: which of the two rules then holds is left open.)
            const auto open = [&](size_t at) { return is_signed && b[at] == 0x81 && b[at + 1] == 0x80; };
            if (open(0) || (b.size() == 16 && open(8))) continue;
            const auto got = decode(f, b, 4, 4);
            for (int k = 0; k < 64; ++k) {
                const Texel want = plain(f, b.data(), k / 4);
                const double value = is_signed ? double(int8_t(got[size_t(k)])) : double(got[size_t(k)]);
                const double off = std::abs(value - want.v[k % 4]);
                worst = std::max(worst, off);
                if (off > (want.exact[k % 4] ? 0.5 : 1.0)) {
                    if (!wrong++)
                        std::printf("bc_test: format %d texel %d part %d: %g, want %g\n", int(f), k / 4, k % 4, value,
                                    want.v[k % 4]);
                }
            }
        }
        if (wrong) std::printf("bc_test: format %d: %d values wrong, by %g at most\n", int(f), wrong, worst);
        CHECK(!wrong);
    }
}

}  // namespace

int main() {
    test_random_blocks();
    CHECK(bc_block_bytes(BcFormat::bc1) == 8 && bc_block_bytes(BcFormat::bc7) == 16);
    CHECK(bc_decoded_bytes(BcFormat::bc6h_signed) == 8 && bc_decoded_bytes(BcFormat::bc3) == 4);

    // BC1, 4 colours: red, blue, 2/3 red + 1/3 blue, 1/3 red + 2/3 blue.
    auto p = decode(BcFormat::bc1, bc1_block(false), 4, 4);
    CHECK(p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255);
    CHECK(p[16 * 1] == 0 && p[16 * 1 + 2] == 255);
    CHECK(p[16 * 2] > 160 && p[16 * 2] < 180 && p[16 * 2 + 2] > 75 && p[16 * 2 + 2] < 95);
    CHECK(p[16 * 3] > 75 && p[16 * 3] < 95 && p[16 * 3 + 2] > 160 && p[16 * 3 + 2] < 180);
    // 3-colour mode: index 3 is transparent black with alpha, black but opaque without.
    auto t = decode(BcFormat::bc1_alpha, bc1_block(true), 4, 4);
    CHECK(t[16 * 3 + 3] == 0);
    auto o = decode(BcFormat::bc1, bc1_block(true), 4, 4);
    CHECK(o[16 * 3] == 0 && o[16 * 3 + 2] == 0 && o[16 * 3 + 3] == 255);
    auto mixed = bc1_block(true);
    mixed[4] = 0xC3;  // the first and last texels in the row select black
    mixed[5] = 0x30;  // only the third texel selects black
    const auto mixed_alpha = decode(BcFormat::bc1_alpha, mixed, 4, 4);
    const auto mixed_opaque = decode(BcFormat::bc1, mixed, 4, 4);
    CHECK(!mixed_alpha[3] && !mixed_alpha[15] && !mixed_alpha[16 + 11]);
    for (size_t i = 0; i < 16; ++i) {
        CHECK(std::memcmp(mixed_alpha.data() + i * 4, mixed_opaque.data() + i * 4, 3) == 0);
        CHECK(mixed_opaque[i * 4 + 3] == 255);
    }

    // BC2: explicit 4-bit alpha (0x0..0xF per texel) over the BC1 colour block.
    std::vector<uint8_t> bc2(16);
    for (int i = 0; i < 8; i++) bc2[i] = uint8_t((2 * i) | (2 * i + 1) << 4);
    auto c1 = bc1_block(false);
    std::memcpy(bc2.data() + 8, c1.data(), 8);
    auto q = decode(BcFormat::bc2, bc2, 4, 4);
    bool alphas = true;
    for (int i = 0; i < 16; i++) alphas &= q[4 * i + 3] == i * 17;
    CHECK(alphas);
    CHECK(q[0] == 255 && q[2] == 0);

    // BC4: endpoints 200 and 100 (6 interpolated values), index 0 and 1 in the first two texels.
    std::vector<uint8_t> bc4 = {200, 100, 0b001'000, 0, 0, 0, 0, 0};
    auto r = decode(BcFormat::bc4, bc4, 4, 4);
    CHECK(r[0] == 200 && r[1] == 0 && r[2] == 0 && r[3] == 255);
    CHECK(r[4] == 100);
    CHECK(r[8] == 200);
    alignas(uint64_t) uint8_t shifted[9] = {};
    std::memcpy(shifted + 1, bc4.data(), bc4.size());
    std::vector<uint8_t> aligned_result(64);
    CHECK(decode_bc(BcFormat::bc4, std::span(shifted).subspan(1), 4, 4, 1, aligned_result) && aligned_result == r);
    // Signed BC4: -127..127 endpoints as SNORM bytes, alpha 127 (1.0).
    std::vector<uint8_t> bc4s = {uint8_t(-100), 50, 0b001'000, 0, 0, 0, 0, 0};
    auto rs = decode(BcFormat::bc4_signed, bc4s, 4, 4);
    CHECK(int8_t(rs[0]) == -100 && rs[4] == 50 && rs[3] == 127);

    // BC5: two BC4 blocks, red then green.
    std::vector<uint8_t> bc5 = {10, 20, 0, 0, 0, 0, 0, 0, 30, 40, 0, 0, 0, 0, 0, 0};
    auto g = decode(BcFormat::bc5, bc5, 4, 4);
    CHECK(g[0] == 10 && g[1] == 30 && g[2] == 0 && g[3] == 255);

    // BC7 mode 6 (one subset, 7-bit endpoints + p bit, 4-bit indices): both endpoints the same colour.
    // Bits: mode 6 = 0b1000000 (bit 6 set), then R0 R1 G0 G1 B0 B1 A0 A1 (7 bits each), P0, P1, then indices.
    std::vector<uint8_t> bc7(16, 0);
    {
        int pos = 0;
        auto put = [&](uint32_t v, int n) {
            for (int i = 0; i < n; i++, pos++) if (v >> i & 1) bc7[pos / 8] |= uint8_t(1u << (pos % 8));
        };
        put(1u << 6, 7);
        const uint32_t rgba[4] = {100, 50, 25, 127};  // 7-bit; with p = 1: (v << 1) | 1
        for (uint32_t c : rgba) put(c, 7), put(c, 7);
        put(1, 1), put(1, 1);
    }
    auto s = decode(BcFormat::bc7, bc7, 4, 4);
    CHECK(s[0] == 201 && s[1] == 101 && s[2] == 51 && s[3] == 255);
    CHECK(s[60] == 201 && s[63] == 255);

    // BC6H: an all-zero block is mode 0 with zero endpoints: black, alpha 1.0 as a half.
    std::vector<uint8_t> bc6(16, 0);
    auto h = decode(BcFormat::bc6h_unsigned, bc6, 4, 4);
    uint16_t px[4];
    std::memcpy(px, h.data(), 8);
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 0x3C00);

    // Compare direct and clipped rows for a two-slice image using both pitches and alignments.
    for (const auto& [format, block] : {std::pair{BcFormat::bc1, &c1}, std::pair{BcFormat::bc4_signed, &bc4s},
                                        std::pair{BcFormat::bc7, &bc7}, std::pair{BcFormat::bc6h_unsigned, &bc6}}) {
        std::vector<uint8_t> blocks;
        for (int i = 0; i < 8; ++i) blocks.insert(blocks.end(), block->begin(), block->end());
        const size_t pixel = bc_decoded_bytes(format);
        const auto reference = decode(format, *block, 4, 4);
        const size_t bytes = 7 * 6 * pixel * 2;
        std::vector<uint8_t> direct(bytes, 0xBC), shifted_output(bytes + 2, 0xBC);
        CHECK(decode_bc(format, blocks, 7, 6, 2, direct));
        CHECK(decode_bc(format, blocks, 7, 6, 2, std::span(shifted_output).subspan(1, bytes)));
        CHECK(shifted_output.front() == 0xBC && shifted_output.back() == 0xBC);
        CHECK(std::equal(direct.begin(), direct.end(), shifted_output.begin() + 1));
        for (size_t slice = 0; slice < 2; ++slice)
            for (size_t y = 0; y < 6; ++y)
                for (size_t x = 0; x < 7; ++x)
                    CHECK(std::memcmp(direct.data() + ((slice * 6 + y) * 7 + x) * pixel,
                                      reference.data() + ((y % 4) * 4 + x % 4) * pixel, pixel) == 0);
    }

    for (const auto& [format, block] : {std::pair{BcFormat::bc4_signed, &bc4s}, std::pair{BcFormat::bc5, &bc5}}) {
        constexpr uint32_t width = 7, height = 6, slices = 2;
        constexpr auto packed = BcOutput::packed;
        const size_t stride = bc_decoded_bytes(format, packed);
        const size_t pixels = width * height * slices;
        std::vector<uint8_t> input(1, 0);
        for (int i = 0; i < 8; ++i) input.insert(input.end(), block->begin(), block->end());
        const auto unaligned = std::span<const uint8_t>(input).subspan(1);
        std::vector<uint8_t> rgba(pixels * 4), output(pixels * stride + 2, 0xBC);
        const auto narrow = std::span(output).subspan(1, pixels * stride);
        CHECK(decode_bc(format, unaligned, width, height, slices, rgba));
        CHECK(!decode_bc(format, unaligned, width, height, slices, narrow.first(narrow.size() - 1), {}, packed));
        CHECK(std::ranges::all_of(output, [](uint8_t value) { return value == 0xBC; }));
        CHECK(decode_bc(format, unaligned, width, height, slices, narrow, {}, packed));
        CHECK(output.front() == 0xBC && output.back() == 0xBC);
        bool equal = true;
        for (size_t i = 0; i < pixels; ++i)
            equal &= std::memcmp(rgba.data() + i * 4, narrow.data() + i * stride, stride) == 0;
        CHECK(equal);
    }

    // A 6x5 image: 2x2 blocks, edges clipped; and refusals.
    std::vector<uint8_t> four;
    for (int k = 0; k < 4; k++) four.insert(four.end(), bc4.begin(), bc4.end());
    std::vector<uint8_t> img(6 * 5 * 4);
    CHECK(decode_bc(BcFormat::bc4, four, 6, 5, 1, img));
    CHECK(img[(4 * 6 + 4) * 4] == 200 && img[(4 * 6 + 5) * 4] == 100);  // texel (4,4): block (1,1) texels (0,0),(1,0)
    CHECK(!decode_bc(BcFormat::bc4, std::span(four).first(24), 6, 5, 1, img));
    CHECK(!decode_bc(BcFormat::bc4, four, 6, 5, 1, std::span(img).first(10)));
    CHECK(!decode_bc(BcFormat::bc4, four, 0, 5, 1, img));
    const auto unknown = static_cast<BcFormat>(255);
    CHECK(!bc_block_bytes(unknown) && !bc_decoded_bytes(unknown) && !decode_bc(unknown, four, 4, 4, 1, img));
    CHECK(!decode_bc(BcFormat::bc1, {}, UINT32_MAX, UINT32_MAX, UINT32_MAX, img));
    std::vector<uint8_t> shared(64, 0x42);
    const auto original = shared;
    CHECK(!decode_bc(BcFormat::bc4, std::span(shared).first(8), 4, 4, 1, shared));
    CHECK(shared == original);
    return test::check_result();
}
