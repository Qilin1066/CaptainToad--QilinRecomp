// BCn decoding on the CPU, for hosts without textureCompressionBC: every block through the vendored bcdec
// (third_party/bcdec), laid out as the rest of the library expects (RGBA8, or RGBA16F for BC6H).
#include <algorithm>
#include <cstring>

#include "nx/gpu/texture.hpp"
#include "texture_math.hpp"

#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"

namespace nx::gpu {

uint32_t bc_block_bytes(BcFormat f) {
    switch (f) {
        case BcFormat::bc1: case BcFormat::bc1_alpha: case BcFormat::bc4: case BcFormat::bc4_signed: return 8;
        case BcFormat::bc2: case BcFormat::bc3: case BcFormat::bc5: case BcFormat::bc5_signed:
        case BcFormat::bc6h_unsigned: case BcFormat::bc6h_signed: case BcFormat::bc7: return 16;
    }
    return 0;
}

uint32_t bc_decoded_bytes(BcFormat f) {
    if (f == BcFormat::bc6h_unsigned || f == BcFormat::bc6h_signed) return 8;
    return bc_block_bytes(f) ? 4 : 0;
}

namespace {

// One block into 16 texels of `out_bytes` each, rows of 4.
void decode_block(BcFormat f, const uint8_t* b, uint8_t* out) {
    switch (f) {
        case BcFormat::bc1:
            bcdec_bc1(b, out, 16);
            for (int i = 0; i < 16; i++) out[4 * i + 3] = 0xFF;  // BC1 without alpha: index 3 is black, opaque
            break;
        case BcFormat::bc1_alpha: bcdec_bc1(b, out, 16); break;
        case BcFormat::bc2: bcdec_bc2(b, out, 16); break;
        case BcFormat::bc3: bcdec_bc3(b, out, 16); break;
        case BcFormat::bc7: bcdec_bc7(b, out, 16); break;
        case BcFormat::bc4:
        case BcFormat::bc4_signed: {
            uint8_t r[16];
            bcdec_bc4(b, r, 4, f == BcFormat::bc4_signed);
            const uint8_t one = f == BcFormat::bc4_signed ? 0x7F : 0xFF;
            for (int i = 0; i < 16; i++) out[4 * i] = r[i], out[4 * i + 1] = 0, out[4 * i + 2] = 0, out[4 * i + 3] = one;
            break;
        }
        case BcFormat::bc5:
        case BcFormat::bc5_signed: {
            uint8_t rg[32];
            bcdec_bc5(b, rg, 8, f == BcFormat::bc5_signed);
            const uint8_t one = f == BcFormat::bc5_signed ? 0x7F : 0xFF;
            for (int i = 0; i < 16; i++)
                out[4 * i] = rg[2 * i], out[4 * i + 1] = rg[2 * i + 1], out[4 * i + 2] = 0, out[4 * i + 3] = one;
            break;
        }
        case BcFormat::bc6h_unsigned:
        case BcFormat::bc6h_signed: {
            uint16_t rgb[16 * 3];
            bcdec_bc6h_half(b, rgb, 4 * 3, f == BcFormat::bc6h_signed);
            for (int i = 0; i < 16; i++) {
                const uint16_t px[4] = {rgb[3 * i], rgb[3 * i + 1], rgb[3 * i + 2], 0x3C00 /* 1.0 */};
                std::memcpy(out + 8 * i, px, 8);
            }
            break;
        }
    }
}

}  // namespace

bool decode_bc(BcFormat f, std::span<const uint8_t> blocks, uint32_t width, uint32_t height, uint32_t slices,
               std::span<uint8_t> out) {
    const auto bw = static_cast<uint32_t>(detail::div_up(width, 4)), bh = static_cast<uint32_t>(detail::div_up(height, 4));
    const uint32_t in = bc_block_bytes(f), px = bc_decoded_bytes(f);
    const uint64_t compressed = detail::size_product({bw, bh, slices, in});
    const uint64_t pixels = detail::size_product({width, height, slices, px});
    if (!compressed || !pixels || blocks.size() < compressed || out.size() < pixels ||
        detail::overlap(blocks.first(compressed), out.first(pixels)))
        return false;
    alignas(uint64_t) uint8_t texels[16 * 8], aligned[16];
    const bool copy_blocks = reinterpret_cast<uintptr_t>(blocks.data()) % alignof(uint64_t) != 0;
    for (uint32_t s = 0; s < slices; s++)
        for (uint32_t by = 0; by < bh; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t* source = blocks.data() + ((uint64_t(s) * bh + by) * bw + bx) * in;
                if (copy_blocks) {
                    std::memcpy(aligned, source, in);
                    source = aligned;
                }
                decode_block(f, source, texels);
                const uint32_t w = std::min(4u, width - bx * 4), h = std::min(4u, height - by * 4);
                for (uint32_t y = 0; y < h; y++)
                    std::memcpy(out.data() + ((uint64_t(s) * height + by * 4 + y) * width + bx * 4) * px,
                                texels + y * 4 * px, w * px);
            }
    return true;
}

}  // namespace nx::gpu
