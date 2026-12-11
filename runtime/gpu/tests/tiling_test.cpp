// Block-linear <-> linear against a reference that computes every byte's address from the GOB formula (Tegra X1
// TRM, "Block Linear"; the same formula deko3d and the emulators use), on surfaces with edge cases: rows that are
// not a multiple of 64 bytes, heights that are not a multiple of 8, block heights and depths 1..32, 3D.
#include <cstring>
#include <random>
#include <vector>

#include "check.hpp"
#include "nx/gpu/texture.hpp"

using namespace nx::gpu;

namespace {

uint64_t div_up(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

// Address of byte (x_byte, y, z) of a block-linear surface.
uint64_t address(const Surface& s, uint64_t xb, uint64_t y, uint64_t z) {
    const uint64_t bh = uint64_t(1) << s.block_height_log2, bd = uint64_t(1) << s.block_depth_log2;
    const uint64_t gobs_x = div_up(uint64_t(s.width) * s.bytes_per_element, 64);
    const uint64_t blocks_y = div_up(s.height, 8 * bh);
    const uint64_t block_bytes = 512 * bh * bd;
    const uint64_t block_index = ((z / bd) * blocks_y + (y / (8 * bh))) * gobs_x + xb / 64;
    const uint64_t gob_in_block = (z % bd) * bh + (y / 8) % bh;
    const uint64_t gx = xb % 64, gy = y % 8;
    const uint64_t in_gob = (gx / 32) * 256 + (gy / 2) * 64 + ((gx / 16) % 2) * 32 + (gy % 2) * 16 + gx % 16;
    return block_index * block_bytes + gob_in_block * 512 + in_gob;
}

void check_surface(const Surface& s, std::mt19937& rng) {
    const uint64_t tiled_size = block_linear_size(s), lin_size = linear_size(s);
    std::vector<uint8_t> tiled(tiled_size), lin(lin_size), retiled(tiled_size, 0);
    for (auto& b : tiled) b = uint8_t(rng());
    const uint64_t pitch = uint64_t(s.width) * s.bytes_per_element;
    std::vector<uint8_t> want(lin_size);
    for (uint64_t z = 0; z < s.depth; z++)
        for (uint64_t y = 0; y < s.height; y++)
            for (uint64_t xb = 0; xb < pitch; xb++) {
                const uint64_t a = address(s, xb, y, z);
                CHECK(a < tiled_size);
                want[(z * s.height + y) * pitch + xb] = tiled[a];
            }
    CHECK(deswizzle(tiled, lin, s));
    CHECK(lin == want);
    // Back again: every byte the surface covers lands where it came from.
    CHECK(swizzle(lin, retiled, s));
    bool same = true;
    for (uint64_t z = 0; z < s.depth; z++)
        for (uint64_t y = 0; y < s.height; y++)
            for (uint64_t xb = 0; xb < pitch; xb++) {
                const uint64_t a = address(s, xb, y, z);
                same &= retiled[a] == tiled[a];
            }
    CHECK(same);
    std::vector<uint8_t> small(tiled_size ? tiled_size - 1 : 0);
    CHECK(!deswizzle(small, lin, s));
}

void check_layouts() {
    // 256x256 RGBA8, 16 GOBs high: exactly 256 KiB, a whole number of blocks.
    Surface s{256, 256, 1, 4, 4, 0};
    CHECK(block_linear_size(s) == 256 * 256 * 4);
    // A 4x4-texel BC1 texture of 1x1 element: one GOB at block height 1.
    CHECK(block_linear_size(Surface{1, 1, 1, 8, 0, 0}) == 512);
    // Height padded to the block: 100 rows at 16 GOBs (128 rows) high.
    CHECK(block_linear_size(Surface{16, 100, 1, 4, 4, 0}) == 512 * 16);
    CHECK(default_block_height_log2(1) == 0);
    CHECK(default_block_height_log2(9) == 1);
    CHECK(default_block_height_log2(128) == 4);
    CHECK(default_block_height_log2(4096) == 4);  // at most 16 GOBs
    CHECK(mip_block_log2(64, 8, 4) == 3);
    CHECK(mip_block_log2(1, 8, 4) == 0);

    // A mip chain of 3 levels, 2 layers: levels back to back, layers one aligned chain apart.
    TextureDesc t;
    t.width = 64, t.height = 64, t.layers = 2, t.levels = 3, t.bytes_per_element = 4, t.block_height_log2 = 3;
    TextureLayout l = describe_texture(t);
    CHECK(l.levels.size() == 3);
    CHECK(l.levels[0].tiled_size == 4 * 512 * 8);            // 256-byte rows = 4 GOBs wide, 64 rows = 1 block of 8
    CHECK(l.levels[1].surface.block_height_log2 == 2);       // 32 rows: 4 GOBs
    CHECK(l.levels[1].tiled_offset == l.levels[0].tiled_size);
    CHECK(l.tiled_layer_stride % (512 * 8) == 0);
    CHECK(l.tiled_layer_stride >= l.levels[2].tiled_offset + l.levels[2].tiled_size);
    CHECK(l.levels[1].linear_offset == 64 * 64 * 4 * 2);
    CHECK(l.linear_size == (64 * 64 + 32 * 32 + 16 * 16) * 4 * 2);
    std::vector<uint8_t> tiled(l.tiled_size, 0x5a), lin(l.linear_size);
    CHECK(deswizzle_texture(l, tiled, lin));
    CHECK(lin[0] == 0x5a && lin.back() == 0x5a);

    // ASTC 6x5 texels per element: element counts round up.
    TextureDesc a;
    a.width = 100, a.height = 50, a.block_width = 6, a.block_height = 5, a.bytes_per_element = 16, a.levels = 2;
    TextureLayout al = describe_texture(a);
    CHECK(al.levels[0].surface.width == 17 && al.levels[0].surface.height == 10);
    CHECK(al.levels[1].surface.width == 9 && al.levels[1].surface.height == 5);

    // 3D: depth shrinks per level, block depth with it.
    TextureDesc v;
    v.width = 32, v.height = 32, v.depth = 16, v.levels = 2, v.bytes_per_element = 4, v.block_height_log2 = 2,
    v.block_depth_log2 = 4;
    TextureLayout vl = describe_texture(v);
    CHECK(vl.levels[0].surface.depth == 16 && vl.levels[0].surface.block_depth_log2 == 4);
    CHECK(vl.levels[1].surface.depth == 8 && vl.levels[1].surface.block_depth_log2 == 3);
}

}  // namespace

int main() {
    std::mt19937 rng(1234);
    const uint32_t bpe[] = {1, 2, 4, 8, 12, 16};
    for (uint32_t b : bpe)
        for (uint32_t bh = 0; bh <= 5; bh++) {
            check_surface(Surface{37, 21, 1, b, bh, 0}, rng);     // ragged edges
            check_surface(Surface{64 / b + 1, 64, 1, b, bh, 0}, rng);
            check_surface(Surface{128, 8u << bh, 1, b, bh, 0}, rng);  // exactly one block high
        }
    for (uint32_t bd = 0; bd <= 3; bd++) check_surface(Surface{19, 13, 9, 4, 1, bd}, rng);
    check_surface(Surface{1, 1, 1, 16, 0, 0}, rng);
    check_layouts();
    return test::check_result();
}
