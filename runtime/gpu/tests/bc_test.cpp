// BCn decoding on blocks built by hand: the colours follow from the BC1-BC5 rules (DirectX's block compression
// documentation); BC6H and BC7 from blocks whose mode makes every texel one known colour.
#include <algorithm>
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

}  // namespace

int main() {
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
