// NVNformat -> VkFormat. NVN's format values (0x01..0x9c) in the order of the SDK's NVNformat enum: R, RG, RGB and
// RGBA in 8/16/32 bits (normalized, signed, integer and float variants), stencil and depth, sRGB RGBA8, packed
// 16-bit, RGB10A2, R11G11B10F, RGB9E5, BC1-BC7, the integer-to-float vertex formats, RGB10A2 variants, RGBX
// variants, ASTC 4x4..12x12 (linear, then sRGB), BGR orders. VkFormat values are Vulkan's numbers (checked against
// vulkan_core.h by tests/format_test.cpp where the header is available). The value order is that of the
// reconstructed NVN header (h1k421, MIT); the substitutions follow nvn_format.cpp (MIT); see THIRD-PARTY-NOTICES.md.
#include "nx/gpu/format.hpp"

namespace nx::gpu {

namespace {

using A = Aspect;

struct Entry {
    uint32_t vk;
    uint8_t bytes;
    Aspect aspect;
    bool rgbx;         // alpha reads as one
    bool vertex_only;
    bool srgb;
};

// Index = NVN format value - 1.
constexpr Entry kFormats[] = {
    /* 0x01 R8               */ {         9,  1, A::color, false, false, false},  // R8_UNORM
    /* 0x02 R8               */ {        10,  1, A::color, false, false, false},  // R8_SNORM
    /* 0x03 R8               */ {        13,  1, A::color, false, false, false},  // R8_UINT
    /* 0x04 R8               */ {        14,  1, A::color, false, false, false},  // R8_SINT
    /* 0x05 R16              */ {        76,  2, A::color, false, false, false},  // R16_SFLOAT
    /* 0x06 R16              */ {        70,  2, A::color, false, false, false},  // R16_UNORM
    /* 0x07 R16              */ {        71,  2, A::color, false, false, false},  // R16_SNORM
    /* 0x08 R16              */ {        74,  2, A::color, false, false, false},  // R16_UINT
    /* 0x09 R16              */ {        75,  2, A::color, false, false, false},  // R16_SINT
    /* 0x0a R32              */ {       100,  4, A::color, false, false, false},  // R32_SFLOAT
    /* 0x0b R32              */ {        98,  4, A::color, false, false, false},  // R32_UINT
    /* 0x0c R32              */ {        99,  4, A::color, false, false, false},  // R32_SINT
    /* 0x0d RG8              */ {        16,  2, A::color, false, false, false},  // R8G8_UNORM
    /* 0x0e RG8              */ {        17,  2, A::color, false, false, false},  // R8G8_SNORM
    /* 0x0f RG8              */ {        20,  2, A::color, false, false, false},  // R8G8_UINT
    /* 0x10 RG8              */ {        21,  2, A::color, false, false, false},  // R8G8_SINT
    /* 0x11 RG16             */ {        83,  4, A::color, false, false, false},  // R16G16_SFLOAT
    /* 0x12 RG16             */ {        77,  4, A::color, false, false, false},  // R16G16_UNORM
    /* 0x13 RG16             */ {        78,  4, A::color, false, false, false},  // R16G16_SNORM
    /* 0x14 RG16             */ {        81,  4, A::color, false, false, false},  // R16G16_UINT
    /* 0x15 RG16             */ {        82,  4, A::color, false, false, false},  // R16G16_SINT
    /* 0x16 RG32             */ {       103,  8, A::color, false, false, false},  // R32G32_SFLOAT
    /* 0x17 RG32             */ {       101,  8, A::color, false, false, false},  // R32G32_UINT
    /* 0x18 RG32             */ {       102,  8, A::color, false, false, false},  // R32G32_SINT
    /* 0x19 RGB8             */ {        23,  3, A::color, false, false, false},  // R8G8B8_UNORM
    /* 0x1a RGB8             */ {        24,  3, A::color, false, false, false},  // R8G8B8_SNORM
    /* 0x1b RGB8             */ {        27,  3, A::color, false, false, false},  // R8G8B8_UINT
    /* 0x1c RGB8             */ {        28,  3, A::color, false, false, false},  // R8G8B8_SINT
    /* 0x1d RGB16            */ {        90,  6, A::color, false, false, false},  // R16G16B16_SFLOAT
    /* 0x1e RGB16            */ {        84,  6, A::color, false, false, false},  // R16G16B16_UNORM
    /* 0x1f RGB16            */ {        85,  6, A::color, false, false, false},  // R16G16B16_SNORM
    /* 0x20 RGB16            */ {        88,  6, A::color, false, false, false},  // R16G16B16_UINT
    /* 0x21 RGB16            */ {        89,  6, A::color, false, false, false},  // R16G16B16_SINT
    /* 0x22 RGB32            */ {       106, 12, A::color, false, false, false},  // R32G32B32_SFLOAT
    /* 0x23 RGB32            */ {       104, 12, A::color, false, false, false},  // R32G32B32_UINT
    /* 0x24 RGB32            */ {       105, 12, A::color, false, false, false},  // R32G32B32_SINT
    /* 0x25 RGBA8            */ {        37,  4, A::color, false, false, false},  // R8G8B8A8_UNORM
    /* 0x26 RGBA8            */ {        38,  4, A::color, false, false, false},  // R8G8B8A8_SNORM
    /* 0x27 RGBA8            */ {        41,  4, A::color, false, false, false},  // R8G8B8A8_UINT
    /* 0x28 RGBA8            */ {        42,  4, A::color, false, false, false},  // R8G8B8A8_SINT
    /* 0x29 RGBA16           */ {        97,  8, A::color, false, false, false},  // R16G16B16A16_SFLOAT
    /* 0x2a RGBA16           */ {        91,  8, A::color, false, false, false},  // R16G16B16A16_UNORM
    /* 0x2b RGBA16           */ {        92,  8, A::color, false, false, false},  // R16G16B16A16_SNORM
    /* 0x2c RGBA16           */ {        95,  8, A::color, false, false, false},  // R16G16B16A16_UINT
    /* 0x2d RGBA16           */ {        96,  8, A::color, false, false, false},  // R16G16B16A16_SINT
    /* 0x2e RGBA32           */ {       109, 16, A::color, false, false, false},  // R32G32B32A32_SFLOAT
    /* 0x2f RGBA32           */ {       107, 16, A::color, false, false, false},  // R32G32B32A32_UINT
    /* 0x30 RGBA32           */ {       108, 16, A::color, false, false, false},  // R32G32B32A32_SINT
    /* 0x31 STENCIL8         */ {       127,  1, A::stencil, false, false, false},  // S8_UINT
    /* 0x32 DEPTH16          */ {       124,  2, A::depth, false, false, false},  // D16_UNORM
    /* 0x33 DEPTH24          */ {       125,  4, A::depth, false, false, false},  // X8_D24_UNORM_PACK32
    /* 0x34 DEPTH32F         */ {       126,  4, A::depth, false, false, false},  // D32_SFLOAT
    /* 0x35 DEPTH24_STENCIL8 */ {       129,  4, A::depth_stencil, false, false, false},  // D24_UNORM_S8_UINT
    /* 0x36 DEPTH32F_STENCIL8 */ {       130,  8, A::depth_stencil, false, false, false},  // D32_SFLOAT_S8_UINT
    /* 0x37 RGBX8_SRGB       */ {        43,  4, A::color, true, false, true},  // R8G8B8A8_SRGB
    /* 0x38 RGBA8_SRGB       */ {        43,  4, A::color, false, false, true},  // R8G8B8A8_SRGB
    /* 0x39 RGBA4            */ {1000340001,  2, A::color, false, false, false},  // A4B4G4R4_UNORM_PACK16
    // The 16-bit colours: NVN names the lowest bits first (red is bits 0..4 of RGB5A1 and RGB565, as the game's own
    // textures show), Vulkan's packed formats the highest.
    /* 0x3a RGB5             */ {         8,  2, A::color, true, false, false},  // A1R5G5B5_UNORM_PACK16, turned below
    /* 0x3b RGB5A1           */ {         8,  2, A::color, false, false, false},  // A1R5G5B5_UNORM_PACK16, turned below
    /* 0x3c RGB565           */ {         5,  2, A::color, false, false, false},  // B5G6R5_UNORM_PACK16
    /* 0x3d RGB10A2          */ {        64,  4, A::color, false, false, false},  // A2B10G10R10_UNORM_PACK32
    /* 0x3e RGB10A2UI        */ {        68,  4, A::color, false, false, false},  // A2B10G10R10_UINT_PACK32
    /* 0x3f R11G11B10F       */ {       122,  4, A::color, false, false, false},  // B10G11R11_UFLOAT_PACK32
    /* 0x40 RGB9E5F          */ {       123,  4, A::color, false, false, false},  // E5B9G9R9_UFLOAT_PACK32
    /* 0x41 RGB_DXT1         */ {       131,  8, A::color, false, false, false},  // BC1_RGB_UNORM_BLOCK
    /* 0x42 RGBA_DXT1        */ {       133,  8, A::color, false, false, false},  // BC1_RGBA_UNORM_BLOCK
    /* 0x43 RGBA_DXT3        */ {       135, 16, A::color, false, false, false},  // BC2_UNORM_BLOCK
    /* 0x44 RGBA_DXT5        */ {       137, 16, A::color, false, false, false},  // BC3_UNORM_BLOCK
    /* 0x45 RGB_DXT1_SRGB    */ {       132,  8, A::color, false, false, true},  // BC1_RGB_SRGB_BLOCK
    /* 0x46 RGBA_DXT1_SRGB   */ {       134,  8, A::color, false, false, true},  // BC1_RGBA_SRGB_BLOCK
    /* 0x47 RGBA_DXT3_SRGB   */ {       136, 16, A::color, false, false, true},  // BC2_SRGB_BLOCK
    /* 0x48 RGBA_DXT5_SRGB   */ {       138, 16, A::color, false, false, true},  // BC3_SRGB_BLOCK
    /* 0x49 RGTC1_UNORM      */ {       139,  8, A::color, false, false, false},  // BC4_UNORM_BLOCK
    /* 0x4a RGTC1_SNORM      */ {       140,  8, A::color, false, false, false},  // BC4_SNORM_BLOCK
    /* 0x4b RGTC2_UNORM      */ {       141, 16, A::color, false, false, false},  // BC5_UNORM_BLOCK
    /* 0x4c RGTC2_SNORM      */ {       142, 16, A::color, false, false, false},  // BC5_SNORM_BLOCK
    /* 0x4d BPTC_UNORM       */ {       145, 16, A::color, false, false, false},  // BC7_UNORM_BLOCK
    /* 0x4e BPTC_UNORM_SRGB  */ {       146, 16, A::color, false, false, true},  // BC7_SRGB_BLOCK
    /* 0x4f BPTC_SFLOAT      */ {       144, 16, A::color, false, false, false},  // BC6H_SFLOAT_BLOCK
    /* 0x50 BPTC_UFLOAT      */ {       143, 16, A::color, false, false, false},  // BC6H_UFLOAT_BLOCK
    /* 0x51 R8_UI2F          */ {        11,  1, A::color, false, true, false},  // R8_USCALED
    /* 0x52 R8_I2F           */ {        12,  1, A::color, false, true, false},  // R8_SSCALED
    /* 0x53 R16_UI2F         */ {        72,  2, A::color, false, true, false},  // R16_USCALED
    /* 0x54 R16_I2F          */ {        73,  2, A::color, false, true, false},  // R16_SSCALED
    /* 0x55 R32_UI2F         */ {        98,  4, A::color, false, true, false},  // R32_UINT
    /* 0x56 R32_I2F          */ {        99,  4, A::color, false, true, false},  // R32_SINT
    /* 0x57 RG8_UI2F         */ {        18,  2, A::color, false, true, false},  // R8G8_USCALED
    /* 0x58 RG8_I2F          */ {        19,  2, A::color, false, true, false},  // R8G8_SSCALED
    /* 0x59 RG16_UI2F        */ {        79,  4, A::color, false, true, false},  // R16G16_USCALED
    /* 0x5a RG16_I2F         */ {        80,  4, A::color, false, true, false},  // R16G16_SSCALED
    /* 0x5b RG32_UI2F        */ {       101,  8, A::color, false, true, false},  // R32G32_UINT
    /* 0x5c RG32_I2F         */ {       102,  8, A::color, false, true, false},  // R32G32_SINT
    /* 0x5d RGB8_UI2F        */ {        25,  3, A::color, false, true, false},  // R8G8B8_USCALED
    /* 0x5e RGB8_I2F         */ {        26,  3, A::color, false, true, false},  // R8G8B8_SSCALED
    /* 0x5f RGB16_UI2F       */ {        86,  6, A::color, false, true, false},  // R16G16B16_USCALED
    /* 0x60 RGB16_I2F        */ {        87,  6, A::color, false, true, false},  // R16G16B16_SSCALED
    /* 0x61 RGB32_UI2F       */ {       104, 12, A::color, false, true, false},  // R32G32B32_UINT
    /* 0x62 RGB32_I2F        */ {       105, 12, A::color, false, true, false},  // R32G32B32_SINT
    /* 0x63 RGBA8_UI2F       */ {        39,  4, A::color, false, true, false},  // R8G8B8A8_USCALED
    /* 0x64 RGBA8_I2F        */ {        40,  4, A::color, false, true, false},  // R8G8B8A8_SSCALED
    /* 0x65 RGBA16_UI2F      */ {        93,  8, A::color, false, true, false},  // R16G16B16A16_USCALED
    /* 0x66 RGBA16_I2F       */ {        94,  8, A::color, false, true, false},  // R16G16B16A16_SSCALED
    /* 0x67 RGBA32_UI2F      */ {       107, 16, A::color, false, true, false},  // R32G32B32A32_UINT
    /* 0x68 RGBA32_I2F       */ {       108, 16, A::color, false, true, false},  // R32G32B32A32_SINT
    /* 0x69 RGB10A2SN        */ {        65,  4, A::color, false, false, false},  // A2B10G10R10_SNORM_PACK32
    /* 0x6a RGB10A2I         */ {        69,  4, A::color, false, false, false},  // A2B10G10R10_SINT_PACK32
    /* 0x6b RGB10A2_UI2F     */ {        66,  4, A::color, false, true, false},  // A2B10G10R10_USCALED_PACK32
    /* 0x6c RGB10A2_I2F      */ {        67,  4, A::color, false, true, false},  // A2B10G10R10_SSCALED_PACK32
    /* 0x6d RGBX8            */ {        37,  4, A::color, true, false, false},  // R8G8B8A8_UNORM
    /* 0x6e RGBX8            */ {        38,  4, A::color, true, false, false},  // R8G8B8A8_SNORM
    /* 0x6f RGBX8            */ {        41,  4, A::color, true, false, false},  // R8G8B8A8_UINT
    /* 0x70 RGBX8            */ {        42,  4, A::color, true, false, false},  // R8G8B8A8_SINT
    /* 0x71 RGBX16           */ {        97,  8, A::color, true, false, false},  // R16G16B16A16_SFLOAT
    /* 0x72 RGBX16           */ {        91,  8, A::color, true, false, false},  // R16G16B16A16_UNORM
    /* 0x73 RGBX16           */ {        92,  8, A::color, true, false, false},  // R16G16B16A16_SNORM
    /* 0x74 RGBX16           */ {        95,  8, A::color, true, false, false},  // R16G16B16A16_UINT
    /* 0x75 RGBX16           */ {        96,  8, A::color, true, false, false},  // R16G16B16A16_SINT
    /* 0x76 RGBX32           */ {       109, 16, A::color, true, false, false},  // R32G32B32A32_SFLOAT
    /* 0x77 RGBX32           */ {       107, 16, A::color, true, false, false},  // R32G32B32A32_UINT
    /* 0x78 RGBX32           */ {       108, 16, A::color, true, false, false},  // R32G32B32A32_SINT
    /* 0x79 ASTC_4x4         */ {       157, 16, A::color, false, false, false},  // ASTC_4x4_UNORM_BLOCK
    /* 0x7a ASTC_5x4         */ {       159, 16, A::color, false, false, false},  // ASTC_5x4_UNORM_BLOCK
    /* 0x7b ASTC_5x5         */ {       161, 16, A::color, false, false, false},  // ASTC_5x5_UNORM_BLOCK
    /* 0x7c ASTC_6x5         */ {       163, 16, A::color, false, false, false},  // ASTC_6x5_UNORM_BLOCK
    /* 0x7d ASTC_6x6         */ {       165, 16, A::color, false, false, false},  // ASTC_6x6_UNORM_BLOCK
    /* 0x7e ASTC_8x5         */ {       167, 16, A::color, false, false, false},  // ASTC_8x5_UNORM_BLOCK
    /* 0x7f ASTC_8x6         */ {       169, 16, A::color, false, false, false},  // ASTC_8x6_UNORM_BLOCK
    /* 0x80 ASTC_8x8         */ {       171, 16, A::color, false, false, false},  // ASTC_8x8_UNORM_BLOCK
    /* 0x81 ASTC_10x5        */ {       173, 16, A::color, false, false, false},  // ASTC_10x5_UNORM_BLOCK
    /* 0x82 ASTC_10x6        */ {       175, 16, A::color, false, false, false},  // ASTC_10x6_UNORM_BLOCK
    /* 0x83 ASTC_10x8        */ {       177, 16, A::color, false, false, false},  // ASTC_10x8_UNORM_BLOCK
    /* 0x84 ASTC_10x10       */ {       179, 16, A::color, false, false, false},  // ASTC_10x10_UNORM_BLOCK
    /* 0x85 ASTC_12x10       */ {       181, 16, A::color, false, false, false},  // ASTC_12x10_UNORM_BLOCK
    /* 0x86 ASTC_12x12       */ {       183, 16, A::color, false, false, false},  // ASTC_12x12_UNORM_BLOCK
    /* 0x87 ASTC_4x4_SRGB    */ {       158, 16, A::color, false, false, true},  // ASTC_4x4_SRGB_BLOCK
    /* 0x88 ASTC_5x4_SRGB    */ {       160, 16, A::color, false, false, true},  // ASTC_5x4_SRGB_BLOCK
    /* 0x89 ASTC_5x5_SRGB    */ {       162, 16, A::color, false, false, true},  // ASTC_5x5_SRGB_BLOCK
    /* 0x8a ASTC_6x5_SRGB    */ {       164, 16, A::color, false, false, true},  // ASTC_6x5_SRGB_BLOCK
    /* 0x8b ASTC_6x6_SRGB    */ {       166, 16, A::color, false, false, true},  // ASTC_6x6_SRGB_BLOCK
    /* 0x8c ASTC_8x5_SRGB    */ {       168, 16, A::color, false, false, true},  // ASTC_8x5_SRGB_BLOCK
    /* 0x8d ASTC_8x6_SRGB    */ {       170, 16, A::color, false, false, true},  // ASTC_8x6_SRGB_BLOCK
    /* 0x8e ASTC_8x8_SRGB    */ {       172, 16, A::color, false, false, true},  // ASTC_8x8_SRGB_BLOCK
    /* 0x8f ASTC_10x5_SRGB   */ {       174, 16, A::color, false, false, true},  // ASTC_10x5_SRGB_BLOCK
    /* 0x90 ASTC_10x6_SRGB   */ {       176, 16, A::color, false, false, true},  // ASTC_10x6_SRGB_BLOCK
    /* 0x91 ASTC_10x8_SRGB   */ {       178, 16, A::color, false, false, true},  // ASTC_10x8_SRGB_BLOCK
    /* 0x92 ASTC_10x10_SRGB  */ {       180, 16, A::color, false, false, true},  // ASTC_10x10_SRGB_BLOCK
    /* 0x93 ASTC_12x10_SRGB  */ {       182, 16, A::color, false, false, true},  // ASTC_12x10_SRGB_BLOCK
    /* 0x94 ASTC_12x12_SRGB  */ {       184, 16, A::color, false, false, true},  // ASTC_12x12_SRGB_BLOCK
    /* 0x95 BGR565           */ {         4,  2, A::color, false, false, false},  // R5G6B5_UNORM_PACK16
    /* 0x96 BGR5             */ {         8,  2, A::color, true, false, false},  // A1R5G5B5_UNORM_PACK16
    /* 0x97 BGR5A1           */ {         8,  2, A::color, false, false, false},  // A1R5G5B5_UNORM_PACK16
    /* 0x98 A1BGR5           */ {         6,  2, A::color, false, false, false},  // R5G5B5A1_UNORM_PACK16
    /* 0x99 BGRX8            */ {        44,  4, A::color, true, false, false},  // B8G8R8A8_UNORM
    /* 0x9a BGRA8            */ {        44,  4, A::color, false, false, false},  // B8G8R8A8_UNORM
    /* 0x9b BGRX8_SRGB       */ {        50,  4, A::color, true, false, true},  // B8G8R8A8_SRGB
    /* 0x9c BGRA8_SRGB       */ {        50,  4, A::color, false, false, true},  // B8G8R8A8_SRGB
};
static_assert(sizeof(kFormats) / sizeof(kFormats[0]) == 0x9c);

// Vulkan numbers the substitutions below use.
constexpr uint32_t kVkR8G8B8A8Unorm = 37, kVkR8G8B8A8Snorm = 38, kVkR8G8B8A8Srgb = 43, kVkR16G16B16A16Sfloat = 97,
                   kVkR5G6B5UnormPack16 = 4, kVkD32Sfloat = 126, kVkD32SfloatS8Uint = 130, kVkR4G4B4A4UnormPack16 = 2;

constexpr uint8_t kAstcSize[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
                                      {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};

}  // namespace

FormatInfo vk_format(uint32_t f, const HostCaps& caps) {
    FormatInfo info;
    if (f == 0 || f > 0x9c) return info;
    const Entry& e = kFormats[f - 1];
    info.vk_format = e.vk;
    info.bytes_per_element = e.bytes;
    info.aspect = e.aspect;
    info.srgb = e.srgb;
    info.vertex_only = e.vertex_only;
    info.swizzle = {kSwzIdentity, kSwzIdentity, kSwzIdentity, e.rgbx ? uint8_t(kSwzOne) : uint8_t(kSwzIdentity)};
    if (f >= 0x41 && f <= 0x50) {  // BC1..BC7: 4x4 blocks
        info.block_width = info.block_height = 4;
        if (!caps.bc) {
            const bool bc6h = f >= 0x4f;
            info.decode = bc6h ? Decode::bc6h : Decode::bc;
            info.vk_format = bc6h ? kVkR16G16B16A16Sfloat
                           : e.srgb ? kVkR8G8B8A8Srgb
                           : (f == 0x4a || f == 0x4c) ? kVkR8G8B8A8Snorm  // signed BC4 / BC5
                           : kVkR8G8B8A8Unorm;
        }
    } else if (f >= 0x79 && f <= 0x94) {  // ASTC
        const uint8_t* size = kAstcSize[(f - 0x79) % 14];
        info.block_width = size[0];
        info.block_height = size[1];
        if (!caps.astc_ldr) {
            info.decode = Decode::astc;
            info.vk_format = e.srgb ? kVkR8G8B8A8Srgb : kVkR8G8B8A8Unorm;
        }
    } else if (f == 0x33 && !caps.x8_d24) {
        info.vk_format = kVkD32Sfloat;  // same range for 0..1 depths
    } else if (f == 0x35 && !caps.d24_unorm_s8) {
        info.vk_format = kVkD32SfloatS8Uint;
    } else if (f == 0x3a || f == 0x3b) {
        // (A1B5G5R5, red lowest, is newer than Vulkan 1.3.)
        info.swizzle[0] = kSwzB, info.swizzle[2] = kSwzR;
    } else if (f == 0x3c && !caps.b5g6r5) {
        info.vk_format = kVkR5G6B5UnormPack16;  // (which every device can sample)
        info.swizzle[0] = kSwzB, info.swizzle[2] = kSwzR;
    } else if (f == 0x39 && !caps.a4b4g4r4) {
        // R4G4B4A4 holds R in the top nibble where A4B4G4R4 holds A: read the channels the other way round.
        info.vk_format = kVkR4G4B4A4UnormPack16;
        info.swizzle = {kSwzA, kSwzB, kSwzG, kSwzR};
    }
    return info;
}

}  // namespace nx::gpu
