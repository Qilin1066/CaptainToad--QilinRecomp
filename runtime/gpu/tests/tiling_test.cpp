// Block-linear <-> linear against a reference that computes every byte's address from the GOB formula (Tegra X1
// TRM, "Block Linear"; the same formula deko3d and the emulators use), on surfaces with edge cases: rows that are
// not a multiple of 64 bytes, heights that are not a multiple of 8, block heights and depths 1..32, 3D.
#include <algorithm>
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

// A box written into a surface lands at the reference addresses and nothing else changes; read back it is the same,
// through either packed or padded rows and slices.
void check_box(const Surface& s, const Box& b, std::mt19937& rng, bool padded = true) {
    std::vector<uint8_t> tiled(block_linear_size(s));
    for (auto& v : tiled) v = uint8_t(rng());
    const std::vector<uint8_t> before = tiled;
    const uint64_t row = uint64_t(b.width) * s.bytes_per_element;
    const uint64_t row_pitch = row + (padded ? 3 : 0), slice_pitch = row_pitch * b.height + (padded ? 5 : 0);
    std::vector<uint8_t> src(slice_pitch * b.depth);
    for (auto& v : src) v = uint8_t(rng());
    CHECK(swizzle_box(tiled, s, b, src, row_pitch, slice_pitch));
    std::vector<uint8_t> want = before;
    for (uint32_t k = 0; k < b.depth; k++)
        for (uint32_t r = 0; r < b.height; r++)
            for (uint64_t i = 0; i < row; i++)
                want[address(s, uint64_t(b.x) * s.bytes_per_element + i, b.y + r, b.z + k)] =
                    src[k * slice_pitch + r * row_pitch + i];
    CHECK(tiled == want);
    std::vector<uint8_t> back(src.size(), 0);
    CHECK(deswizzle_box(tiled, s, b, back, row_pitch, slice_pitch));
    bool same = true;
    for (uint32_t k = 0; k < b.depth; k++)
        for (uint32_t r = 0; r < b.height; r++)
            same &= std::memcmp(&back[k * slice_pitch + r * row_pitch], &src[k * slice_pitch + r * row_pitch], row) == 0;
    CHECK(same);
    for (uint32_t k = 0; k < b.depth; ++k) {
        for (uint32_t r = 0; r < b.height; ++r) {
            const uint64_t row_end = k * slice_pitch + r * row_pitch + row;
            CHECK(std::ranges::all_of(std::span(back).subspan(row_end, row_pitch - row),
                                     [](uint8_t value) { return value == 0; }));
        }
        const uint64_t slice_end = k * slice_pitch + b.height * row_pitch;
        CHECK(std::ranges::all_of(std::span(back).subspan(slice_end, slice_pitch - b.height * row_pitch),
                                 [](uint8_t value) { return value == 0; }));
    }
    // Outside the surface, or a pitch shorter than a row: refused, nothing written.
    Box over = b;
    over.x = s.width - b.width + 1;
    CHECK(!swizzle_box(tiled, s, over, src.data(), row_pitch, slice_pitch));
    CHECK(!swizzle_box(tiled, s, b, src.data(), row - 1, slice_pitch));
    CHECK(tiled == want);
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
    CHECK(mip_block_log2(65, 8, 5) == 4);
    CHECK(mip_block_log2(0, 0, 5) == 0);
    CHECK(mip_block_log2(UINT32_MAX, 1, UINT32_MAX) == 5);
    CHECK(mip_block_log2(UINT32_MAX, 1, 2) == 2);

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

// A packaged texture (BNTX) names its level 0 block height, and its texels are read with that one: the course
// book's photo mask, 400x316 BC4 (100x79 elements of 8 bytes), was tiled at 8 GOBs, where the default is 16.
void check_packaged() {
    CHECK(level0_block_height_log2(79, false, 3) == 4);  // none: the default
    CHECK(level0_block_height_log2(79, true, 3) == 3);
    CHECK(level0_block_height_log2(18, true, 1) == 1);  // a 72x72 BC4 icon
    CHECK(level0_block_height_log2(10, true, 0) == 0);  // block height 1, where the default is 2
    bool too_tall = false;
    CHECK(level0_block_height_log2(9, true, 4, &too_tall) == 1 && too_tall);  // above the default
    CHECK(level0_block_height_log2(79, true, 3, &too_tall) == 3 && !too_tall);

    // One shape tiled at 8 GOBs comes back whole with the packaged block height, not with the default.
    TextureDesc t;
    t.width = 400, t.height = 316, t.block_width = 4, t.block_height = 4, t.bytes_per_element = 8;
    t.block_height_log2 = level0_block_height_log2(79, true, 3);
    const TextureLayout l = describe_texture(t);
    CHECK(l.levels[0].surface.block_height_log2 == 3);
    const Surface& s = l.levels[0].surface;
    std::vector<uint8_t> lin(linear_size(s)), tiled(l.tiled_size), back(l.linear_size);
    for (uint32_t y = 0; y < s.height; y++)
        for (uint32_t x = 0; x < s.width; x++)
            for (uint32_t k = 0; k < 8; k++)
                lin[(uint64_t(y) * s.width + x) * 8 + k] = x > 3 && x < 97 && y > 0 ? 0xff : 0;
    CHECK(swizzle(lin, tiled, s));
    CHECK(deswizzle_texture(l, tiled, back) && back == lin);
    t.block_height_log2 = default_block_height_log2(79);
    const TextureLayout wrong = describe_texture(t);
    std::vector<uint8_t> scrambled(wrong.linear_size);
    tiled.resize(std::max<uint64_t>(tiled.size(), wrong.tiled_size));
    CHECK(deswizzle_texture(wrong, tiled, scrambled) && scrambled != lin);
}

void check_invalid_geometry() {
    const Surface enormous{UINT32_MAX, UINT32_MAX, 2, 16, 0, 0};
    CHECK(!block_linear_size(enormous) && !linear_size(enormous));
    TextureDesc unreasonable;
    unreasonable.width = 1u << 20;
    unreasonable.height = 1u << 20;
    unreasonable.layers = UINT32_MAX;
    CHECK(describe_texture(unreasonable).levels.empty());
    TextureDesc small;
    small.width = 8, small.height = 2, small.levels = 5;
    CHECK(describe_texture(small).levels.empty());
    small.levels = 4;
    CHECK(describe_texture(small).levels.size() == 4);
    TextureLayout reusable = describe_texture(small);
    const size_t reserved = reusable.levels.capacity();
    describe_texture(unreasonable, reusable);
    CHECK(reusable.levels.empty() && reusable.levels.capacity() == reserved);
    CHECK(reusable.layers == 1 && !reusable.tiled_layer_stride && !reusable.tiled_size && !reusable.linear_size);
    describe_texture(small, reusable);
    CHECK(reusable.levels.size() == 4 && reusable.levels.capacity() == reserved && reusable.linear_size > 64);

    const Surface simple{8, 2, 1, 4, 0, 0};
    std::vector<uint8_t> shared(block_linear_size(simple), 0x5A);
    const auto original = shared;
    CHECK(!swizzle(std::span(shared).first(64), shared, simple));
    CHECK(!deswizzle(shared, std::span(shared).first(64), simple));
    CHECK(shared == original);
    constexpr Box box{0, 0, 0, 8, 2, 1};
    const std::vector<uint8_t> box_source(64);
    CHECK(!swizzle_box(shared, simple, box, box_source.data(), UINT64_MAX, 0));
    CHECK(!swizzle_box(shared, simple, box, std::span(box_source).first(63), 32, 0));
    CHECK(!swizzle_box(shared, simple, box, shared.data(), 32, 0));
    CHECK(!deswizzle_box(shared, simple, box, std::span(shared).first(64), 32, 0));
    std::vector<uint8_t> short_output(63, 0x6e);
    CHECK(!deswizzle_box(shared, simple, box, short_output, 32, 0));
    CHECK(std::ranges::all_of(short_output, [](uint8_t value) { return value == 0x6e; }));
    CHECK(shared == original);

    constexpr Surface sliced{8, 2, 2, 4, 0, 1};
    constexpr Box slice_box{0, 0, 0, 8, 2, 2};
    std::vector<uint8_t> voxels(block_linear_size(sliced)), packed(134, 0x5a), restored(134, 0x5a);
    packed[0] = packed[67] = packed.back() = 0xa5;
    CHECK(!swizzle_box(voxels, sliced, slice_box, packed, 35, 66));
    CHECK(swizzle_box(voxels, sliced, slice_box, packed, 35, 67));
    CHECK(deswizzle_box(voxels, sliced, slice_box, restored, 35, 67) && restored == packed);

    TextureLayout broken = describe_texture(small);
    std::vector<uint8_t> tiled(broken.tiled_size, 0xA5), linear(broken.linear_size, 0x5A);
    const auto before = linear;
    broken.levels[2].linear_offset = broken.linear_size;
    CHECK(!deswizzle_texture(broken, tiled, linear));
    CHECK(linear == before);
    broken = describe_texture(small);
    broken.levels[1].linear_offset = broken.levels[0].linear_offset;
    CHECK(!deswizzle_texture(broken, tiled, linear) && linear == before);
    broken = describe_texture(small);
    broken.levels[1].tiled_offset = broken.levels[0].tiled_offset;
    CHECK(!deswizzle_texture(broken, tiled, linear) && linear == before);
    small.layers = 2;
    broken = describe_texture(small);
    tiled.assign(broken.tiled_size, 0xA5);
    linear.assign(broken.linear_size, 0x5A);
    broken.tiled_layer_stride = 1;
    CHECK(!deswizzle_texture(broken, tiled, linear));
    CHECK(std::ranges::all_of(linear, [](uint8_t value) { return value == 0x5a; }));
}

}  // namespace

