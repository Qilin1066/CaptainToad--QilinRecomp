// Texture data for the NVN layer: Maxwell block-linear surfaces to linear rows and back, and the compressed formats
// a host GPU may not sample (ASTC on desktop GPUs, BCn on phones), decoded on the CPU. A GPU decoder for ASTC is in
// astc_gpu.hpp. Plain host pointers and sizes; no Vulkan, no threads.
//
// Block-linear layout: a GOB ("group of bytes") is 64 bytes x 8 rows = 512 bytes. GOBs stack vertically into blocks
// of 2^block_height_log2 GOBs and, for 3D textures, in depth (2^block_depth_log2); blocks run left to right, then
// top to bottom, then front to back. All sizes below are in elements: a texel, or a whole compressed block.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace nx::gpu {

// How a caller that has threads shares the work of one texture: calls `part(first, last)` until [0, rows) is done, on
// any threads at once, and returns after. The results are the same as without.
using ShareRows = std::function<void(uint64_t rows, const std::function<void(uint64_t first, uint64_t last)>& part)>;

inline constexpr uint32_t kGobWidth = 64, kGobHeight = 8, kGobSize = 512;

// One block-linear surface (a mip level of one layer, or a whole 3D level).
struct Surface {
    uint32_t width = 1, height = 1, depth = 1;  // in elements
    uint32_t bytes_per_element = 4;
    uint32_t block_height_log2 = 0;  // 0..5 (1..32 GOBs)
    uint32_t block_depth_log2 = 0;   // 0..5
};

// Bytes of block-linear data the surface occupies (GOB-aligned width, block-aligned height and depth).
// The size queries return zero for an empty surface or a size that cannot be represented.
uint64_t block_linear_size(const Surface& s);
// Bytes of the linear copy: rows of width * bytes_per_element, slices of height rows.
uint64_t linear_size(const Surface& s);

// Block-linear `src` (at least block_linear_size bytes) to tightly packed linear rows in `dst` (at least
// linear_size bytes), and back. False, with nothing written, for an invalid size, an insufficient span, or overlap.
bool deswizzle(std::span<const uint8_t> src, std::span<uint8_t> dst, const Surface& s);
bool swizzle(std::span<const uint8_t> src, std::span<uint8_t> dst, const Surface& s);

// Part of a surface, in elements (z: slices of a 3D surface), against linear rows `row_pitch` bytes apart and
// slices `slice_pitch` apart (nvnTextureWriteTexels / ReadTexels on a block-linear texture). The box must lie inside
// the surface and `tiled` hold it (block_linear_size); false, with nothing copied, otherwise.
struct Box {
    uint32_t x = 0, y = 0, z = 0;
    uint32_t width = 0, height = 0, depth = 1;
};
bool swizzle_box(std::span<uint8_t> tiled, const Surface& s, const Box& box, const uint8_t* src, uint64_t row_pitch,
                 uint64_t slice_pitch);
bool deswizzle_box(std::span<const uint8_t> tiled, const Surface& s, const Box& box, uint8_t* dst, uint64_t row_pitch,
                   uint64_t slice_pitch);
// The span overloads also check the linear buffer length and reject overlap.
bool swizzle_box(std::span<uint8_t> tiled, const Surface& s, const Box& box, std::span<const uint8_t> src,
                 uint64_t row_pitch, uint64_t slice_pitch);
bool deswizzle_box(std::span<const uint8_t> tiled, const Surface& s, const Box& box, std::span<uint8_t> dst,
                   uint64_t row_pitch, uint64_t slice_pitch);

// Block height (log2 GOBs) the hardware uses for a level `rows` elements tall when level 0 has `level0_log2`:
// halved while the level fits in half a block. Same for depth.
uint32_t mip_block_log2(uint32_t rows_or_slices, uint32_t gob_extent, uint32_t level0_log2);
// Block height NVN picks for a new texture of `rows` element rows: the smallest that holds it, at most 16 GOBs.
uint32_t default_block_height_log2(uint32_t rows);
// Level 0's block height for a texture of `rows` element rows: with a packaged layout (NVN's
// NVNpackagedTextureLayout, which the game's offline-tiled textures carry), the one it names in bits 0-2 of its
// first word, which for some heights is below the default (79 rows: 8 GOBs, not 16); else the default. Never above
// the default: a packaged one that is sets *too_tall and the default is used.
uint32_t level0_block_height_log2(uint32_t rows, bool packaged, uint64_t packaged_layout, bool* too_tall = nullptr);

