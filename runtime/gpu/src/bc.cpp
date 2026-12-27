// BCn decoding on the CPU, for hosts without textureCompressionBC: every block through the vendored bcdec
// (third_party/bcdec), laid out as the rest of the library expects (RGBA8, or RGBA16F for BC6H).
#include <algorithm>
#include <cstring>
#include <limits>

#include "nx/gpu/texture.hpp"
#include "texture_math.hpp"

#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"

extern "C" void qilin_bcdec_bc1_rgb(const void* block, void* output, int pitch);

namespace nx::gpu {

uint32_t bc_block_bytes(BcFormat f) {
    switch (f) {
        case BcFormat::bc1: case BcFormat::bc1_alpha: case BcFormat::bc4: case BcFormat::bc4_signed: return 8;
        case BcFormat::bc2: case BcFormat::bc3: case BcFormat::bc5: case BcFormat::bc5_signed:
        case BcFormat::bc6h_unsigned: case BcFormat::bc6h_signed: case BcFormat::bc7: return 16;
    }
    return 0;
}

uint32_t bc_decoded_bytes(BcFormat f, BcOutput output) {
    if (output == BcOutput::packed) {
        if (f == BcFormat::bc4 || f == BcFormat::bc4_signed) return 1;
        if (f == BcFormat::bc5 || f == BcFormat::bc5_signed) return 2;
    }
    if (f == BcFormat::bc6h_unsigned || f == BcFormat::bc6h_signed) return 8;
    return bc_block_bytes(f) ? 4 : 0;
}

namespace {

// One block into 16 texels of `out_bytes` each, rows of 4.
void decode_block(BcFormat f, const uint8_t* b, uint8_t* out, int pitch, uint32_t pixel_bytes) {
    switch (f) {
        case BcFormat::bc1: qilin_bcdec_bc1_rgb(b, out, pitch); break;
        case BcFormat::bc1_alpha: bcdec_bc1(b, out, pitch); break;
        case BcFormat::bc2: bcdec_bc2(b, out, pitch); break;
        case BcFormat::bc3: bcdec_bc3(b, out, pitch); break;
        case BcFormat::bc7: bcdec_bc7(b, out, pitch); break;
        case BcFormat::bc4:
        case BcFormat::bc4_signed: {
            if (pixel_bytes == 1) {
                bcdec_bc4(b, out, pitch, f == BcFormat::bc4_signed);
                break;
            }
            uint8_t r[16];
            bcdec_bc4(b, r, 4, f == BcFormat::bc4_signed);
            const uint8_t one = f == BcFormat::bc4_signed ? 0x7F : 0xFF;
            for (size_t y = 0; y < 4; ++y)
                for (size_t x = 0; x < 4; ++x) {
                    uint8_t* pixel = out + y * size_t(pitch) + 4 * x;
                    pixel[0] = r[4 * y + x];
                    pixel[1] = pixel[2] = 0;
                    pixel[3] = one;
                }
            break;
        }
        case BcFormat::bc5:
        case BcFormat::bc5_signed: {
            if (pixel_bytes == 2) {
                bcdec_bc5(b, out, pitch, f == BcFormat::bc5_signed);
                break;
            }
            uint8_t rg[33];  // the vendor advances both channel pointers after the last row
            bcdec_bc5(b, rg, 8, f == BcFormat::bc5_signed);
            const uint8_t one = f == BcFormat::bc5_signed ? 0x7F : 0xFF;
            for (size_t y = 0; y < 4; ++y)
                for (size_t x = 0; x < 4; ++x) {
                    uint8_t* pixel = out + y * size_t(pitch) + 4 * x;
                    const size_t channel = 2 * (4 * y + x);
                    pixel[0] = rg[channel];
                    pixel[1] = rg[channel + 1];
                    pixel[2] = 0;
                    pixel[3] = one;
                }
            break;
        }
        case BcFormat::bc6h_unsigned:
        case BcFormat::bc6h_signed: {
            uint16_t rgb[16 * 3];
            bcdec_bc6h_half(b, rgb, 4 * 3, f == BcFormat::bc6h_signed);
            for (size_t y = 0; y < 4; ++y)
                for (size_t x = 0; x < 4; ++x) {
                    const size_t channel = 3 * (4 * y + x);
                    const uint16_t pixel[4] = {rgb[channel], rgb[channel + 1], rgb[channel + 2], 0x3C00 /* 1.0 */};
                    std::memcpy(out + y * size_t(pitch) + 8 * x, pixel, sizeof pixel);
                }
            break;
        }
    }
}

}  // namespace

bool decode_bc(BcFormat f, std::span<const uint8_t> blocks, uint32_t width, uint32_t height, uint32_t slices,
               std::span<uint8_t> out, const ShareRows& share, BcOutput output) {
    const auto bw = static_cast<uint32_t>(detail::div_up(width, 4)), bh = static_cast<uint32_t>(detail::div_up(height, 4));
    const uint32_t in = bc_block_bytes(f), px = bc_decoded_bytes(f, output);
    const uint64_t compressed = detail::size_product({bw, bh, slices, in});
    const uint64_t pixels = detail::size_product({width, height, slices, px});
    if (!compressed || !pixels || blocks.size() < compressed || out.size() < pixels ||
        detail::overlap(blocks.first(compressed), out.first(pixels)))
        return false;
    const bool copy_blocks = reinterpret_cast<uintptr_t>(blocks.data()) % alignof(uint64_t) != 0;
    const uint64_t row_bytes = uint64_t(width) * px;
    // The vendor decoder uses aligned pixel stores and takes the pitch as int.
    const bool aligned_pixels = px < 4 || reinterpret_cast<uintptr_t>(out.data()) % alignof(uint32_t) == 0;
    const bool direct = aligned_pixels && row_bytes <= std::numeric_limits<int>::max();
    const int block_pitch = static_cast<int>(4 * px);
    const auto rows = [&](uint64_t first, uint64_t last) {  // rows of blocks, counted through the slices
        alignas(uint64_t) uint8_t texels[16 * 8], aligned[16];
        const uint8_t* next = blocks.data() + first * bw * in;
        for (uint64_t at = first; at < last; ++at) {
            const auto s = static_cast<uint32_t>(at / bh), by = static_cast<uint32_t>(at % bh);
            const uint32_t remaining = height - by * 4;
            const uint32_t h = std::min(4u, remaining);
            // The vendor advances its pointer once more after the last row.
            const bool row_after_block = remaining > 4 || s < slices - 1;
            uint8_t* const row = out.data() + (uint64_t(s) * height + by * 4) * row_bytes;
            for (uint32_t bx = 0; bx < bw; ++bx, next += in) {
                const uint8_t* source = next;
                if (copy_blocks) {
                    std::memcpy(aligned, source, in);
                    source = aligned;
                }
                const uint32_t w = std::min(4u, width - bx * 4);
                uint8_t* const destination = row + uint64_t(bx) * 4 * px;
                if (direct && row_after_block && w == 4 && h == 4) {
                    decode_block(f, source, destination, static_cast<int>(row_bytes), px);
                    continue;
                }
                decode_block(f, source, texels, block_pitch, px);
                for (uint32_t y = 0; y < h; ++y)
                    std::memcpy(destination + y * row_bytes, texels + y * size_t(block_pitch), w * px);
            }
        }
    };
    const uint64_t all = uint64_t(slices) * bh;
    constexpr uint64_t kWorthSharing = 4096;  // blocks: 256 x 256 texels
    if (share && all * bw >= kWorthSharing) share(all, rows);
    else rows(0, all);
    return true;
}

}  // namespace nx::gpu
