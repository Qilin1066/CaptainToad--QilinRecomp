#include "replayer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <new>

namespace nx::render::detail {

namespace {
constexpr uint64_t kCopyEvery = 30;
constexpr uint64_t kQuietPresents = 24;
constexpr uint64_t kRecentPresents = 120;
constexpr size_t kMaxImageBytes = size_t{4} << 20;
constexpr size_t kMaxTotalBytes = size_t{16} << 20;

constexpr size_t kCopyAlignment = 192;  // common multiple of the supported texel sizes and of four

struct RecoveryLayout {
    std::vector<RecoveryRange> ranges;
    size_t size = 0;

    std::vector<VkBufferImageCopy> regions() const {
        std::vector<VkBufferImageCopy> result;
        result.reserve(ranges.size());
        for (const auto& range : ranges)
            result.insert(result.end(), range.planes.begin(), range.planes.begin() + range.plane_count);
        return result;
    }
};

uint32_t depth_bytes(VkFormat format) {
    switch (format) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT: return 4;
        default: return 0;
    }
}

size_t subresource_index(uint32_t layers, uint32_t level, uint32_t layer) {
    return size_t(level) * layers + layer;
}

size_t layer_bytes(const RecoveryRange& range) {
    return range.bytes_per_layer[0] + range.bytes_per_layer[1];
}

// Group contiguous array layers into one copy per aspect. Each group's layer
// payloads are tightly packed, while each aspect starts at an aligned offset.
template<class Wanted>
void recovery_layout(const Texture& t, size_t limit, const Wanted& wanted, RecoveryLayout& out) {
    out.ranges.clear();
    out.size = 0;
    const auto& img = t.gpu;
    const auto& format = t.format;
    const auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!img || !img.levels || img.levels > 32 || !img.layers || img.samples != VK_SAMPLE_COUNT_1_BIT ||
        (img.usage & usage) != usage || img.width != t.desc.width || img.height != t.desc.height ||
        img.depth != (t.desc.dim == Dim::D3 ? t.desc.depth : 1)) return;

    constexpr VkImageAspectFlags depth_stencil = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    std::array<VkImageAspectFlags, 2> aspects{};
    std::array<uint32_t, 2> bytes{};
    uint32_t plane_count = 0;
    if (img.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (img.format != format.vk || format.block_width != 1 || format.block_height != 1 || !format.bytes) return;
        aspects[plane_count] = VK_IMAGE_ASPECT_COLOR_BIT;
        bytes[plane_count++] = format.bytes;
    } else {
        if (!(img.aspect & depth_stencil) || (img.aspect & ~depth_stencil)) return;
        if (img.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
            if (!depth_bytes(img.format)) return;
            aspects[plane_count] = VK_IMAGE_ASPECT_DEPTH_BIT;
            bytes[plane_count++] = depth_bytes(img.format);
        }
        if (img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
            aspects[plane_count] = VK_IMAGE_ASPECT_STENCIL_BIT;
            bytes[plane_count++] = 1;
        }
    }

    for (uint32_t level = 0; level < img.levels; ++level) {
        RecoveryRange range{};
        range.plane_count = plane_count;
        const VkExtent3D extent{std::max(img.width >> level, 1u), std::max(img.height >> level, 1u),
                                std::max(img.depth >> level, 1u)};
        bool fits_level = true;
        for (uint32_t p = 0; p < plane_count; ++p) {
            const uint64_t row = uint64_t(extent.width) * bytes[p];
            if (row > limit / extent.height / extent.depth) {
                fits_level = false;
                break;
            }
            range.bytes_per_layer[p] = size_t(row * extent.height * extent.depth);
            range.planes[p].imageSubresource = {aspects[p], level, 0, 0};
            range.planes[p].imageExtent = extent;
        }
        if (!fits_level) continue;

        const auto pack = [&](uint32_t layers, uint32_t first) {
            size_t cursor = out.size;
            for (uint32_t p = 0; p < plane_count; ++p) {
                cursor = (cursor + kCopyAlignment - 1) / kCopyAlignment * kCopyAlignment;
                if (cursor >= limit || layers > (limit - cursor) / range.bytes_per_layer[p]) return size_t{0};
                range.planes[p].bufferOffset = cursor;
                range.planes[p].imageSubresource.baseArrayLayer = first;
                range.planes[p].imageSubresource.layerCount = layers;
                cursor += layers * range.bytes_per_layer[p];
            }
            return cursor;
        };
        for (uint32_t layer = 0; layer < img.layers;) {
            if (!wanted(level, layer)) {
                ++layer;
                continue;
            }
            uint32_t end = layer + 1;
            while (end < img.layers && wanted(level, end)) ++end;
            size_t packed = pack(end - layer, layer);
            if (!packed) {
                // Fit as many layers as possible without giving up the smaller mips.
                uint32_t low = 0, high = end - layer;
                while (high - low > 1) {
                    const uint32_t middle = low + (high - low) / 2;
                    if (pack(middle, layer)) low = middle;
                    else high = middle;
                }
                if (!low) break;
                packed = pack(low, layer);
            }
            out.ranges.push_back(range);
            out.size = packed;
            layer = end;
        }
    }
}
}  // namespace