int main() {
    std::mt19937 rng(1234);
    const uint32_t bpe[] = {1, 2, 4, 8, 12, 16};
    check_box(Surface{113, 25, 5, 3, 1, 1}, Box{5, 6, 1, 101, 18, 4}, rng);
    check_box(Surface{80, 10, 2, 4, 0, 0}, Box{16, 1, 0, 64, 9, 2}, rng);
    for (uint32_t b : bpe)
        for (uint32_t bh = 0; bh <= 5; bh++) {
            check_surface(Surface{37, 21, 1, b, bh, 0}, rng);     // ragged edges
            check_surface(Surface{64 / b + 1, 64, 1, b, bh, 0}, rng);
            check_surface(Surface{128, 8u << bh, 1, b, bh, 0}, rng);  // exactly one block high
        }
    for (uint32_t bd = 0; bd <= 3; bd++) check_surface(Surface{19, 13, 9, 4, 1, bd}, rng);
    check_surface(Surface{1, 1, 1, 16, 0, 0}, rng);
    for (uint32_t b : bpe) {
        check_box(Surface{37, 21, 1, b, 2, 0}, Box{3, 5, 0, 20, 11, 1}, rng);
        check_box(Surface{37, 21, 1, b, 0, 0}, Box{0, 0, 0, 37, 21, 1}, rng);  // the whole surface
        check_box(Surface{37, 21, 1, b, 0, 0}, Box{0, 0, 0, 37, 21, 1}, rng, false);
        check_box(Surface{70, 40, 1, b, 5, 0}, Box{17, 9, 0, 1, 1, 1}, rng);    // one element
    }
    check_box(Surface{19, 13, 9, 4, 1, 2}, Box{2, 3, 4, 10, 7, 5}, rng);  // 3D slices
    check_box(Surface{19, 13, 9, 4, 1, 2}, Box{0, 0, 0, 19, 13, 9}, rng, false);
    check_box(Surface{83, 13, 9, 3, 1, 2}, Box{0, 0, 0, 83, 13, 9}, rng);  // padded rows and slices
    check_layouts();
    check_packaged();
    check_invalid_geometry();
    return test::check_result();
}
