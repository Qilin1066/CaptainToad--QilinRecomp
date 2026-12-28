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

uint32_t level_mask(uint32_t count) {
    return uint32_t((uint64_t{1} << count) - 1);
}

struct RecoveryLayout {
    struct Payload {
        size_t offset = 0, size = 0;
    };
    std::array<VkBufferImageCopy, 64> regions;  // two aspects, each with up to 32 mip levels
    std::array<Payload, 32> mips;
    uint32_t count = 0, levels = 0;
    size_t size = 0;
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

// Admit whole mips within the limit. An oversized mip can leave room for a smaller one.
// A depth/stencil mip is admitted only when both of its planes fit.
bool recovery_layout(const Texture& t, uint32_t requested, size_t limit, RecoveryLayout& out) {
    const auto& img = t.gpu;
    const auto& format = t.format;
    const auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!img || !img.levels || img.levels > 32 || !img.layers || img.samples != VK_SAMPLE_COUNT_1_BIT ||
        (img.usage & usage) != usage || img.width != t.desc.width || img.height != t.desc.height ||
        img.depth != (t.desc.dim == Dim::D3 ? t.desc.depth : 1)) return false;

    constexpr VkImageAspectFlags depth_stencil = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const bool color = img.aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    if (color ? (img.format != format.vk || format.block_width != 1 || format.block_height != 1 || !format.bytes)
              : (!(img.aspect & depth_stencil) || (img.aspect & ~depth_stencil))) return false;

    out.count = out.levels = 0;
    out.size = 0;
    for (uint32_t remaining = requested & level_mask(img.levels); remaining; remaining &= remaining - 1) {
        const uint32_t level = std::countr_zero(remaining);
        const size_t before = out.size;
        const uint32_t count_before = out.count;
        const VkExtent3D extent{std::max(img.width >> level, 1u), std::max(img.height >> level, 1u),
                                std::max(img.depth >> level, 1u)};
        const auto add_plane = [&](VkImageAspectFlags aspect, uint32_t bytes) {
            const size_t offset = (out.size + kCopyAlignment - 1) / kCopyAlignment * kCopyAlignment;
            if (!bytes || offset >= limit) return false;
            const uint64_t row = uint64_t(extent.width) * bytes;
            if (row > (limit - offset) / extent.height / extent.depth / img.layers) return false;
            auto& copy = out.regions[out.count++];
            copy = {};
            copy.bufferOffset = offset;
            copy.imageSubresource = {aspect, level, 0, img.layers};
            copy.imageExtent = extent;
            out.size = offset + size_t(row * extent.height * extent.depth * img.layers);
            return true;
        };
        const bool fits = color ? add_plane(VK_IMAGE_ASPECT_COLOR_BIT, format.bytes)
                                : (!(img.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ||
                                   add_plane(VK_IMAGE_ASPECT_DEPTH_BIT, depth_bytes(img.format))) &&
                                  (!(img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT) || add_plane(VK_IMAGE_ASPECT_STENCIL_BIT, 1));
        if (!fits) {
            out.size = before;
            out.count = count_before;
            continue;
        }
        const size_t start = size_t(out.regions[count_before].bufferOffset);
        out.mips[level] = {start, out.size - start};
        out.levels |= 1u << level;
    }
    return out.levels != 0;
}
}  // namespace

void Replayer::note_target_write(Texture& t, uint32_t level) {
    const uint32_t bit = 1u << level;
    t.gpu.changed_levels |= bit;
    t.drawn = true;
    if (t.desc.window) return;
    if (t.gpu.levels > 1 && !t.recovery_write_present) {
        try {
            t.recovery_level_writes.resize(t.gpu.levels, t.recovery_write_present);
        } catch (const std::bad_alloc&) {
            // Conservatively treat the whole texture as recently written.
        }
    }
    t.recovery_write_present = presents_seen_ + 1;
    if (level < t.recovery_level_writes.size()) t.recovery_level_writes[level] = t.recovery_write_present;
    if (t.recovery_copy_slot != Texture::kNoRecoverySlot)
        frames_[t.recovery_copy_slot].recovery_back.valid_levels &= ~bit;
    if (t.recovery.valid_levels & bit) {
        t.recovery.valid_levels &= ~bit;
        t.recovery.size -= t.recovery.mips[level].size();
        if (t.recovery.valid_levels) t.recovery.mips[level] = std::vector<uint8_t>{};
        else t.recovery = {};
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
            note_target_write(it->second, pass_write_levels_[slot]);
            if (pass_base_readback_ & (1u << slot)) mark_written(id, it->second);
        }
    }
}