void Replayer::note_target_write(Texture& t, uint32_t level, uint32_t layer, uint32_t layers) {
    t.gpu.changed_levels |= 1u << level;
    t.drawn = true;
    if (t.desc.window) return;
    const uint32_t image_layers = t.gpu.layers;
    if (t.gpu.type == VK_IMAGE_TYPE_3D) layer = 0, layers = 1;  // a volume mip is one Vulkan subresource
    if (layer >= image_layers || !layers) return;
    layers = std::min(layers, image_layers - layer);
    const size_t total = size_t(t.gpu.levels) * image_layers;
    if (total > 1 && !t.recovery_write_present) {
        try {
            t.recovery_writes.resize(total);
        } catch (const std::bad_alloc&) {
            // The whole texture shares one last-write time if this allocation fails.
        }
    }
    t.recovery_write_present = presents_seen_ + 1;
    const size_t first = subresource_index(image_layers, level, layer);
    const size_t end = first + layers;
    if (t.recovery_writes.size() == total)
        std::fill(t.recovery_writes.begin() + first, t.recovery_writes.begin() + end, t.recovery_write_present);
    if (t.recovery_copy_slot != Texture::kNoRecoverySlot) {
        auto& pending = frames_[t.recovery_copy_slot].recovery_back.overwritten;
        std::fill(pending.begin() + first, pending.begin() + end, true);
    }
    if (t.recovery.size) {
        for (size_t index = first; index < end; ++index) {
            auto& payload = t.recovery.payloads[index];
            t.recovery.size -= payload.size();
            payload = std::vector<uint8_t>{};
        }
        if (!t.recovery.size) t.recovery = {};
    }
}

// A pass can test an attachment or mask every write. Only a write takes ownership,
// invalidates its snapshot or makes a CPU-visible image need copying back.
void Replayer::note_attachment_writes(uint32_t mask) {
    uint32_t pending = mask & pass_write_pending_;
    pass_write_pending_ &= ~pending;
    const auto& attached = pass_left_ ? pass_targets_ : targets_;
    for (; pending; pending &= pending - 1) {
        const auto slot = std::countr_zero(pending);
        const TextureId id = slot == 8 ? attached.depth : attached.colors[slot];
        if (auto it = textures().find(id); it != textures().end()) {
            note_target_write(it->second, pass_write_levels_[slot], pass_write_layers_[slot], 1);
            if (pass_base_readback_ & (1u << slot)) mark_written(id, it->second);
        }
    }
}

