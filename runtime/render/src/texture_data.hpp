#pragma once
// A texture's guest data for the host: its Vulkan format, and its texels from guest memory (block linear or pitch)
// as tightly packed rows with one buffer-to-image copy per level. The only place the renderer looks at NVN formats
// and Maxwell tiling, through the gpu library (nx::gpu: vk_format, describe_texture, deswizzle_texture, decode_bc,
// decode_astc).
#include <volk.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "nx/gpu/texture.hpp"
#include "nx/render/render.hpp"

namespace nx::render::detail {

// The ranges are sorted and coalesced, so their endpoints are also in order.
inline bool texture_memory_overlaps(const TextureDesc& desc, std::span<const MemoryRange> ranges) {
    if (!desc.memory || !desc.storage_size) return false;
    const auto start = reinterpret_cast<uintptr_t>(desc.memory);
    const auto hit = std::ranges::lower_bound(ranges, start, {}, &MemoryRange::last);
    return hit != ranges.end() && (hit->first <= start || hit->first - start < desc.storage_size);
}

// How a colour format's clear values are given: as floats, or as integers.
enum class Numeric : uint8_t { float_, uint, sint };
Numeric numeric_of(VkFormat format);

struct HostFormat {
    VkFormat vk = VK_FORMAT_UNDEFINED;
    uint32_t block_width = 1, block_height = 1;  // texels per element of the guest data
    uint32_t bytes = 0;                          // per element of the guest data
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    Numeric numeric = Numeric::float_;
    uint8_t swizzle[4]{};  // VkComponentSwizzle per component (RGBX formats read alpha as one)
    uint32_t nvn = 0;     // the NVN format
    uint8_t decode = 0;   // how the guest data becomes the image's texels (0: as it is)
    bool srgb = false;
    // The guest data can become the image's texels (deswizzled, decoded where `decode` says). False: unknown or
    // vertex-only formats, and depth and stencil ones; the image gets no texels from guest memory.
    bool upload = false;
};
// What the device can sample or draw into, asked once (attach) before host_format.
void configure(VkPhysicalDevice physical, bool bc, bool astc);  // bc, astc: the device samples them
HostFormat host_format(uint32_t nvn_format);

// An NVN format as a vertex attribute's (the vertex-only formats included); VK_FORMAT_UNDEFINED if unknown.
VkFormat vertex_format(uint32_t nvn_format);

// Depth formats the device may lack, and what stands in for them (VK_FORMAT_UNDEFINED: none).
VkFormat fallback_format(VkFormat format);

// Fingerprint of the snapshot used by a speculative decode, with the guest layout used to check it later.
struct TextureSourceCheck {
    size_t row_bytes = 0, rows = 0, stride = 0;  // one span for tight or block-linear storage
    uint64_t hash = 0;
    uint64_t fingerprint(const uint8_t* memory) const;
};

// Repacking writes every byte a decoder reads. Alignment gaps between mips are never read.
class TextureScratch {
public:
    static constexpr size_t kKeepBytes = size_t{16} << 20;
    std::span<uint8_t> for_write(size_t size);
    size_t capacity() const { return data_ ? capacity_ : 0; }
    nx::gpu::TextureLayout layout;

private:
    std::unique_ptr<uint8_t[]> data_;
    size_t capacity_ = 0;
};

struct LinearData {
    std::vector<uint8_t> bytes;
    std::vector<VkBufferImageCopy> regions;  // into the image, bufferOffset into bytes
    TextureScratch scratch;                // mip layout and repacked input to software decoders
};
// Every level and layer of the texture's storage, deswizzled and decoded. False (and nothing) if the storage is missing or too
// small for what the description says.
// `out`'s memory is used again: one LinearData for texture after texture spares making it each time.
// `place`: the upload allocation to write into directly, leaving `out.bytes` empty. A declined allocation for
// a software decode uses `out.bytes` so a renderer can keep scattered decoder stores out of uncached memory.
// The regions describe any source row padding retained in staging. `max_output` bounds all planned output bytes.
// `shared`: with the row crew's help (the renderer's thread, which a picture waits for).
// `source_check` hashes the same source snapshot used for decoding, for checking the result at first draw.
// With a source check, `snapshot_ready` is called after the last guest read. Return false to discard the snapshot.
bool linear_data(const TextureDesc& desc, const HostFormat& format, LinearData& out,
                 const std::function<uint8_t*(size_t bytes)>& place = {}, bool shared = true, size_t max_output = SIZE_MAX,
                 TextureSourceCheck* source_check = nullptr, const std::function<bool()>& snapshot_ready = {});

}  // namespace nx::render::detail
