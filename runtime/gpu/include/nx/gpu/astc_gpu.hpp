// ASTC decoding on the GPU, for hosts without textureCompressionASTC_LDR: a compute shader the NVN layer runs at
// upload. It reads the linear ASTC blocks (after deswizzle) from a storage buffer and writes RGBA8 texels to
// another, which is then copied into the RGBA8 image. Same results as decode_astc() (the reference, and the
// fallback where compute is not wanted): the same bit reads, unquantization and error colour.
//
// Pipeline: one descriptor set, binding 0 = blocks (readonly storage buffer of uint), binding 1 = texels (storage
// buffer of uint, one RGBA8 texel per word); push constants AstcPush; dispatch
// ceil(width / 8) x ceil(height / 8) x slices work groups of 8 x 8 x 1.
#pragma once

#include <cstdint>
#include <span>

namespace nx::gpu {

struct AstcPush {
    uint32_t width, height, slices;      // texels, texels, images
    uint32_t block_width, block_height;  // 4..12
    uint32_t srgb;                       // 1: sRGB endpoint decode
    uint32_t in_word, out_word;          // where this level starts in each buffer, in 4-byte words
};
static_assert(sizeof(AstcPush) == 32);

inline constexpr uint32_t kAstcGroupSize = 8;

std::span<const uint32_t> astc_decode_spirv();

}  // namespace nx::gpu