// Snapshot stable, missing subresources of one recently sampled texture per interval.
void Replayer::copy_recovery_target(TextureId presented) {
    if (!presents_seen_ || presents_seen_ % kCopyEvery) return;
    size_t used = 0, reclaimable = 0;
    const uint64_t oldest = presents_seen_ - std::min(presents_seen_, kRecentPresents);
    const auto cold = [oldest](const Texture& t) { return t.recovery_read_present < oldest; };
    const uint64_t quiet_through = presents_seen_ - std::min(presents_seen_, kQuietPresents);
    RecoveryLayout chosen_layout, layout;
    Texture* chosen = nullptr;
    TextureId chosen_id = 0;
    uint32_t recent = 0, stable = 0, eligible = 0;
    for (const Frame& f : frames_) used += f.recovery_back.size;
    for (auto& [id, t] : textures()) {
        if (t.gpu && t.recovery.size && !t.recovery.shape.matches(t.gpu)) t.recovery = {};
        used += t.recovery.size;
        if (cold(t)) reclaimable += t.recovery.size;
    }
    const size_t retained = used - reclaimable;
    if (retained >= kMaxTotalBytes) return;
    const size_t available = std::min(kMaxImageBytes, kMaxTotalBytes - retained);
    std::vector<VkBufferImageCopy> copies;
    std::vector<bool> overwritten;
    try {
        for (auto& [id, t] : textures()) {
            if (id == presented || !t.gpu || !t.recovery_write_present || t.desc.window ||
                (t.readback_complete && t.gpu.levels == 1) || !t.recovery_read_present || cold(t) ||
                t.recovery_copy_slot != Texture::kNoRecoverySlot || t.recovery.size >= kMaxImageBytes) continue;
            ++recent;
            const size_t total = size_t(t.gpu.levels) * t.gpu.layers;
            const bool precise = t.recovery_writes.size() == total;
            if (!precise && t.recovery_write_present > quiet_through) continue;
            bool has_quiet = false;
            const auto wanted = [&](uint32_t level, uint32_t layer) {
                const size_t index = subresource_index(t.gpu.layers, level, layer);
                if (t.recovery.size && !t.recovery.payloads[index].empty()) return false;
                if (precise && t.recovery_writes[index] > quiet_through) return false;
                has_quiet = true;
                return true;
            };
            recovery_layout(t, std::min(available, kMaxImageBytes - t.recovery.size), wanted, layout);
            stable += has_quiet;
            if (layout.ranges.empty()) continue;
            ++eligible;
            if (chosen && (chosen->recovery_read_present > t.recovery_read_present ||
                           (chosen->recovery_read_present == t.recovery_read_present && chosen_layout.size <= layout.size))) continue;
            chosen = &t;
            chosen_id = id;
            std::swap(chosen_layout, layout);
        }
        if (stats_on_ && recent)
            qilin::host::note("render: recovery cache at frame %llu: %u recent targets, %u stable, %u eligible, %zu bytes cached",
                              static_cast<unsigned long long>(presents_seen_), recent, stable, eligible, used);
        if (!chosen || over_budget()) return;
        copies = chosen_layout.regions();
        overwritten.resize(size_t(chosen->gpu.levels) * chosen->gpu.layers);
    } catch (const std::bad_alloc&) {
        return;
    }

    PoolBuffer readback;
    if (recovery_spare_.size >= chosen_layout.size) {
        readback = std::exchange(recovery_spare_, {});
    } else {
        const VkResult result = memory_->host_buffer(chosen_layout.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, readback);
        if (result == VK_ERROR_DEVICE_LOST) qilin::host::check(result, "allocating a recovery copy");
        if (result != VK_SUCCESS || !readback.mapped) {
            memory_->destroy(readback);
            return;
        }
    }
    // Keep recent targets and leave existing snapshots alone if staging could not be acquired.
    if (used + chosen_layout.size > kMaxTotalBytes) {
        for (auto& [id, t] : textures()) {
            if (!t.recovery.size || !cold(t)) continue;
            used -= t.recovery.size;
            t.recovery = {};
            if (used + chosen_layout.size <= kMaxTotalBytes) break;
        }
    }
    auto& img = chosen->gpu;
    chosen->recovery_copy_slot = size_t(cur_ - frames_.data());
    cur_->recovery_back = {chosen_id, chosen->made, {img.format, {img.width, img.height, img.depth}, img.levels, img.layers},
                          std::move(chosen_layout.ranges), std::move(overwritten), chosen_layout.size, readback};
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer,
                           uint32_t(copies.size()), copies.data());
}