// A whole texture: its mip chain, array layers or 3D depth, where each level sits in the block-linear storage and
// where it goes in a linear copy (level-major: all layers of level 0, then of level 1, ...; each level starts at a
// multiple of 16 and of bytes_per_element, so one buffer-to-image copy per level covers all its layers).
struct TextureDesc {
    uint32_t width = 1, height = 1;  // in texels
    uint32_t depth = 1;              // 3D textures: depth in texels; otherwise 1
    uint32_t layers = 1;             // array layers (cube faces count as layers)
    uint32_t levels = 1;
    uint32_t block_width = 1, block_height = 1;  // texels per element (4x4 for BCn, ASTC's own)
    uint32_t bytes_per_element = 4;
    uint32_t block_height_log2 = 0, block_depth_log2 = 0;  // of level 0, as the texture's descriptor says
};
struct LevelLayout {
    Surface surface;              // this level's elements and its own block height/depth
    uint32_t width = 1, height = 1, depth = 1;  // in texels
    uint64_t tiled_offset = 0;    // of layer 0's level in the block-linear storage
    uint64_t tiled_size = 0;      // of one layer's level
    uint64_t linear_offset = 0;   // in the linear copy
    uint64_t linear_layer_size = 0;
};
struct TextureLayout {
    std::vector<LevelLayout> levels;
    uint32_t layers = 1;
    uint64_t tiled_layer_stride = 0;  // one layer's mip chain, aligned to a level-0 block
    uint64_t tiled_size = 0;
    uint64_t linear_size = 0;
};
TextureLayout describe_texture(const TextureDesc& t);
// Reuses capacity in layout.levels, including when the descriptor is invalid.
void describe_texture(const TextureDesc& t, TextureLayout& layout);
// Every level of every layer of `tiled` into `linear` (sized by the layout). Invalid layouts leave the output alone.
bool deswizzle_texture(const TextureLayout& layout, std::span<const uint8_t> tiled, std::span<uint8_t> linear,
                       const ShareRows& share = {});

// ASTC LDR, 2D blocks of 4x4..12x12 texels: 16-byte blocks, rows of ceil(width / block_w), `slices` images one
// after the other, into tightly packed RGBA8 (width * height * slices texels). sRGB formats decode endpoints the
// sRGB way. Invalid blocks and texels with HDR endpoints become magenta. Returns the number of affected blocks.
uint64_t decode_astc(std::span<const uint8_t> blocks, uint32_t width, uint32_t height, uint32_t slices,
                     uint32_t block_w, uint32_t block_h, bool srgb, std::span<uint8_t> rgba, const ShareRows& share = {});
// One block into block_w * block_h RGBA8 texels. False for an invalid or HDR block (written magenta).
bool decode_astc_block(const uint8_t* block, uint32_t block_w, uint32_t block_h, bool srgb, uint8_t* rgba);

// BCn, 4x4 blocks (8 bytes for BC1 and BC4, else 16), rows of ceil(width / 4). Output: RGBA8 for BC1-BC5 and BC7
// (BC4: r,0,0,1; BC5: r,g,0,1; signed BC4/BC5 as SNORM bytes), RGBA16F for BC6H. Returns false for a size mismatch.
enum class BcFormat : uint8_t { bc1, bc1_alpha, bc2, bc3, bc4, bc4_signed, bc5, bc5_signed, bc6h_unsigned, bc6h_signed, bc7 };
// Packed output emits one channel for BC4 and two for BC5. Other formats keep their RGBA layout.
enum class BcOutput : uint8_t { rgba, packed };
uint32_t bc_block_bytes(BcFormat f);
uint32_t bc_decoded_bytes(BcFormat f, BcOutput output = BcOutput::rgba);
bool decode_bc(BcFormat f, std::span<const uint8_t> blocks, uint32_t width, uint32_t height, uint32_t slices,
               std::span<uint8_t> out, const ShareRows& share = {}, BcOutput output = BcOutput::rgba);

}  // namespace nx::gpu