// Snapshot stable missing mips of one recently sampled target per interval.
void Replayer::copy_recovery_target(TextureId presented) {
    if (!presents_seen_ || presents_seen_ % kCopyEvery) return;
    size_t used = 0, reclaimable = 0;
    const uint64_t oldest = presents_seen_ - std::min(presents_seen_, kRecentPresents);
    const auto cold = [oldest](const Texture& t) { return t.recovery_read_present < oldest; };
    RecoveryLayout chosen_layout{};
    RecoveryLayout layout;
    Texture* chosen = nullptr;
    TextureId chosen_id = 0;
    uint32_t recent = 0, stable = 0, eligible = 0;
    for (const Frame& f : frames_) used += f.recovery_back.size;
    for (const auto& [id, t] : textures()) {
        used += t.recovery.size;
        if (cold(t)) reclaimable += t.recovery.size;
    }
    const size_t retained = used - reclaimable;
    if (retained >= kMaxTotalBytes) return;
    const size_t available = std::min(kMaxImageBytes, kMaxTotalBytes - retained);
    for (auto& [id, t] : textures()) {
        if (id == presented || !t.gpu || !t.recovery_write_present || t.desc.window ||
            (t.readback_complete && t.gpu.levels == 1) || !t.recovery_read_present || cold(t) ||
            t.recovery_copy_slot != Texture::kNoRecoverySlot || t.recovery.size >= kMaxImageBytes) continue;
        uint32_t wanted = level_mask(t.gpu.levels) & ~t.recovery.valid_levels;
        if (!wanted) continue;
        ++recent;
        const uint64_t quiet_through = presents_seen_ - std::min(presents_seen_, kQuietPresents);
        if (t.recovery_level_writes.size() == t.gpu.levels) {
            for (uint32_t level = 0; level < t.gpu.levels; ++level)
                if (t.recovery_level_writes[level] > quiet_through) wanted &= ~(1u << level);
        } else if (t.recovery_write_present > quiet_through) {
            wanted = 0;
        }
        if (!wanted) continue;
        ++stable;
        if (!recovery_layout(t, wanted, std::min(available, kMaxImageBytes - t.recovery.size), layout)) continue;
        ++eligible;
        if (chosen && (chosen->recovery_read_present > t.recovery_read_present ||
                       (chosen->recovery_read_present == t.recovery_read_present && chosen_layout.size <= layout.size))) continue;
        chosen = &t;
        chosen_id = id;
        chosen_layout.size = layout.size;
        chosen_layout.levels = layout.levels;
        chosen_layout.count = layout.count;
        std::copy_n(layout.regions.begin(), layout.count, chosen_layout.regions.begin());
    }
    if (stats_on_ && recent)
        qilin::host::note("render: recovery cache at frame %llu: %u recent targets, %u stable, %u eligible, %zu bytes cached",
                          static_cast<unsigned long long>(presents_seen_), recent, stable, eligible, used);
    if (!chosen || over_budget()) return;

    PoolBuffer readback;
    if (recovery_spare_.size >= chosen_layout.size) {
        readback = std::exchange(recovery_spare_, {});
    } else {
        // Recovery is opportunistic. Never wait for room to allocate a readback.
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
            if (!t.recovery.valid_levels || !cold(t)) continue;
            used -= t.recovery.size;
            t.recovery = {};
            if (used + chosen_layout.size <= kMaxTotalBytes) break;
        }
    }
    auto& img = chosen->gpu;
    auto& saved = cur_->recovery_back;
    chosen->recovery_copy_slot = size_t(cur_ - frames_.data());
    saved = {chosen_id, chosen->made, {img.format, {img.width, img.height, img.depth}, img.levels, img.layers},
             chosen_layout.levels, chosen_layout.levels, chosen_layout.size, readback};
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer,
                           chosen_layout.count, chosen_layout.regions.data());
}

