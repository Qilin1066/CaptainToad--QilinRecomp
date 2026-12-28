// A texture's guest data for the host (texture_data.hpp), through the gpu library: NVN formats as Vulkan formats
// for this device (nx::gpu::vk_format), block-linear storage deswizzled (describe_texture, deswizzle_texture) and
// compressed formats the device can't sample decoded on the CPU (decode_bc, decode_astc).
#include "texture_data.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <new>
#include <span>

#include "nx/gpu/format.hpp"
#include "nx/gpu/texture.hpp"
#include "pipeline_store.hpp"  // Hasher
#include "row_crew.hpp"

namespace nx::render::detail {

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
        case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
            return Numeric::sint;
        default: return Numeric::float_;
    }
}

namespace {

enum Cap : uint32_t {
    kAstc = 1u << 0,
    kBc = 1u << 1,
    kD24Stencil = 1u << 2,
    kX8D24 = 1u << 3,
    kA4B4G4R4 = 1u << 4,
    kB5G6R5 = 1u << 5,
};

constexpr uint32_t cap_bits(const nx::gpu::HostCaps& caps) {
    return (caps.astc_ldr ? kAstc : 0u) | (caps.bc ? kBc : 0u) |
           (caps.d24_unorm_s8 ? kD24Stencil : 0u) | (caps.x8_d24 ? kX8D24 : 0u) |
           (caps.a4b4g4r4 ? kA4B4G4R4 : 0u) | (caps.b5g6r5 ? kB5G6R5 : 0u);
}

// Game threads ask about formats when submitting texture work, including during a device change.
std::atomic<uint32_t> g_cap_bits{cap_bits({})};

nx::gpu::HostCaps format_caps() {
    const uint32_t bits = g_cap_bits.load(std::memory_order_relaxed);
    return {.astc_ldr = bool(bits & kAstc), .bc = bool(bits & kBc),
            .d24_unorm_s8 = bool(bits & kD24Stencil), .x8_d24 = bool(bits & kX8D24),
            .a4b4g4r4 = bool(bits & kA4B4G4R4), .b5g6r5 = bool(bits & kB5G6R5)};
}

bool can(VkPhysicalDevice physical, VkFormat format, VkFormatFeatureFlags all) {
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(physical, format, &p);
    return (p.optimalTilingFeatures & all) == all;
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

}  // namespace

void configure(VkPhysicalDevice physical, bool bc, bool astc) {
    // What the device lacks is decoded at upload.
    constexpr VkFormatFeatureFlags depth = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    constexpr VkFormatFeatureFlags sampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    const nx::gpu::HostCaps caps{
        .astc_ldr = astc,
        .bc = bc,
        .d24_unorm_s8 = can(physical, VK_FORMAT_D24_UNORM_S8_UINT, depth),
        .x8_d24 = can(physical, VK_FORMAT_X8_D24_UNORM_PACK32, depth),
        .a4b4g4r4 = can(physical, VK_FORMAT_A4B4G4R4_UNORM_PACK16, sampled),
        .b5g6r5 = can(physical, VK_FORMAT_B5G6R5_UNORM_PACK16, sampled | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT),
    };
    g_cap_bits.store(cap_bits(caps), std::memory_order_relaxed);
}

HostFormat host_format(uint32_t nvn_format) {
    const nx::gpu::FormatInfo i = nx::gpu::vk_format(nvn_format, format_caps());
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
    if (i.decode == nx::gpu::Decode::bc) {
        if (nvn_format == 0x49) f.vk = VK_FORMAT_R8_UNORM;
        if (nvn_format == 0x4a) f.vk = VK_FORMAT_R8_SNORM;
        if (nvn_format == 0x4b) f.vk = VK_FORMAT_R8G8_UNORM;
        if (nvn_format == 0x4c) f.vk = VK_FORMAT_R8G8_SNORM;
    }
    f.numeric = numeric_of(f.vk);
    for (int k = 0; k < 4; ++k) f.swizzle[k] = i.swizzle[k];
    f.nvn = nvn_format;
    f.decode = uint8_t(i.decode);
    f.srgb = i.srgb;
    f.upload = f.aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    return f;
}

VkFormat vertex_format(uint32_t nvn_format) { return VkFormat(nx::gpu::vk_format(nvn_format, format_caps()).vk_format); }

VkFormat fallback_format(VkFormat format) {
    switch (format) {
        case VK_FORMAT_X8_D24_UNORM_PACK32: return VK_FORMAT_D32_SFLOAT;
        case VK_FORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case VK_FORMAT_D16_UNORM_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

uint64_t TextureSourceCheck::fingerprint(const uint8_t* memory) const {
    Hasher hasher;
    // Aligned contiguous rows have the same word boundaries as one large input.
    if (stride == row_bytes && row_bytes % sizeof(uint64_t) == 0)
        hasher.bytes(memory, rows * row_bytes);
    else
        for (size_t row = 0; row < rows; ++row) hasher.bytes(memory + row * stride, row_bytes);
    return hasher.done().lo;
}

std::span<uint8_t> TextureScratch::for_write(size_t size) {
    if (size > capacity()) {
        const size_t next = size <= kKeepBytes ? std::bit_ceil(size) : size;
        data_ = std::make_unique_for_overwrite<uint8_t[]>(next);
        capacity_ = next;
    }
    return {data_.get(), size};
}

bool linear_data(const TextureDesc& desc, const HostFormat& format, LinearData& out,
                 const std::function<uint8_t*(size_t bytes)>& place, bool shared, size_t max_output,
                 TextureSourceCheck* source_check, const std::function<bool()>& snapshot_ready) try {
    out.regions.clear();
    const auto fail = [&] {
        out.bytes.clear();
        out.regions.clear();
        return false;
    };
    if (!format.upload || !desc.memory || format.bytes == 0) return fail();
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
    auto& layout = out.scratch.layout;
    nx::gpu::describe_texture(t, layout);
    if (layout.levels.empty() || layout.linear_size > out.bytes.max_size()) return fail();

    // Validate the guest storage before allocating the intermediate buffer.
    uint64_t row_bytes = 0, rows = 0;
    if (desc.stride) {
        const nx::gpu::LevelLayout& l = layout.levels[0];
        row_bytes = uint64_t(l.surface.width) * l.surface.bytes_per_element;
        rows = layout.linear_size / row_bytes;
        const uint64_t storage = std::min<uint64_t>(desc.storage_size, SIZE_MAX);
        if (desc.stride < row_bytes || row_bytes > storage || rows - 1 > (storage - row_bytes) / desc.stride)
            return fail();
    } else if (layout.tiled_size > desc.storage_size || layout.tiled_size > SIZE_MAX) {
        return fail();
    }

    const auto decode = nx::gpu::Decode(format.decode);
    nx::gpu::BcFormat bc{};
    switch (decode) {
        case nx::gpu::Decode::bc:
        case nx::gpu::Decode::bc6h:
            if (!bc_format(format.nvn, bc) || format.bytes != nx::gpu::bc_block_bytes(bc) ||
                format.block_width != 4 || format.block_height != 4) return fail();
            break;
        case nx::gpu::Decode::astc:
            if (format.bytes != 16 || format.block_width < 4 || format.block_width > 12 ||
                format.block_height < 4 || format.block_height > 12) return fail();
            break;
        case nx::gpu::Decode::none: break;
        default: return fail();
    }
    // In pieces of an eighth of what each thread would get, for the threads that are held up.
    static const nx::gpu::ShareRows with_crew = [](uint64_t count, const std::function<void(uint64_t, uint64_t)>& part) {
        row_crew().run(count, std::max<uint64_t>(count / 32, 1), part);
    };
    static const nx::gpu::ShareRows alone;
    const nx::gpu::ShareRows& share = shared ? with_crew : alone;
    out.regions.reserve(layout.levels.size());
    uint64_t decoded_end = 0;
    constexpr auto bc_output = nx::gpu::BcOutput::packed;
    const uint64_t decoded_texel = decode == nx::gpu::Decode::astc ? 4 : nx::gpu::bc_decoded_bytes(bc, bc_output);
    const uint64_t max_bytes = std::min(max_output, out.bytes.max_size());
    if (decode == nx::gpu::Decode::none && layout.linear_size > max_bytes) return fail();
    for (uint32_t level = 0; level < layout.levels.size(); ++level) {
        const nx::gpu::LevelLayout& l = layout.levels[level];
        VkBufferImageCopy r{};
        r.imageSubresource = {format.aspect, level, 0, layout.layers};
        r.imageExtent = {l.width, l.height, l.depth};
        r.bufferOffset = l.linear_offset;
        if (decode != nx::gpu::Decode::none) {
            const uint64_t slices = uint64_t(layout.layers) * l.depth;
            const uint64_t area = uint64_t(l.width) * l.height;
            const uint64_t padding = (0 - decoded_end) & 15u;
            if (slices > UINT32_MAX || padding > max_bytes - decoded_end) return fail();
            r.bufferOffset = decoded_end + padding;
            if (area > (max_bytes - r.bufferOffset) / slices / decoded_texel) return fail();
            decoded_end = r.bufferOffset + area * slices * decoded_texel;
        }
        out.regions.push_back(r);
    }

    const size_t input_size = static_cast<size_t>(layout.linear_size);
    const bool tight = desc.stride && desc.stride == row_bytes;
    const bool placing = place && decode == nx::gpu::Decode::none;
    if (!source_check && placing && desc.stride && !tight && desc.stride - row_bytes <= row_bytes / 8 &&
        (rows - 1) * desc.stride + row_bytes <= max_bytes &&
        desc.stride <= INT32_MAX && desc.stride % format.bytes == 0) {
        const uint64_t row_texels = uint64_t(desc.stride / format.bytes) * format.block_width;
        if (row_texels <= UINT32_MAX) {
            // Vulkan skips the padding itself. The last row needs only its texels, as validated above.
            const size_t bytes = size_t((rows - 1) * desc.stride + row_bytes);
            auto* const staged = place(bytes);
            if (!staged) return fail();
            std::memcpy(staged, desc.memory, bytes);
            out.regions.front().bufferRowLength = uint32_t(row_texels);
            out.bytes.clear();
            return true;
        }
    }
    const uint8_t* storage = desc.memory;
    std::span<uint8_t> packed_scratch;
    if (source_check && !desc.stride) {
        // Freeze the tiled footprint for both the hash and the deswizzle. Keep the packed decoder input beside it.
        const size_t tiled_size = size_t(layout.tiled_size);
        const size_t packed_size = decode == nx::gpu::Decode::none ? 0 : input_size;
        if (tiled_size > SIZE_MAX - packed_size) return fail();
        const auto scratch = out.scratch.for_write(packed_size + tiled_size);
        packed_scratch = scratch.first(packed_size);
        const auto frozen = scratch.last(tiled_size);
        std::memcpy(frozen.data(), storage, tiled_size);
        storage = frozen.data();
        if (snapshot_ready && !snapshot_ready()) return fail();
    }
    std::span<const uint8_t> input;
    if (tight && !source_check) {
        // All rows and layers are already packed. Software decoders can read them directly.
        input = {desc.memory, input_size};
    } else {
        std::span<uint8_t> into;
        if (placing) {
            auto* const staged = place(input_size);
            if (!staged) return fail();
            into = {staged, input_size};
        } else if (decode != nx::gpu::Decode::none) {
            into = packed_scratch.empty() ? out.scratch.for_write(input_size) : packed_scratch;
        } else {
            out.bytes.clear();
            out.bytes.resize(input_size);
            into = out.bytes;
        }
        if (tight) {
            std::memcpy(into.data(), storage, input_size);
        } else if (desc.stride) {
            const auto pack = [&](uint64_t first, uint64_t last) {
                for (uint64_t y = first; y < last; ++y)
                    std::memcpy(into.data() + y * row_bytes, storage + y * desc.stride, size_t(row_bytes));
            };
            // Keep narrow or small uploads on the render thread and leave speculative snapshots on their own worker.
            if (share && rows >= 64 && input_size >= (size_t{4} << 20)) share(rows, pack);
            else pack(0, rows);
        } else if (!nx::gpu::deswizzle_texture(layout, {storage, size_t(layout.tiled_size)}, into, share)) {
            return fail();
        }
        input = into;
    }

    if (source_check) {
        if (desc.stride && snapshot_ready && !snapshot_ready()) return fail();
        if (desc.stride && !tight) {
            // Hash the packed rows in the same boundaries the later check uses for the pitched source.
            *source_check = {size_t(row_bytes), size_t(rows), desc.stride};
            const TextureSourceCheck packed{size_t(row_bytes), size_t(rows), size_t(row_bytes)};
            source_check->hash = packed.fingerprint(input.data());
        } else {
            *source_check = {tight ? input_size : size_t(layout.tiled_size), 1, 0};
            source_check->hash = source_check->fingerprint(tight ? input.data() : storage);
        }
    }

    if (placing) {
        if (tight && !source_check) {
            auto* const staged = place(input_size);
            if (!staged) return fail();
            std::memcpy(staged, input.data(), input_size);
        }
        out.bytes.clear();
    } else if (decode == nx::gpu::Decode::none) {
        if (tight && !source_check) out.bytes.assign(input.begin(), input.end());
    } else {
        const size_t output_size = static_cast<size_t>(decoded_end);
        uint8_t* destination = place ? place(output_size) : nullptr;
        const bool buffered = !destination;
        if (buffered) {
            out.bytes.resize(output_size);
            destination = out.bytes.data();
        } else {
            out.bytes.clear();
        }
        const std::span<uint8_t> output(destination, output_size);
        size_t previous_end = 0;
        for (size_t level = 0; level < layout.levels.size(); ++level) {
            const nx::gpu::LevelLayout& l = layout.levels[level];
            const uint32_t slices = layout.layers * l.depth;
            const auto src = input.subspan(l.linear_offset, l.linear_layer_size * layout.layers);
            const size_t mip_size = size_t(l.width) * l.height * slices * size_t(decoded_texel);
            const size_t offset = size_t(out.regions[level].bufferOffset);
            // The decoder fills the texels. Only the alignment gaps need zeroing in the CPU copy.
            if (buffered && offset > previous_end)
                std::fill(output.begin() + previous_end, output.begin() + offset, uint8_t{0});
            previous_end = offset + mip_size;
            const auto dst = output.subspan(offset, mip_size);
            if (decode == nx::gpu::Decode::astc)
                nx::gpu::decode_astc(src, l.width, l.height, slices, format.block_width, format.block_height, format.srgb,
                                     dst, share);
            else if (!nx::gpu::decode_bc(bc, src, l.width, l.height, slices, dst, share, bc_output))
                return fail();
        }
    }
    return true;
} catch (const std::bad_alloc&) {
    out = {};
    return false;
}

}  // namespace nx::render::detail
