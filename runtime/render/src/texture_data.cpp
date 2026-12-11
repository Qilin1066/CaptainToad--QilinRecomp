// A texture's guest data for the host (texture_data.hpp), through the gpu library: NVN formats as Vulkan formats
// for this device (nx::gpu::vk_format), block-linear storage deswizzled (describe_texture, deswizzle_texture) and
// compressed formats the device can't sample decoded on the CPU (decode_bc, decode_astc).
#include "texture_data.hpp"

#include <algorithm>
#include <cstring>
#include <span>

#include "nx/gpu/format.hpp"
#include "nx/gpu/texture.hpp"

namespace nx::render::detail {

namespace {

nx::gpu::HostCaps g_caps;

bool attachment(VkPhysicalDevice physical, VkFormat format) {
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(physical, format, &p);
    return (p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
}

Numeric numeric_of(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT:
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
            return Numeric::uint;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32A32_SINT:
            return Numeric::sint;
        default: return Numeric::float_;
    }
}

// NVN's BC formats (0x41..0x50) as the decoder's.
bool bc_format(uint32_t nvn, nx::gpu::BcFormat& f) {
    using B = nx::gpu::BcFormat;
    static constexpr B kBc[] = {B::bc1, B::bc1_alpha, B::bc2, B::bc3, B::bc1, B::bc1_alpha, B::bc2, B::bc3,
                                B::bc4, B::bc4_signed, B::bc5, B::bc5_signed, B::bc7, B::bc7, B::bc6h_signed,
                                B::bc6h_unsigned};
    if (nvn < 0x41 || nvn > 0x50) return false;
    f = kBc[nvn - 0x41];
    return true;
}

uint64_t align(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

}  // namespace

void configure(VkPhysicalDevice physical, bool bc, bool astc) {
    // What the device lacks is decoded at upload.
    g_caps.astc_ldr = astc;
    g_caps.bc = bc;
    g_caps.d24_unorm_s8 = attachment(physical, VK_FORMAT_D24_UNORM_S8_UINT);
    g_caps.x8_d24 = attachment(physical, VK_FORMAT_X8_D24_UNORM_PACK32);
}

HostFormat host_format(uint32_t nvn_format) {
    const nx::gpu::FormatInfo i = nx::gpu::vk_format(nvn_format, g_caps);
    HostFormat f;
    if (i.vk_format == 0 || i.vertex_only) {  // an RGBA8 image without texels
        f.vk = VK_FORMAT_R8G8B8A8_UNORM;
        f.bytes = 4;
        return f;
    }
    f.vk = VkFormat(i.vk_format);
    f.block_width = i.block_width, f.block_height = i.block_height;
    f.bytes = i.bytes_per_element;
    switch (i.aspect) {
        case nx::gpu::Aspect::depth: f.aspect = VK_IMAGE_ASPECT_DEPTH_BIT; break;
        case nx::gpu::Aspect::stencil: f.aspect = VK_IMAGE_ASPECT_STENCIL_BIT; break;
        case nx::gpu::Aspect::depth_stencil: f.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; break;
        default: f.aspect = VK_IMAGE_ASPECT_COLOR_BIT; break;
    }
    f.numeric = numeric_of(f.vk);
    for (int k = 0; k < 4; ++k) f.swizzle[k] = i.swizzle[k];
    f.nvn = nvn_format;
    f.decode = uint8_t(i.decode);
    f.srgb = i.srgb;
    f.upload = f.aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    return f;
}

VkFormat vertex_format(uint32_t nvn_format) { return VkFormat(nx::gpu::vk_format(nvn_format, g_caps).vk_format); }

VkFormat fallback_format(VkFormat format) {
    switch (format) {
        case VK_FORMAT_X8_D24_UNORM_PACK32: return VK_FORMAT_D32_SFLOAT;
        case VK_FORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case VK_FORMAT_D16_UNORM_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

bool linear_data(const TextureDesc& desc, const HostFormat& format, LinearData& out) {
    out = {};
    if (!format.upload || !desc.memory || format.bytes == 0) return false;
    const bool is3d = desc.dim == Dim::D3;
    const bool arrayed = desc.dim == Dim::D1Array || desc.dim == Dim::D2Array || desc.dim == Dim::Cube ||
                         desc.dim == Dim::CubeArray;
    nx::gpu::TextureDesc t;
    t.width = desc.width, t.height = desc.height;
    t.depth = is3d ? std::max(desc.depth, 1u) : 1;
    t.layers = arrayed ? std::max(desc.depth, 1u) : 1;
    t.levels = desc.stride ? 1 : std::max(desc.levels, 1u);
    t.block_width = format.block_width, t.block_height = format.block_height;
    t.bytes_per_element = format.bytes;
    t.block_height_log2 = desc.block_height_log2;
    const nx::gpu::TextureLayout layout = nx::gpu::describe_texture(t);
    if (layout.levels.empty()) return false;

    // The guest's elements, level by level, each level all its layers.
    std::vector<uint8_t> elements(layout.linear_size);
    if (desc.stride) {
        const nx::gpu::LevelLayout& l = layout.levels[0];
        const uint64_t row = uint64_t(l.surface.width) * l.surface.bytes_per_element;
        const uint64_t rows = uint64_t(l.surface.height) * l.surface.depth;
        if (desc.stride < row || uint64_t(desc.stride) * (rows - 1) + row > desc.storage_size) return false;
        for (uint64_t y = 0; y < rows; ++y)
            std::memcpy(elements.data() + l.linear_offset + y * row, desc.memory + y * desc.stride, row);
    } else {
        if (layout.tiled_size > desc.storage_size) return false;
        if (!nx::gpu::deswizzle_texture(layout, {desc.memory, size_t(layout.tiled_size)}, elements)) return false;
    }

    const auto decode = nx::gpu::Decode(format.decode);
    nx::gpu::BcFormat bc{};
    if (decode == nx::gpu::Decode::bc || decode == nx::gpu::Decode::bc6h) {
        if (!bc_format(format.nvn, bc)) return false;
    }
    uint64_t offset = 0;
    for (uint32_t level = 0; level < layout.levels.size(); ++level) {
        const nx::gpu::LevelLayout& l = layout.levels[level];
        VkBufferImageCopy r{};
        r.imageSubresource = {format.aspect, level, 0, layout.layers};
        r.imageExtent = {l.width, l.height, l.depth};
        const uint32_t slices = layout.layers * l.depth;
        const std::span<const uint8_t> src(elements.data() + l.linear_offset, size_t(l.linear_layer_size) * layout.layers);
        if (decode == nx::gpu::Decode::none) {
            r.bufferOffset = l.linear_offset;
            out.regions.push_back(r);
            continue;
        }
        const uint64_t texel = decode == nx::gpu::Decode::bc6h ? 8 : 4;
        const uint64_t size = uint64_t(l.width) * l.height * slices * texel;
        offset = align(offset, 16);
        r.bufferOffset = offset;
        out.regions.push_back(r);
        if (out.bytes.size() < offset + size) out.bytes.resize(offset + size);
        const std::span<uint8_t> dst(out.bytes.data() + offset, size_t(size));
        if (decode == nx::gpu::Decode::astc)
            nx::gpu::decode_astc(src, l.width, l.height, slices, format.block_width, format.block_height, format.srgb,
                                 dst);
        else if (!nx::gpu::decode_bc(bc, src, l.width, l.height, slices, dst))
            return false;
        offset += size;
    }
    if (decode == nx::gpu::Decode::none) out.bytes = std::move(elements);
    return true;
}

}  // namespace nx::render::detail