void Replayer::complete_recovery_copy(Frame& f) {
    auto& saved = f.recovery_back;
    if (!saved.size) return;
    const auto it = textures().find(saved.id);
    if (it != textures().end() && it->second.made == saved.made) {
        Texture& t = it->second;
        t.recovery_copy_slot = Texture::kNoRecoverySlot;
        if (!lost_ && saved.shape.matches(t.gpu)) {
            auto& image = t.recovery;
            try {
                if (image.size && !image.shape.matches(t.gpu)) image = {};
                if (!image.size) {
                    image.payloads.resize(saved.overwritten.size());
                    image.shape = saved.shape;
                }
                const auto* bytes = static_cast<const uint8_t*>(saved.buffer.mapped);
                for (const auto& range : saved.ranges) {
                    const auto& sub = range.planes[0].imageSubresource;
                    const size_t first = subresource_index(saved.shape.layers, sub.mipLevel, sub.baseArrayLayer);
                    for (uint32_t layer = 0; layer < sub.layerCount; ++layer) {
                        const size_t index = first + layer;
                        if (saved.overwritten[index]) continue;
                        auto& payload = image.payloads[index];
                        const size_t replaced = payload.size();
                        if (range.plane_count == 1) {
                            const size_t stride = range.bytes_per_layer[0];
                            const auto* start = bytes + range.planes[0].bufferOffset + layer * stride;
                            payload.assign(start, start + stride);
                        } else {
                            payload.resize(layer_bytes(range));
                            size_t at = 0;
                            for (uint32_t p = 0; p < range.plane_count; ++p) {
                                const size_t stride = range.bytes_per_layer[p];
                                std::memcpy(payload.data() + at, bytes + range.planes[p].bufferOffset + layer * stride, stride);
                                at += stride;
                            }
                        }
                        image.size = image.size - replaced + payload.size();
                    }
                }
            } catch (const std::bad_alloc&) {
                // A later frame can try the remaining subresources again.
            }
        }
    }
    if (!lost_ && saved.buffer.size >= recovery_spare_.size) std::swap(saved.buffer, recovery_spare_);
    memory_->destroy(saved.buffer);
    saved = {};
}

bool Replayer::restore_recovery_image(Texture& t) {
    auto& saved = t.recovery;
    if (!saved.size) return false;
    auto& img = t.gpu;
    if (!saved.shape.matches(img)) {
        saved = {};
        return false;
    }

    RecoveryLayout layout;
    std::vector<VkBufferImageCopy> copies;
    std::vector<VkImageSubresourceRange> missing;
    const auto has_data = [&](uint32_t level, uint32_t layer) {
        return !saved.payloads[subresource_index(img.layers, level, layer)].empty();
    };
    try {
        // Cached payloads have no padding, while uploads align the Vulkan copy offsets.
        recovery_layout(t, saved.size + saved.payloads.size() * 2 * (kCopyAlignment - 1), has_data, layout);
        size_t planned_bytes = 0;
        for (const auto& range : layout.ranges) {
            const auto& sub = range.planes[0].imageSubresource;
            const size_t first = subresource_index(img.layers, sub.mipLevel, sub.baseArrayLayer);
            for (uint32_t layer = 0; layer < sub.layerCount; ++layer) {
                const size_t bytes = saved.payloads[first + layer].size();
                if (bytes != layer_bytes(range)) {
                    saved = {};
                    return false;
                }
                planned_bytes += bytes;
            }
        }
        if (planned_bytes != saved.size) {
            saved = {};
            return false;
        }
        copies = layout.regions();
        for (uint32_t level = 0; level < img.levels; ++level) {
            for (uint32_t layer = 0; layer < img.layers;) {
                if (has_data(level, layer)) {
                    ++layer;
                    continue;
                }
                uint32_t end = layer + 1;
                while (end < img.layers && !has_data(level, end)) ++end;
                missing.push_back({img.aspect, level, 1, layer, end - layer});
                layer = end;
            }
        }
    } catch (const std::bad_alloc&) {
        return false;
    }

    const Slice staging = upload_memory(layout.size, kCopyAlignment);
    for (const auto& range : layout.ranges) {
        const auto& sub = range.planes[0].imageSubresource;
        const size_t first = subresource_index(img.layers, sub.mipLevel, sub.baseArrayLayer);
        for (uint32_t layer = 0; layer < sub.layerCount; ++layer) {
            const auto& bytes = saved.payloads[first + layer];
            size_t at = 0;
            for (uint32_t p = 0; p < range.plane_count; ++p) {
                const size_t stride = range.bytes_per_layer[p];
                std::memcpy(staging.data + range.planes[p].bufferOffset + layer * stride, bytes.data() + at, stride);
                at += stride;
            }
        }
    }
    for (auto& copy : copies) copy.bufferOffset += staging.offset;
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (!missing.empty()) clear_image_ranges(img, missing);
    vkCmdCopyBufferToImage(cur_->cmd, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           uint32_t(copies.size()), copies.data());
    t.dirty = false;
    static int restored = 0;
    note(restored, 12, "restored a GPU-only target after device loss (%ux%ux%u, %zu bytes)",
         img.width, img.height, img.depth, saved.size);
    return true;
}

}  // namespace nx::render::detail
