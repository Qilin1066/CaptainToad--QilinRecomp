// The buffers kept on the graphics card (kept_buffers.hpp).
#include <algorithm>
#include <cstring>

#include "qilin/rt/page_watch.hpp"
#include "replayer.hpp"

namespace nx::render::detail {

namespace {
// Smaller ones share their pages with too much else, and are copied in no time.
constexpr uint64_t kLeast = 4096;
constexpr uint64_t kWatchedFor = 4;         // presents without a write
constexpr uint64_t kLivelyFor = 1200;       // presents
constexpr uint64_t kUnusedFor = 600;        // presents
constexpr VkDeviceSize kAtOnce = VkDeviceSize{8} << 20;  // to the card in one command buffer
constexpr VkDeviceSize kMost = VkDeviceSize{128} << 20;
constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT;

bool unchanged(const uint8_t* memory, KeptBuffer& k) {
    const uint64_t writes = qilin::rt::page_watch_writes();  // (before the look: one that comes meanwhile is looked for again)
    if (writes == k.seen) return true;
    if (!qilin::rt::page_watch_same(memory, k.size, k.stamp)) return false;
    k.seen = writes;
    return true;
}
}  // namespace

void Replayer::keep_buffers(const void* from, const void* to) {
    if (from != to && !qilin::rt::page_watch_start()) return;
    forget_kept();
    kept_.from = reinterpret_cast<uintptr_t>(from), kept_.to = reinterpret_cast<uintptr_t>(to);
}

void Replayer::drop_kept(KeptBuffer& k) {
    if (!k.buffer.buffer) return;
    kept_.bytes -= k.buffer.size;
    --kept_.count;
    if (cur_) cur_->retired_buffers.push_back(k.buffer);
    else memory_->destroy(k.buffer);
    k.buffer = {};
}

// The guest's bytes as the card has them, or an empty slice: they are to be copied this time.
Slice Replayer::kept_copy(const uint8_t* memory, uint64_t size) {
    using State = KeptBuffer::State;
    const auto at = reinterpret_cast<uintptr_t>(memory);
    if (size < kLeast || at < kept_.from || at >= kept_.to || size > kept_.to - at) return {};
    KeptBuffer& k = kept_.buffers[memory];
    const uint64_t now = presents_seen_;
    k.used = now;
    if (k.size < size) {
        drop_kept(k);
        k = {};
        k.size = size, k.used = now;
    }
    if (k.state == State::lively) {
        if (now < k.since) return {};
        k.state = State::fresh, k.writes = 0;
    }
    if (k.state != State::fresh && !unchanged(memory, k)) {
        drop_kept(k);
        // (Its other pages open one after another as they are written, a few at a time.)
        k.state = ++k.writes > 2 ? State::lively : State::fresh;
        k.since = now + kLivelyFor;
        return {};
    }
    switch (k.state) {
        case State::fresh:
            k.seen = qilin::rt::page_watch_writes();
            k.stamp = qilin::rt::page_watch(memory, k.size);
            k.state = k.stamp ? State::watched : State::lively;
            k.since = k.stamp ? now : now + 60;  // (being read from a file just now, say)
            return {};
        case State::watched:
            if (now - k.since < kWatchedFor) return {};
            k.state = State::queued;
            kept_.queued.push_back(memory);
            return {};
        case State::kept: return {k.buffer.buffer, 0, size, nullptr, memory};
        default: return {};
    }
}

// At a command buffer's start, before anything that draws: what stood still goes to the card.
void Replayer::keep_queued() {
    using State = KeptBuffer::State;
    if (kept_.from == kept_.to) return;
    if (presents_seen_ >= kept_.swept + kUnusedFor / 2) {
        kept_.swept = presents_seen_;
        std::erase_if(kept_.buffers, [&](auto& entry) {
            if (entry.second.used + kUnusedFor >= presents_seen_) return false;
            drop_kept(entry.second);
            return true;
        });
    }
    if (kept_.queued.empty()) return;
    VkDeviceSize copied = 0;
    size_t done = 0;
    for (; done < kept_.queued.size() && copied < kAtOnce; ++done) {
        const uint8_t* const memory = kept_.queued[done];
        const auto it = kept_.buffers.find(memory);
        if (it == kept_.buffers.end() || it->second.state != State::queued) continue;
        KeptBuffer& k = it->second;
        if (!unchanged(memory, k)) continue;  // (its next use sees that too)
        // Whole 16-byte units, as upload_memory's: a descriptor's range is rounded up to them (range_of) and has to stay
        // within the buffer.
        const VkDeviceSize whole = (k.size + 15) / 16 * 16;
        if (kept_.bytes + whole > kMost || memory_->device_buffer(whole, kUsage, k.buffer) != VK_SUCCESS) {
            k.buffer = {};
            k.state = State::lively, k.since = presents_seen_ + kLivelyFor;
            continue;
        }
        kept_.bytes += k.buffer.size;
        ++kept_.count;
        const Slice from = upload_memory(whole, 16);
        std::memcpy(from.data, memory, k.size);
        std::memset(from.data + k.size, 0, whole - k.size);
        const VkBufferCopy region{from.offset, 0, whole};
        vkCmdCopyBuffer(cur_->cmd, from.buffer, k.buffer.buffer, 1, &region);
        copied += whole;
        k.state = State::kept;  // (written while it was copied: its next use sees that)
    }
    kept_.queued.erase(kept_.queued.begin(), kept_.queued.begin() + std::ptrdiff_t(done));
    if (!copied) return;
    auto barrier = vk<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT |
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
                            VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    auto dependency = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cur_->cmd, &dependency);
}

// All of them; the guest's pages can be written to without a fault again.
void Replayer::forget_kept() {
    for (auto& [memory, k] : kept_.buffers) {
        drop_kept(k);
        if (k.stamp) qilin::rt::page_watch_open(memory, k.size);
    }
    kept_.buffers.clear();
    kept_.queued.clear();
}

}  // namespace nx::render::detail
