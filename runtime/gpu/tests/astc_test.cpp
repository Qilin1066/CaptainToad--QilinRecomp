// ASTC decoding on hand-encoded blocks whose texels follow from the specification's formulas: void-extent blocks,
// a single-partition RGB direct block (CEM 8) with a 4x4 grid of 2-bit weights and 8-bit endpoints, in linear and
// sRGB decode, reserved encodings, and an image whose edge blocks are clipped.
#include <array>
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

int main() {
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
