// Maxwell block-linear <-> linear. Adapted from nvn_tiling.cpp (MIT, see THIRD-PARTY-NOTICES.md); changes: both
// directions from one walk, log2 block sizes as NVN's descriptors give them, true 3D levels (block depth reduced
// per level like block height), span bounds checks, and the layout of a whole texture with array layers.
//
// Inside a GOB (64 bytes x 8 rows) the byte at (x, y) sits at
//   (x / 32) * 256 + (y / 2) * 64 + ((x / 16) % 2) * 32 + (y % 2) * 16 + x % 16
// so every aligned 16-byte piece of a GOB row is contiguous: a row is 4 pieces of 16 bytes, at 0, 32, 256 and 288
// past the row's start ((y / 2) * 64 + (y % 2) * 16). The copies work on those pieces, GOB by GOB, so the tiled
// side is walked in order 512 bytes at a time and nothing divides per element.
#include <algorithm>
#include <bit>
#include <cstring>
#include <numeric>

#include "nx/gpu/texture.hpp"
#include "texture_math.hpp"

namespace nx::gpu {

using detail::add;
using detail::div_up;
using detail::multiply;
using detail::overlap;
using detail::size_product;

namespace {

constexpr uint32_t kPiece[4] = {0, 32, 256, 288};

constexpr uint32_t clamp_log2(uint32_t v) { return std::min(v, 5u); }
constexpr uint32_t row_start(uint32_t y) { return (y >> 1) * 64 + (y & 1) * 16; }

bool valid(const Surface& s) { return s.width && s.height && s.depth && s.bytes_per_element; }

// One GOB (or its top-left `rows` x `bytes` part) between the tiled GOB and linear rows `pitch` apart.
template <bool kToLinear>
void copy_gob(uint8_t* gob, uint8_t* lin, uint64_t pitch, uint32_t rows, uint32_t bytes) {
    const uint32_t pieces = bytes / 16;
    const uint32_t tail = bytes % 16;
    for (uint32_t y = 0; y < rows; y++) {
        uint8_t* g = gob + row_start(y);
        uint8_t* l = lin + y * pitch;
        for (uint32_t p = 0; p < pieces; ++p) {
            if constexpr (kToLinear) std::memcpy(l + p * 16, g + kPiece[p], 16);
            else std::memcpy(g + kPiece[p], l + p * 16, 16);
        }
        if (tail) {
            if constexpr (kToLinear) std::memcpy(l + pieces * 16, g + kPiece[pieces], tail);
            else std::memcpy(g + kPiece[pieces], l + pieces * 16, tail);
        }
    }
}

template <bool kToLinear>
void copy_full_row(uint8_t* gob, uint8_t* lin) {
    for (uint32_t p = 0; p < 4; ++p) {
        if constexpr (kToLinear) std::memcpy(lin + p * 16, gob + kPiece[p], 16);
        else std::memcpy(gob + kPiece[p], lin + p * 16, 16);
    }
}

// The common case, a whole GOB: fixed sizes, unrolled by the compiler.
template <bool kToLinear>
void copy_full_gob(uint8_t* gob, uint8_t* lin, uint64_t pitch) {
    for (uint32_t y = 0; y < kGobHeight; ++y)
        copy_full_row<kToLinear>(gob + row_start(y), lin + y * pitch);
}

// The rows of GOBs [first, last) of every slice (all of them without).
template <bool kToLinear>
void walk(uint8_t* tiled, uint8_t* lin, const Surface& s, uint64_t first = 0, uint64_t last = UINT64_MAX,
          uint64_t row_pitch = 0, uint64_t slice_pitch = 0) {
    const uint32_t bh = clamp_log2(s.block_height_log2), bd = clamp_log2(s.block_depth_log2);
    const uint32_t bh_mask = (1u << bh) - 1, bd_mask = (1u << bd) - 1;
    const uint64_t width_bytes = uint64_t(s.width) * s.bytes_per_element;
    const uint64_t pitch = row_pitch ? row_pitch : width_bytes;
    const uint64_t full_gobs = width_bytes / kGobWidth;
    const uint32_t tail = uint32_t(width_bytes % kGobWidth);
    const uint64_t gobs_x = full_gobs + (tail != 0);
    const uint64_t block = uint64_t(kGobSize) << (bh + bd);                     // one block of GOBs
    const uint64_t block_row = block * gobs_x;                                   // a row of blocks
    const uint64_t slab = block_row * div_up(s.height, uint64_t(kGobHeight) << bh);  // a block's worth of slices
    const uint64_t slice = row_pitch ? slice_pitch : pitch * s.height;
    const uint64_t y_end = last < div_up(s.height, kGobHeight) ? last * kGobHeight : s.height;
    for (uint32_t z = 0; z < s.depth; z++) {
        // GOB (gy, gz) inside a block is at (gz * 2^bh + gy) * 512.
        uint8_t* zt = tiled + (z >> bd) * slab + (uint64_t(z & bd_mask) << (9 + bh));
        uint8_t* zl = lin + z * slice;
        for (uint64_t y = first * kGobHeight; y < y_end; y += kGobHeight) {
            const uint32_t gy = static_cast<uint32_t>(y / kGobHeight);
            uint8_t* t = zt + (gy >> bh) * block_row + (uint64_t(gy & bh_mask) << 9);
            uint8_t* l = zl + y * pitch;
            const uint32_t rows = static_cast<uint32_t>(std::min<uint64_t>(kGobHeight, s.height - y));
            if (rows == kGobHeight) {
                for (uint64_t gx = 0; gx < full_gobs; ++gx)
                    copy_full_gob<kToLinear>(t + gx * block, l + gx * kGobWidth, pitch);
            } else {
                for (uint64_t gx = 0; gx < full_gobs; ++gx) {
                    uint8_t* const gob = t + gx * block;
                    uint8_t* const linear = l + gx * kGobWidth;
                    for (uint32_t row = 0; row < rows; ++row)
                        copy_full_row<kToLinear>(gob + row_start(row), linear + row * pitch);
                }
            }
            if (tail) copy_gob<kToLinear>(t + full_gobs * block, l + full_gobs * kGobWidth, pitch, rows, tail);
        }
    }
}

}  // namespace

uint64_t block_linear_size(const Surface& s) {
    if (!valid(s)) return 0;
    const uint32_t bh = clamp_log2(s.block_height_log2), bd = clamp_log2(s.block_depth_log2);
    const uint64_t gobs_x = div_up(uint64_t(s.width) * s.bytes_per_element, kGobWidth);
    return size_product({gobs_x, div_up(s.height, uint64_t(kGobHeight) << bh), div_up(s.depth, uint64_t(1) << bd),
                         uint64_t(kGobSize) << (bh + bd)});
}

uint64_t linear_size(const Surface& s) {
    return size_product({s.width, s.bytes_per_element, s.height, s.depth});
}

bool deswizzle(std::span<const uint8_t> src, std::span<uint8_t> dst, const Surface& s) {
    const uint64_t tiled = block_linear_size(s), linear = linear_size(s);
    if (!tiled || !linear || src.size() < tiled || dst.size() < linear || overlap(src.first(tiled), dst.first(linear))) return false;
    walk<true>(const_cast<uint8_t*>(src.data()), dst.data(), s);  // read only in this direction
    return true;
}

bool swizzle(std::span<const uint8_t> src, std::span<uint8_t> dst, const Surface& s) {
    const uint64_t tiled = block_linear_size(s), linear = linear_size(s);
    if (!tiled || !linear || src.size() < linear || dst.size() < tiled || overlap(src.first(linear), dst.first(tiled))) return false;
    walk<false>(dst.data(), const_cast<uint8_t*>(src.data()), s);  // read only in this direction
    return true;
}

namespace {

// Where byte `xb` of row y, slice z sits in the block-linear surface (the walk above, for one byte).
struct Addresser {
    uint32_t bh, bd, bh_mask, bd_mask;
    uint64_t block, block_row, slab;
    explicit Addresser(const Surface& s)
        : bh(clamp_log2(s.block_height_log2)), bd(clamp_log2(s.block_depth_log2)), bh_mask((1u << bh) - 1),
          bd_mask((1u << bd) - 1), block(uint64_t(kGobSize) << (bh + bd)),
          block_row(block * div_up(uint64_t(s.width) * s.bytes_per_element, kGobWidth)),
          slab(block_row * div_up(s.height, uint64_t(kGobHeight) << bh)) {}
    uint64_t slice(uint32_t z) const { return (z >> bd) * slab + (uint64_t(z & bd_mask) << (9 + bh)); }
    uint64_t row(uint32_t y) const {
        const uint32_t gy = y / kGobHeight;
        return (gy >> bh) * block_row + (uint64_t(gy & bh_mask) << 9) + row_start(y % kGobHeight);
    }
    uint64_t column(uint64_t xb) const {
        const uint64_t x = xb % kGobWidth;
        return (xb / kGobWidth) * block + kPiece[x / 16] + x % 16;
    }
};

struct BoxSizes {
    size_t tiled, linear;
};

BoxSizes box_sizes(const Surface& s, const Box& b, uint64_t row_pitch, uint64_t slice_pitch) {
    if (!valid(s) || !b.width || !b.height || !b.depth) return {};
    if (uint64_t(b.x) + b.width > s.width || uint64_t(b.y) + b.height > s.height || uint64_t(b.z) + b.depth > s.depth)
        return {};
    const uint64_t required = block_linear_size(s), row = uint64_t(b.width) * s.bytes_per_element;
    if (!required || required > SIZE_MAX || row_pitch < row) return {};
    uint64_t last_row = 0, last_slice = 0;
    if (!multiply(row_pitch, b.height - 1, last_row) || !add(last_row, row, last_row)) return {};
    if (b.depth > 1 && (slice_pitch < last_row || !multiply(slice_pitch, b.depth - 1, last_slice))) return {};
    if (last_slice > SIZE_MAX || last_row > SIZE_MAX - last_slice) return {};
    return {static_cast<size_t>(required), static_cast<size_t>(last_slice + last_row)};
}

// Interior GOB rows use the fixed-size copies from the whole-surface walk.
template <bool kToLinear>
void walk_box(uint8_t* tiled, const Surface& s, const Box& b, uint8_t* lin, uint64_t row_pitch, uint64_t slice_pitch) {
    // A whole subresource can copy all rows of a GOB together, even across padding in linear memory.
    if (b.x == 0 && b.y == 0 && b.z == 0 && b.width == s.width && b.height == s.height && b.depth == s.depth) {
        walk<kToLinear>(tiled, lin, s, 0, UINT64_MAX, row_pitch, slice_pitch);
        return;
    }
    const Addresser at(s);
    const uint64_t x0 = uint64_t(b.x) * s.bytes_per_element, x1 = x0 + uint64_t(b.width) * s.bytes_per_element;
    for (uint32_t k = 0; k < b.depth; ++k) {
        uint8_t* const zt = tiled + at.slice(b.z + k);
        uint8_t* const zl = lin + k * slice_pitch;
        for (uint32_t r = 0; r < b.height; ++r) {
            uint8_t* const tr = zt + at.row(b.y + r);
            uint8_t* const lr = zl + r * row_pitch;
            const auto copy_piece = [&](uint64_t xb) {
                const uint64_t bytes = std::min<uint64_t>(16 - xb % 16, x1 - xb);
                uint8_t* t = tr + at.column(xb);
                if constexpr (kToLinear) std::memcpy(lr + (xb - x0), t, bytes);
                else std::memcpy(t, lr + (xb - x0), bytes);
                return bytes;
            };
            uint64_t xb = x0;
            while (xb < x1 && xb % kGobWidth) xb += copy_piece(xb);
            for (; x1 - xb >= kGobWidth; xb += kGobWidth)
                copy_full_row<kToLinear>(tr + (xb / kGobWidth) * at.block, lr + (xb - x0));
            while (xb < x1) xb += copy_piece(xb);
        }
    }
}

}  // namespace

bool swizzle_box(std::span<uint8_t> tiled, const Surface& s, const Box& box, const uint8_t* src, uint64_t row_pitch,
                 uint64_t slice_pitch) {
    const auto sizes = box_sizes(s, box, row_pitch, slice_pitch);
    if (!src || !sizes.tiled || sizes.tiled > tiled.size() ||
        overlap(tiled.first(sizes.tiled), std::span(src, sizes.linear))) return false;
    walk_box<false>(tiled.data(), s, box, const_cast<uint8_t*>(src), row_pitch, slice_pitch);  // read only this way
    return true;
}

bool deswizzle_box(std::span<const uint8_t> tiled, const Surface& s, const Box& box, uint8_t* dst, uint64_t row_pitch,
                   uint64_t slice_pitch) {
    const auto sizes = box_sizes(s, box, row_pitch, slice_pitch);
    if (!dst || !sizes.tiled || sizes.tiled > tiled.size() ||
        overlap(tiled.first(sizes.tiled), std::span(dst, sizes.linear))) return false;
    walk_box<true>(const_cast<uint8_t*>(tiled.data()), s, box, dst, row_pitch, slice_pitch);  // read only this way
    return true;
}

bool swizzle_box(std::span<uint8_t> tiled, const Surface& s, const Box& box, std::span<const uint8_t> src,
                 uint64_t row_pitch, uint64_t slice_pitch) {
    const auto sizes = box_sizes(s, box, row_pitch, slice_pitch);
    if (!sizes.tiled || sizes.tiled > tiled.size() || sizes.linear > src.size() ||
        overlap(tiled.first(sizes.tiled), src.first(sizes.linear))) return false;
    walk_box<false>(tiled.data(), s, box, const_cast<uint8_t*>(src.data()), row_pitch, slice_pitch);
    return true;
}

bool deswizzle_box(std::span<const uint8_t> tiled, const Surface& s, const Box& box, std::span<uint8_t> dst,
                   uint64_t row_pitch, uint64_t slice_pitch) {
    const auto sizes = box_sizes(s, box, row_pitch, slice_pitch);
    if (!sizes.tiled || sizes.tiled > tiled.size() || sizes.linear > dst.size() ||
        overlap(tiled.first(sizes.tiled), dst.first(sizes.linear))) return false;
    walk_box<true>(const_cast<uint8_t*>(tiled.data()), s, box, dst.data(), row_pitch, slice_pitch);
    return true;
}

uint32_t mip_block_log2(uint32_t rows_or_slices, uint32_t gob_extent, uint32_t level0_log2) {
    const auto gobs = static_cast<uint32_t>(div_up(std::max(1u, rows_or_slices), std::max(1u, gob_extent)));
    return std::min(static_cast<uint32_t>(std::bit_width(gobs - 1)), clamp_log2(level0_log2));
}

uint32_t default_block_height_log2(uint32_t rows) { return mip_block_log2(rows, kGobHeight, 4); }

uint32_t level0_block_height_log2(uint32_t rows, bool packaged, uint64_t packaged_layout, bool* too_tall) {
    const uint32_t rule = default_block_height_log2(rows);
    const uint32_t named = uint32_t(packaged_layout) & 7;
    const bool over = packaged && named > rule;
    if (too_tall) *too_tall = over;
    return packaged && !over ? named : rule;
}

TextureLayout describe_texture(const TextureDesc& t) {
    TextureLayout out;
    describe_texture(t, out);
    return out;
}

void describe_texture(const TextureDesc& t, TextureLayout& out) {
    out.levels.clear();
    out.layers = 1;
    out.tiled_layer_stride = out.tiled_size = out.linear_size = 0;
    if (!t.width || !t.height || !t.block_width || !t.block_height || !t.bytes_per_element) return;
    const uint32_t levels = std::max(1u, t.levels);
    const auto max_levels = static_cast<uint32_t>(std::bit_width(std::max({t.width, t.height, t.depth})));
    if (levels > max_levels) return;
    const uint32_t layers = std::max(1u, t.layers);
    const uint32_t bh0 = clamp_log2(t.block_height_log2), bd0 = clamp_log2(t.block_depth_log2);
    // A buffer-to-image copy wants its offset a multiple of the element size (and of 4 on some drivers): 16 and the
    // element size together (12 bytes for RGB32 makes 48) satisfy both.
    const uint64_t align = std::lcm<uint64_t>(t.bytes_per_element, 16);
    uint64_t chain = 0, linear = 0;
    out.levels.reserve(levels);
    for (uint32_t level = 0; level < levels; level++) {
        LevelLayout l;
        l.width = std::max(1u, t.width >> level);
        l.height = std::max(1u, t.height >> level);
        l.depth = std::max(1u, std::max(1u, t.depth) >> level);
        l.surface.width = uint32_t(div_up(l.width, t.block_width));
        l.surface.height = uint32_t(div_up(l.height, t.block_height));
        l.surface.depth = l.depth;
        l.surface.bytes_per_element = t.bytes_per_element;
        l.surface.block_height_log2 = mip_block_log2(l.surface.height, kGobHeight, bh0);
        l.surface.block_depth_log2 = mip_block_log2(l.depth, 1, bd0);
        l.tiled_offset = chain;
        l.tiled_size = block_linear_size(l.surface);
        l.linear_layer_size = linear_size(l.surface);
        uint64_t linear_level = 0;
        if (!l.tiled_size || !l.linear_layer_size ||
            !multiply(div_up(linear, align), align, l.linear_offset) ||
            !multiply(l.linear_layer_size, layers, linear_level) || !add(l.linear_offset, linear_level, linear) ||
            !add(chain, l.tiled_size, chain)) {
            out.levels.clear();
            return;
        }
        out.levels.push_back(l);
    }
    const uint64_t block = uint64_t(kGobSize) << (bh0 + bd0);
    uint64_t stride = chain, tiled_size = 0;
    if ((layers > 1 && !multiply(div_up(chain, block), block, stride)) ||
        !multiply(stride, layers - 1, tiled_size) || !add(tiled_size, chain, tiled_size)) {
        out.levels.clear();
        return;
    }
    out.layers = layers;
    out.tiled_layer_stride = stride;
    out.tiled_size = tiled_size;
    out.linear_size = linear;
}

bool deswizzle_texture(const TextureLayout& layout, std::span<const uint8_t> tiled, std::span<uint8_t> linear,
                       const ShareRows& share) {
    if (layout.levels.empty() || !layout.layers || tiled.size() < layout.tiled_size || linear.size() < layout.linear_size ||
        overlap(tiled.first(layout.tiled_size), linear.first(layout.linear_size))) return false;
    // Validate every subresource first so an invalid subrange cannot leave a partial result.
    uint64_t last_layer = 0;
    if (!multiply(layout.layers - 1, layout.tiled_layer_stride, last_layer)) return false;
    uint64_t layer_end = 0, linear_end = 0;
    for (const LevelLayout& l : layout.levels) {
        uint64_t input = 0, output = 0;
        const uint64_t required_tiled = block_linear_size(l.surface), required_linear = linear_size(l.surface);
        if (!required_tiled || !required_linear || l.tiled_size < required_tiled || l.linear_layer_size < required_linear ||
            l.tiled_offset < layer_end || l.linear_offset < linear_end ||
            !add(l.tiled_offset, l.tiled_size, layer_end) ||
            (layout.layers > 1 && layer_end > layout.tiled_layer_stride) ||
            !add(last_layer, layer_end, input) ||
            input > layout.tiled_size ||
            !multiply(layout.layers, l.linear_layer_size, output) || !add(output, l.linear_offset, linear_end) ||
            linear_end > layout.linear_size) return false;
    }
    for (const LevelLayout& l : layout.levels) {
        constexpr uint64_t kWorthSharing = 1u << 20;  // (less is done before another thread is awake)
        if (!share || l.linear_layer_size * layout.layers < kWorthSharing) {
            const uint8_t* layer_input = tiled.data() + l.tiled_offset;
            uint8_t* layer_output = linear.data() + l.linear_offset;
            for (uint32_t layer = 0; layer < layout.layers; ++layer)
                walk<true>(const_cast<uint8_t*>(layer_input + layer * layout.tiled_layer_stride),
                           layer_output + layer * l.linear_layer_size, l.surface);
            continue;
        }
        // Every layer's rows of GOBs, counted through.
        const uint64_t gob_rows = div_up(l.surface.height, kGobHeight);
        const auto rows = [&](uint64_t first, uint64_t last) {
            while (first < last) {
                const uint64_t layer = first / gob_rows, row = first % gob_rows, end = std::min(gob_rows, row + (last - first));
                const uint64_t from = layer * layout.tiled_layer_stride + l.tiled_offset;
                const uint64_t to = l.linear_offset + layer * l.linear_layer_size;
                walk<true>(const_cast<uint8_t*>(tiled.data() + from), linear.data() + to, l.surface, row, end);
                first += end - row;
            }
        };
        share(gob_rows * layout.layers, rows);
    }
    return true;
}

}  // namespace nx::gpu
