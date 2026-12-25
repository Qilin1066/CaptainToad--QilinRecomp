// A texture's guest data for the host (texture_data.hpp), through the gpu library: NVN formats as Vulkan formats
// for this device (nx::gpu::vk_format), block-linear storage deswizzled (describe_texture, deswizzle_texture) and
// compressed formats the device can't sample decoded on the CPU (decode_bc, decode_astc).
#include "texture_data.hpp"

#include <algorithm>
#include <cstring>
#include <new>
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

bool linear_data(const TextureDesc& desc, const HostFormat& format, LinearData& out) try {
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

    std::vector<uint8_t> elements;
    if (layout.linear_size > elements.max_size()) return false;

    // Validate the guest storage before allocating the intermediate buffer.
    uint64_t row_bytes = 0, rows = 0;
    if (desc.stride) {
        const nx::gpu::LevelLayout& l = layout.levels[0];
        row_bytes = uint64_t(l.surface.width) * l.surface.bytes_per_element;
        rows = layout.linear_size / row_bytes;
        const uint64_t storage = std::min<uint64_t>(desc.storage_size, SIZE_MAX);
        if (desc.stride < row_bytes || row_bytes > storage || rows - 1 > (storage - row_bytes) / desc.stride)
            return false;
    } else if (layout.tiled_size > desc.storage_size || layout.tiled_size > SIZE_MAX) {
        return false;
    }

    const auto decode = nx::gpu::Decode(format.decode);
    nx::gpu::BcFormat bc{};
    switch (decode) {
        case nx::gpu::Decode::bc:
        case nx::gpu::Decode::bc6h:
            if (!bc_format(format.nvn, bc)) return false;
            break;
        case nx::gpu::Decode::none:
        case nx::gpu::Decode::astc: break;
        default: return false;
    }
    LinearData result;
    result.regions.reserve(layout.levels.size());
    uint64_t decoded_end = 0;
    const uint64_t max_bytes = result.bytes.max_size();
    for (uint32_t level = 0; level < layout.levels.size(); ++level) {
        const nx::gpu::LevelLayout& l = layout.levels[level];
        VkBufferImageCopy r{};
        r.imageSubresource = {format.aspect, level, 0, layout.layers};
        r.imageExtent = {l.width, l.height, l.depth};
        r.bufferOffset = l.linear_offset;
        if (decode != nx::gpu::Decode::none) {
            const uint64_t texel = decode == nx::gpu::Decode::bc6h ? 8 : 4;
            const uint64_t slices = uint64_t(layout.layers) * l.depth;
            const uint64_t area = uint64_t(l.width) * l.height;
            if (slices > UINT32_MAX || decoded_end > max_bytes - 15) return false;
            r.bufferOffset = align(decoded_end, 16);
            if (area > (max_bytes - r.bufferOffset) / slices / texel) return false;
            decoded_end = r.bufferOffset + area * slices * texel;
        }
        result.regions.push_back(r);
    }

    const size_t input_size = static_cast<size_t>(layout.linear_size);
    const bool tight = desc.stride && desc.stride == row_bytes;
    std::span<const uint8_t> input;
    if (tight) {
        // All rows and layers are already packed. Software decoders can read them directly.
        input = {desc.memory, input_size};
    } else {
        elements.resize(input_size);
        if (desc.stride) {
            for (uint64_t y = 0; y < rows; ++y)
                std::memcpy(elements.data() + y * row_bytes, desc.memory + y * desc.stride, static_cast<size_t>(row_bytes));
        } else if (!nx::gpu::deswizzle_texture(layout, {desc.memory, size_t(layout.tiled_size)}, elements)) {
            return false;
        }
        input = elements;
    }

    if (decode == nx::gpu::Decode::none) {
        if (tight) result.bytes.assign(input.begin(), input.end());
        else result.bytes = std::move(elements);
    } else {
        result.bytes.resize(static_cast<size_t>(decoded_end));
        for (size_t level = 0; level < layout.levels.size(); ++level) {
            const nx::gpu::LevelLayout& l = layout.levels[level];
            const uint32_t slices = layout.layers * l.depth;
            const auto src = input.subspan(l.linear_offset, l.linear_layer_size * layout.layers);
            const auto dst = std::span<uint8_t>(result.bytes).subspan(result.regions[level].bufferOffset);
            if (decode == nx::gpu::Decode::astc)
                nx::gpu::decode_astc(src, l.width, l.height, slices, format.block_width, format.block_height, format.srgb, dst);
            else if (!nx::gpu::decode_bc(bc, src, l.width, l.height, slices, dst))
                return false;
        }
    }
    out = std::move(result);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

}  // namespace nx::render::detail
