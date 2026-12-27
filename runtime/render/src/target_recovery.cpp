#include "replayer.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace nx::render::detail {

namespace {
constexpr uint64_t kCopyEvery = 30;
constexpr uint64_t kQuietPresents = 24;
constexpr uint64_t kRecentPresents = 120;
constexpr size_t kMaxImageBytes = size_t{4} << 20;
constexpr size_t kMaxTotalBytes = size_t{16} << 20;

VkBufferImageCopy whole_image(const GpuImage& img) {
    VkBufferImageCopy copy{};
    copy.imageSubresource = {img.aspect, 0, 0, 1};
    copy.imageExtent = {img.width, img.height, img.depth};
    return copy;
}
}  // namespace

void Replayer::note_target_write(Texture& t) {
    t.drawn = true;
    t.recovery_write = recorded_;
    t.recovery_write_present = presents_seen_ + 1;
    if (!t.recovery.bytes.empty()) t.recovery = {};
}

// Snapshot one recently sampled, stable target per interval. Frames can keep rendering while its copy is in flight.
void Replayer::copy_recovery_target(TextureId presented) {
    if (!presents_seen_ || presents_seen_ % kCopyEvery) return;
    size_t used = 0, chosen_bytes = 0;
    Texture* chosen = nullptr;
    TextureId chosen_id = 0;
    for (const Frame& f : frames_) used += f.recovery_back.size;
    for (const auto& item : textures()) used += item.second.recovery.bytes.size();
    if (used >= kMaxTotalBytes) return;
    const size_t available = std::min(kMaxImageBytes, kMaxTotalBytes - used);
    for (auto& [id, t] : textures()) {
        const auto& img = t.gpu;
        const auto& d = t.desc;
        const auto& f = t.format;
        if (id == presented || !t.drawn || !t.recovery.bytes.empty() || t.readback_complete || d.window || !img ||
            !t.recovery_read_present || t.recovery_read_present + kRecentPresents < presents_seen_ ||
            t.recovery_write_present + kQuietPresents > presents_seen_ || img.levels != 1 || img.layers != 1 ||
            img.samples != VK_SAMPLE_COUNT_1_BIT || img.format != f.vk || f.block_width != 1 || f.block_height != 1 ||
            (img.aspect != VK_IMAGE_ASPECT_COLOR_BIT && img.aspect != VK_IMAGE_ASPECT_DEPTH_BIT) ||
            (img.usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) !=
                (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
            img.width != d.width || img.height != d.height || img.depth != (d.dim == Dim::D3 ? d.depth : 1)) continue;
        const uint64_t row = uint64_t(img.width) * f.bytes;
        if (!row || row > available / img.height / img.depth) continue;
        const size_t bytes = size_t(row * img.height * img.depth);
        if (chosen && (chosen->recovery_read_present > t.recovery_read_present ||
                       (chosen->recovery_read_present == t.recovery_read_present && chosen_bytes <= bytes))) continue;
        bool copying = false;
        for (const Frame& frame : frames_)
            copying |= frame.recovery_back.size && frame.recovery_back.id == id && frame.recovery_back.made == t.made;
        if (copying) continue;
        chosen = &t;
        chosen_id = id;
        chosen_bytes = bytes;
    }
    if (!chosen || over_budget()) return;

    PoolBuffer readback;
    // Recovery is opportunistic. A failed staging allocation should never stall a frame to free graphics memory.
    const VkResult result = memory_->host_buffer(chosen_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, readback);
    if (result == VK_ERROR_DEVICE_LOST) qilin::host::check(result, "allocating a recovery copy");
    if (result != VK_SUCCESS || !readback.mapped) {
        memory_->destroy(readback);
        return;
    }
    auto& img = chosen->gpu;
    const auto copy = whole_image(img);
    auto& saved = cur_->recovery_back;
    saved = {chosen_id, chosen->made, chosen->recovery_write, img.format, copy.imageExtent, chosen_bytes, readback};
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
}

void Replayer::complete_recovery_copy(Frame& f) {
    auto& saved = f.recovery_back;
    if (!saved.size) return;
    if (!lost_) {
        const auto it = textures().find(saved.id);
        if (it != textures().end() && it->second.made == saved.made && it->second.recovery_write == saved.write) {
            try {
                const auto* bytes = static_cast<const uint8_t*>(saved.buffer.mapped);
                it->second.recovery = {saved.format, saved.extent, std::vector<uint8_t>(bytes, bytes + saved.size)};
            } catch (const std::bad_alloc&) {
                // A later frame can try again.
            }
        }
    }
    memory_->destroy(saved.buffer);
    saved = {};
}

bool Replayer::restore_recovery_image(Texture& t) {
    auto& saved = t.recovery;
    if (saved.bytes.empty()) return false;
    auto& img = t.gpu;
    if (saved.format != img.format || saved.extent.width != img.width || saved.extent.height != img.height ||
        saved.extent.depth != img.depth || img.levels != 1 || img.layers != 1 || img.samples != VK_SAMPLE_COUNT_1_BIT ||
        !(img.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        saved = {};
        return false;
    }

    const Slice staging = upload_memory(saved.bytes.size(), 192);
    std::memcpy(staging.data, saved.bytes.data(), saved.bytes.size());
    auto copy = whole_image(img);
    copy.bufferOffset = staging.offset;
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cur_->cmd, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    t.dirty = false;
    static int restored = 0;
    note(restored, 12, "restored a GPU-only target after device loss (%ux%ux%u, %zu bytes)",
         img.width, img.height, img.depth, saved.bytes.size());
    return true;
}

}  // namespace nx::render::detail
