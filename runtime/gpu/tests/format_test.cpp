// NVN format -> Vulkan format: every NVN value maps to a format of the right size, the compressed families decode
// when the host lacks them, the substitutions hold, and (with Vulkan's headers) the numbers match vulkan_core.h.
#include <string_view>

#include "check.hpp"
#include "nx/gpu/format.hpp"

#ifdef TOAD_GPU_HAVE_VULKAN_HEADERS
#include <vulkan/vulkan_core.h>
#endif

using namespace nx::gpu;

int main() {
    CHECK(vk_format(0).vk_format == 0);
    CHECK(vk_format(0x9d).vk_format == 0);
    for (uint32_t f = 1; f <= 0x9c; f++) {
        const FormatInfo i = vk_format(f);
        CHECK(i.vk_format != 0);
        CHECK(i.bytes_per_element >= 1 && i.bytes_per_element <= 16);
        CHECK(i.block_width >= 1 && i.block_height >= 1);
    }
    // Plain formats.
    CHECK(vk_format(kNvnRgba8).vk_format == 37 && vk_format(kNvnRgba8).bytes_per_element == 4);
    CHECK(vk_format(kNvnBgra8Srgb).vk_format == 50 && vk_format(kNvnBgra8Srgb).srgb);
    CHECK(vk_format(0x37).swizzle[3] == kSwzOne);       // RGBX8_SRGB: alpha reads one
    CHECK(vk_format(0x35).aspect == Aspect::depth_stencil);
    CHECK(vk_format(0x51).vertex_only);                 // R8_UI2F
    CHECK(vk_format(0x55).vk_format == 98);             // R32_UI2F: no 32-bit scaled format, R32_UINT
    // BC: native when the host has it, decoded to RGBA8 (signed BC4/BC5 to SNORM, BC6H to RGBA16F) when not.
    HostCaps no_bc;
    no_bc.bc = false;
    CHECK(vk_format(kNvnBc1).vk_format == 131 && vk_format(kNvnBc1).block_width == 4);
    CHECK(vk_format(kNvnBc1).bytes_per_element == 8);
    CHECK(vk_format(kNvnBc7Srgb).vk_format == 146);
    CHECK(vk_format(kNvnBc1, no_bc).decode == Decode::bc && vk_format(kNvnBc1, no_bc).vk_format == 37);
    CHECK(vk_format(kNvnBc7Srgb, no_bc).vk_format == 43);
    CHECK(vk_format(0x4a, no_bc).vk_format == 38);
    CHECK(vk_format(kNvnBc6hUfloat, no_bc).decode == Decode::bc6h && vk_format(kNvnBc6hUfloat, no_bc).vk_format == 97);
    CHECK(vk_format(kNvnBc6hUfloat, no_bc).block_width == 4);  // still the size of the data the game gave
    // ASTC: decoded unless the host has ASTC LDR.
    CHECK(vk_format(kNvnAstc4x4).decode == Decode::astc && vk_format(kNvnAstc4x4).vk_format == 37);
    CHECK(vk_format(kNvnAstc12x12Srgb).vk_format == 43);
    CHECK(vk_format(kNvnAstc12x12Srgb).block_width == 12 && vk_format(kNvnAstc12x12Srgb).block_height == 12);
    CHECK(vk_format(0x7d).block_width == 6 && vk_format(0x7d).block_height == 6);  // ASTC 6x6
    HostCaps astc;
    astc.astc_ldr = true;
    CHECK(vk_format(kNvnAstc4x4, astc).vk_format == 157 && vk_format(kNvnAstc4x4, astc).decode == Decode::none);
    CHECK(vk_format(kNvnAstc12x12Srgb, astc).vk_format == 184);
    // Depth and 4-bit substitutions.
    HostCaps old;
    old.d24_unorm_s8 = old.x8_d24 = old.a4b4g4r4 = false;
    CHECK(vk_format(0x33, old).vk_format == 126);
    CHECK(vk_format(0x35, old).vk_format == 130);
    CHECK(vk_format(0x39).vk_format == 1000340001);
    CHECK(vk_format(0x39, old).vk_format == 2 && vk_format(0x39, old).swizzle[0] == kSwzA);

    // The 16-bit colours: where each channel lies in Vulkan's packed format (first the highest bits), through the
    // swizzle, against NVN's order (first the lowest).
    struct Packed { uint32_t nvn; const char* low_first; int bits[4]; };  // bits of r, g, b, a
    static constexpr Packed kPacked[] = {
        {0x39, "rgba", {4, 4, 4, 4}}, {0x3a, "rgb1", {5, 5, 5, 1}}, {0x3b, "rgba", {5, 5, 5, 1}}, {0x3c, "rgb", {5, 6, 5, 0}},
        {0x95, "bgr", {5, 6, 5, 0}},  {0x96, "bgr1", {5, 5, 5, 1}}, {0x97, "bgra", {5, 5, 5, 1}}, {0x98, "abgr", {5, 5, 5, 1}}};
    const auto high_first = [](uint32_t vk) {
        return vk == 1000340001 ? "abgr" : vk == 2 ? "rgba" : vk == 4 ? "rgb" : vk == 5 ? "bgr" : vk == 6 ? "rgba"
             : vk == 7 ? "bgra" : vk == 8 ? "argb" : "";
    };
    const std::string_view names = "rgba";
    HostCaps few;
    few.a4b4g4r4 = few.b5g6r5 = false;
    for (const HostCaps& caps : {HostCaps{}, few})
        for (const Packed& p : kPacked) {
            const FormatInfo i = vk_format(p.nvn, caps);
            const std::string_view layout = high_first(i.vk_format);
            int at = 0;
            for (const char* c = p.low_first; *c; ++c) {
                const size_t channel = names.find(*c == '1' ? 'a' : *c);
                const uint8_t s = i.swizzle[channel];
                if (*c == '1') {
                    CHECK(s == kSwzOne);
                    continue;
                }
                const char read = s == kSwzIdentity ? names[channel] : names[size_t(s - kSwzR)];
                int low = 0;  // where Vulkan's channel begins
                for (size_t k = layout.size(); k-- > 0 && layout[k] != read;) low += p.bits[names.find(layout[k])];
                CHECK(layout.find(read) != layout.npos && low == at);
                at += p.bits[channel];
            }
        }

#ifdef TOAD_GPU_HAVE_VULKAN_HEADERS
    CHECK(vk_format(kNvnRgba8).vk_format == VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(vk_format(0x3f).vk_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32);
    CHECK(vk_format(0x40).vk_format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);
    CHECK(vk_format(0x36).vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT);
    CHECK(vk_format(0x50).vk_format == VK_FORMAT_BC6H_UFLOAT_BLOCK);
    CHECK(vk_format(0x94, astc).vk_format == VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
    CHECK(vk_format(0x95).vk_format == VK_FORMAT_R5G6B5_UNORM_PACK16);
    CHECK(vk_format(0x3c).vk_format == VK_FORMAT_B5G6R5_UNORM_PACK16 && vk_format(0x3b).vk_format == VK_FORMAT_A1R5G5B5_UNORM_PACK16);
    CHECK(vk_format(0x39).vk_format == VK_FORMAT_A4B4G4R4_UNORM_PACK16);
    CHECK(vk_format(0x6b).vk_format == VK_FORMAT_A2B10G10R10_USCALED_PACK32);
    std::printf("checked against vulkan_core.h\n");
#endif
    return test::check_result();
}