void Replayer::complete_recovery_copy(Frame& f) {
    auto& saved = f.recovery_back;
    if (!saved.size) return;
    const auto it = textures().find(saved.id);
    if (it != textures().end() && it->second.made == saved.made) {
        Texture& t = it->second;
        t.recovery_copy_slot = Texture::kNoRecoverySlot;
        RecoveryLayout layout;
        if (!lost_ && saved.valid_levels && saved.shape.matches(t.gpu) &&
            recovery_layout(t, saved.copied_levels, saved.size, layout) &&
            layout.levels == saved.copied_levels && layout.size == saved.size) {
            auto& image = t.recovery;
            try {
                if (image.valid_levels && !image.shape.matches(t.gpu)) image = {};
                if (!image.valid_levels) {
                    image.mips.resize(saved.shape.levels);
                    image.shape = saved.shape;
                }
                const auto* bytes = static_cast<const uint8_t*>(saved.buffer.mapped);
                for (uint32_t remaining = saved.valid_levels; remaining; remaining &= remaining - 1) {
                    const uint32_t level = std::countr_zero(remaining);
                    const auto payload = layout.mips[level];
                    auto& mip = image.mips[level];
                    const size_t replaced = mip.size();
                    mip.assign(bytes + payload.offset, bytes + payload.offset + payload.size);
                    image.size = image.size - replaced + mip.size();
                    image.valid_levels |= 1u << level;
                }
            } catch (const std::bad_alloc&) {
                // A later frame can try the remaining mips again.
            }
        }
    }
    if (!lost_ && saved.buffer.size >= recovery_spare_.size) std::swap(saved.buffer, recovery_spare_);
    memory_->destroy(saved.buffer);
    saved = {};
}

bool Replayer::restore_recovery_image(Texture& t) {
    auto& saved = t.recovery;
    if (!saved.valid_levels) return false;
    auto& img = t.gpu;
    RecoveryLayout layout;
    // Mips captured separately have no padding between their payloads in the cache.
    const size_t upload_limit = kMaxImageBytes + 32 * (kCopyAlignment - 1);
    if (!saved.shape.matches(img) || !recovery_layout(t, saved.valid_levels, upload_limit, layout) ||
        layout.levels != saved.valid_levels) {
        saved = {};
        return false;
    }
    for (uint32_t remaining = saved.valid_levels; remaining; remaining &= remaining - 1) {
        const uint32_t level = std::countr_zero(remaining);
        if (layout.mips[level].size != saved.mips[level].size()) {
            saved = {};
            return false;
        }
    }
    const Slice staging = upload_memory(layout.size, kCopyAlignment);
    for (uint32_t remaining = saved.valid_levels; remaining; remaining &= remaining - 1) {
        const uint32_t level = std::countr_zero(remaining);
        const auto payload = layout.mips[level];
        std::memcpy(staging.data + payload.offset, saved.mips[level].data(), payload.size);
    }
    for (uint32_t i = 0; i < layout.count; ++i) layout.regions[i].bufferOffset += staging.offset;
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // Clearing the missing mips and uploading the saved mips touch disjoint
    // subresources, so both writes can use this transition.
    uint32_t missing = level_mask(img.levels) & ~saved.valid_levels;
    if (missing) {
        std::array<VkImageSubresourceRange, 32> ranges;
        uint32_t count = 0;
        for (; missing; missing &= missing - 1)
            ranges[count++] = {img.aspect, uint32_t(std::countr_zero(missing)), 1, 0, img.layers};
        clear_image_ranges(img, {ranges.data(), count});
    }
    vkCmdCopyBufferToImage(cur_->cmd, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           layout.count, layout.regions.data());
    t.dirty = false;
    static int restored = 0;
    note(restored, 12, "restored a GPU-only target after device loss (%ux%ux%u, %zu bytes)",
         img.width, img.height, img.depth, saved.size);
    return true;
}

}  // namespace nx::render::detail
