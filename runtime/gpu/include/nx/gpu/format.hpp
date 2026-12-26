// NVN formats (NVNformat) as Vulkan formats. VkFormat and VkComponentSwizzle values are given as numbers, so this
// header needs no Vulkan headers; tests/format_test.cpp checks them against vulkan_core.h when it is available.
#pragma once

#include <array>
#include <cstdint>

namespace nx::gpu {

// What the host GPU can sample or render; the NVN layer fills it from its VkPhysicalDevice.
struct HostCaps {
    bool astc_ldr = false;        // textureCompressionASTC_LDR
    bool bc = true;               // textureCompressionBC
    bool d24_unorm_s8 = true;     // VK_FORMAT_D24_UNORM_S8_UINT as a depth attachment
    bool x8_d24 = true;           // VK_FORMAT_X8_D24_UNORM_PACK32 as a depth attachment
    bool a4b4g4r4 = true;         // VK_FORMAT_A4B4G4R4_UNORM_PACK16 sampled (Vulkan 1.3 has it, a device may not)
    bool b5g6r5 = true;           // VK_FORMAT_B5G6R5_UNORM_PACK16 sampled and drawn to
};

enum class Aspect : uint8_t { color, depth, stencil, depth_stencil };
// How the texture's data must be changed before the host gets it.
enum class Decode : uint8_t { none, astc, bc, bc6h };
// VkComponentSwizzle values.
enum Swz : uint8_t { kSwzIdentity = 0, kSwzZero = 1, kSwzOne = 2, kSwzR = 3, kSwzG = 4, kSwzB = 5, kSwzA = 6 };

struct FormatInfo {
    uint32_t vk_format = 0;            // VkFormat; 0 (VK_FORMAT_UNDEFINED) for NONE and unknown values
    uint8_t block_width = 1, block_height = 1;  // texels per element of the NVN data
    uint8_t bytes_per_element = 0;     // of the NVN data (a whole block for compressed formats)
    Aspect aspect = Aspect::color;
    Decode decode = Decode::none;      // != none: vk_format is the decoded format, upload what decode_* writes
    bool srgb = false;
    bool vertex_only = false;          // the integer-to-float vertex formats (*_UI2F, *_I2F) and their kin
    std::array<uint8_t, 4> swizzle{};  // r, g, b, a: Swz values (RGBX formats read alpha as one)
};

// The Vulkan side of an NVN format on a host with `caps`. Formats the host cannot sample become a format it can,
// with decode saying how (ASTC -> RGBA8, BC1-5/7 -> RGBA8, BC6H -> RGBA16F); depth formats it lacks become their
// 32-bit float relatives.
FormatInfo vk_format(uint32_t nvn_format, const HostCaps& caps = {});

// A few NVN format values the other parts name.
inline constexpr uint32_t kNvnRgba8 = 0x25, kNvnBc1 = 0x41, kNvnBc7Srgb = 0x4e, kNvnBc6hUfloat = 0x50,
                          kNvnAstc4x4 = 0x79, kNvnAstc12x12Srgb = 0x94, kNvnBgra8Srgb = 0x9c;

}  // namespace nx::gpu
