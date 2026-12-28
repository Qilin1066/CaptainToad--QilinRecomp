// The renderer's device memory in blocks (memory_pool.hpp).
#include "memory_pool.hpp"

#include <algorithm>
#include <bit>
#include <iterator>
#include <new>
#include <utility>

#include <qilin/rt/long_frame.hpp>

namespace nx::render::detail {

namespace {

template <class T>
T vk(VkStructureType type) {
    T v{};
    v.sType = type;
    return v;
}

constexpr VkMemoryPropertyFlags kVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

}  // namespace

// ---- one block's space ------------------------------------------------------------------------------------------

std::optional<VkDeviceSize> BlockSpace::take(VkDeviceSize size, VkDeviceSize align) {
    if (!size) return std::nullopt;
    align = std::max<VkDeviceSize>(align, 1);
    if (!std::has_single_bit(align)) return std::nullopt;
    for (auto it = free_.begin(); it != free_.end(); ++it) {
        const VkDeviceSize start = it->first, available = it->second;
        const VkDeviceSize padding = (VkDeviceSize{0} - start) & (align - 1);
        if (padding > available || available - padding < size) continue;
        const VkDeviceSize at = start + padding;
        const VkDeviceSize tail_start = at + size;
        const VkDeviceSize tail_size = available - padding - size;
        if (padding) {
            if (tail_size) free_.emplace_hint(std::next(it), tail_start, tail_size);
            it->second = padding;
        } else if (tail_size) {
            const auto hint = std::next(it);
            auto tail = free_.extract(it);
            tail.key() = tail_start;
            tail.mapped() = tail_size;
            free_.insert(hint, std::move(tail));
        } else {
            free_.erase(it);
        }
        used_ += size;
        return at;
    }
    return std::nullopt;
}

bool BlockSpace::give(VkDeviceSize offset, VkDeviceSize size) {
    if (!size || size > used_ || offset > size_ || size > size_ - offset) return false;
    auto next = free_.lower_bound(offset);
    auto prev = next == free_.begin() ? free_.end() : std::prev(next);
    const VkDeviceSize end = offset + size;
    const VkDeviceSize prev_end = prev == free_.end() ? 0 : prev->first + prev->second;
    if (next != free_.end() && next->first < end) return false;
    if (prev_end > offset) return false;

    const bool joins_next = next != free_.end() && next->first == end;
    if (prev != free_.end() && prev_end == offset) {
        prev->second += size;
        if (joins_next) {
            prev->second += next->second;
            free_.erase(next);
        }
    } else if (joins_next) {
        const auto hint = std::next(next);
        auto joined = free_.extract(next);
        joined.key() = offset;
        joined.mapped() += size;
        free_.insert(hint, std::move(joined));
    } else {
        free_.emplace_hint(next, offset, size);
    }
    used_ -= size;
    return true;
}

VkDeviceSize BlockSpace::largest_free() const {
    VkDeviceSize best = 0;
    for (const auto& [offset, size] : free_) best = std::max(best, size);
    return best;
}

// ---- the pool ---------------------------------------------------------------------------------------------------

MemoryPool::MemoryPool(const qilin::host::Gpu& gpu, VkDeviceSize block_size) : gpu_(gpu), block_size_(block_size) {}

MemoryPool::~MemoryPool() {
    for (const auto& b : blocks_)
        if (b) vkFreeMemory(gpu_.device, b->memory, nullptr);
}

bool MemoryPool::host_visible(uint32_t type) const {
    return type < gpu_.memory.memoryTypeCount &&
           (gpu_.memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
}

VkDeviceSize MemoryPool::block_size_for(uint32_t type) const {
    if (type >= gpu_.memory.memoryTypeCount) return block_size_;
    const VkDeviceSize heap = gpu_.memory.memoryHeaps[gpu_.memory.memoryTypes[type].heapIndex].size;
    return std::max<VkDeviceSize>(std::min(block_size_, heap / 8), 1);
}

// The first of its type and kind an eighth of a whole block, each further one twice the one before: some kinds never
// hold more than a few megabytes (what the CPU reads back, the buffers kept on the card).
VkDeviceSize MemoryPool::next_block(uint32_t type, bool linear, VkDeviceSize size) const {
    VkDeviceSize block = block_size_for(type);
    const auto alike = std::ranges::count_if(blocks_, [&](const auto& b) { return b && b->type == type && b->linear == linear; });
    for (auto k = alike; k < 3 && block / 2 >= block_size_ / 8 && size <= block / 4; ++k) block /= 2;
    return block;
}

MemoryPool::ImageReservation MemoryPool::reserve_images(VkDeviceSize bytes, VkDeviceSize least_heap) {
    ImageReservation result;
    for (; result.blocks < 2; ++result.blocks) try {
        uint32_t type;
        VkDeviceSize size;
        {
            const std::lock_guard lock(mutex_);
            type = image_type_;
            if (type == UINT32_MAX || gpu_.memory.memoryHeaps[gpu_.memory.memoryTypes[type].heapIndex].size < least_heap) break;
            VkDeviceSize room = 0;
            for (const auto& b : blocks_)
                if (b && b->type == type && !b->linear) room += b->space.size() - b->space.used();
            if (room >= bytes) break;
            size = next_block(type, false, 0);
            blocks_.reserve(blocks_.size() + 1);
        }
        // (The driver takes several ms: without the lock, or a picture would wait for a block it may not need.)
        auto block = std::make_unique<Block>(type, false, size);
        void* mapped = nullptr;
        const VkResult allocated = raw_allocate(size, type, VK_NULL_HANDLE, VK_NULL_HANDLE, block->memory, mapped);
        if (allocated != VK_SUCCESS) {
            result.device_lost = allocated == VK_ERROR_DEVICE_LOST;
            break;
        }
        block->mapped = static_cast<uint8_t*>(mapped);
        const VkDeviceMemory memory = block->memory;
        const std::lock_guard lock(mutex_);
        try {
            const auto slot = std::find(blocks_.begin(), blocks_.end(), nullptr);
            if (slot != blocks_.end()) *slot = std::move(block);
            else blocks_.push_back(std::move(block));
        } catch (const std::bad_alloc&) {
            vkFreeMemory(gpu_.device, memory, nullptr);
            break;
        }
        hold(size);
    } catch (const std::bad_alloc&) {
        break;
    }
    return result;
}

void MemoryPool::drop_empty() {
    const std::lock_guard lock(mutex_);
    for (auto& b : blocks_)
        if (b && b->space.empty() && std::ranges::count_if(blocks_, [&](const auto& o) { return o && o->type == b->type && o->linear == b->linear; }) > 1) {
            vkFreeMemory(gpu_.device, b->memory, nullptr);
            held_ -= b->space.size();
            b.reset();
        }
}

VkResult MemoryPool::raw_allocate(VkDeviceSize size, uint32_t type, VkImage image, VkBuffer buffer,
                                  VkDeviceMemory& memory, void*& mapped) {
    auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.allocationSize = size;
    mai.memoryTypeIndex = type;
    auto ded = vk<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
    ded.image = image, ded.buffer = buffer;
    if (image || buffer) mai.pNext = &ded;
    memory = VK_NULL_HANDLE, mapped = nullptr;
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::driver, "(graphics memory)");
    VkResult r = vkAllocateMemory(gpu_.device, &mai, nullptr, &memory);
    if (r != VK_SUCCESS) return memory = VK_NULL_HANDLE, r;
    if (host_visible(type)) {
        r = vkMapMemory(gpu_.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        if (r != VK_SUCCESS) {
            vkFreeMemory(gpu_.device, memory, nullptr);
            memory = VK_NULL_HANDLE, mapped = nullptr;
        }
    }
    return r;
}

VkResult MemoryPool::allocate(const VkMemoryRequirements& req, uint32_t type, bool linear, bool dedicated,
                              VkImage image, VkBuffer buffer, Allocation& out) try {
    out = {};
    if (!req.size || (req.alignment && !std::has_single_bit(req.alignment)) || type >= gpu_.memory.memoryTypeCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    std::lock_guard lock(mutex_);
    const VkDeviceSize whole_block = block_size_for(type);
    auto own = [&]() {
        void* mapped = nullptr;
        const VkResult r = raw_allocate(req.size, type, dedicated ? image : VK_NULL_HANDLE,
                                        dedicated ? buffer : VK_NULL_HANDLE, out.memory, mapped);
        if (r != VK_SUCCESS) return r;
        out.size = req.size, out.mapped = mapped, out.type = type, out.block = Allocation::kDedicated;
        ++dedicated_, dedicated_bytes_ += req.size;
        hold(req.size);
        return VK_SUCCESS;
    };
    if (dedicated || req.size > whole_block / 2) return own();

    auto place = [&](uint32_t index) {
        Block& b = *blocks_[index];
        const std::optional<VkDeviceSize> at = b.space.take(req.size, req.alignment);
        if (!at) return false;
        ++b.allocations;
        out.memory = b.memory, out.offset = *at, out.size = req.size, out.type = type, out.block = index;
        out.mapped = b.mapped ? b.mapped + *at : nullptr;
        return true;
    };
    for (uint32_t k = 0; k < blocks_.size(); ++k)
        if (blocks_[k] && blocks_[k]->type == type && blocks_[k]->linear == linear && place(k)) return VK_SUCCESS;

    const VkDeviceSize block_size = next_block(type, linear, req.size);

    // Allocate bookkeeping first so a host allocation failure cannot leak device memory.
    auto block = std::make_unique<Block>(type, linear, block_size);
    auto slot = std::find(blocks_.begin(), blocks_.end(), nullptr);
    if (slot == blocks_.end()) slot = blocks_.insert(slot, nullptr);
    void* mapped = nullptr;
    const VkResult r = raw_allocate(block_size, type, VK_NULL_HANDLE, VK_NULL_HANDLE, block->memory, mapped);
    if (r == VK_ERROR_DEVICE_LOST) return r;  // the caller must recreate the device
    if (r != VK_SUCCESS)
        return own();  // no room for a whole block: just this one, if that
    hold(block_size);
    block->mapped = static_cast<uint8_t*>(mapped);
    *slot = std::move(block);
    // A fresh block starts at zero, so the first placement never splits an alignment prefix.
    place(uint32_t(slot - blocks_.begin()));
    return VK_SUCCESS;
} catch (const std::bad_alloc&) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void MemoryPool::free(Allocation& a) {
    if (!a) return;
    std::lock_guard lock(mutex_);
    if (a.block == Allocation::kDedicated) {
        vkFreeMemory(gpu_.device, a.memory, nullptr);
        --dedicated_, dedicated_bytes_ -= a.size, held_ -= a.size;
    } else if (a.block < blocks_.size() && blocks_[a.block] && blocks_[a.block]->memory == a.memory) {
        Block& b = *blocks_[a.block];
        if (b.space.give(a.offset, a.size)) --b.allocations;
        if (b.space.empty()) {  // freed unless it's the only one of its type and kind
            const bool another = std::any_of(blocks_.begin(), blocks_.end(), [&](const auto& o) {
                return o && o.get() != &b && o->type == b.type && o->linear == b.linear;
            });
            if (another) {
                vkFreeMemory(gpu_.device, b.memory, nullptr);
                held_ -= b.space.size();
                blocks_[a.block].reset();
            }
        }
    }
    a = {};
}

VkResult MemoryPool::bind_image(VkImage image, VkImageUsageFlags usage, Allocation& out, bool anywhere) {
    auto info = vk<VkImageMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
    info.image = image;
    auto ded = vk<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    auto req = vk<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    req.pNext = &ded;
    vkGetImageMemoryRequirements2(gpu_.device, &info, &req);
    const uint32_t type = gpu_.memory_type(req.memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const bool drawn_into = usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    const bool dedicated = drawn_into || ded.prefersDedicatedAllocation || ded.requiresDedicatedAllocation;
    VkResult r = allocate(req.memoryRequirements, type, false, dedicated, image, VK_NULL_HANDLE, out);
    // The other types it may be in, in other heaps: its own is full.
    for (uint32_t other = 0; anywhere && qilin::host::out_of_memory(r) && other < gpu_.memory.memoryTypeCount; ++other)
        if ((req.memoryRequirements.memoryTypeBits >> other & 1) && gpu_.memory.memoryTypes[other].heapIndex != gpu_.memory.memoryTypes[type].heapIndex)
            r = allocate(req.memoryRequirements, other, false, dedicated, image, VK_NULL_HANDLE, out);
    if (r != VK_SUCCESS) return r;
    if (out.block != Allocation::kDedicated) {
        const std::lock_guard lock(mutex_);
        image_type_ = out.type;
    }
    r = vkBindImageMemory(gpu_.device, image, out.memory, out.offset);
    if (r != VK_SUCCESS) free(out);
    return r;
}

VkResult MemoryPool::host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readable, PoolBuffer& out) {
    return make_buffer(size, usage, readable ? Kind::readable : Kind::host, out);
}

uint32_t MemoryPool::card_type(uint32_t bits) const {
    constexpr VkMemoryPropertyFlags kOwn = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    // (Not cached by the card: AMD's types for debugging, slow to draw from.)
    constexpr VkMemoryPropertyFlags kSlow =
        VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    const VkPhysicalDeviceMemoryProperties& have = gpu_.memory;
    bool plain = true;  // the first type host_buffer could take
    for (uint32_t i = 0; i < have.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = have.memoryTypes[i].propertyFlags;
        if (!(bits & (1u << i)) || (flags & kVisible) != kVisible) continue;
        if ((flags & kOwn) && !(flags & kSlow)) return plain ? UINT32_MAX : i;
        plain = false;
    }
    return UINT32_MAX;
}

VkResult MemoryPool::card_buffer(VkDeviceSize size, VkBufferUsageFlags usage, PoolBuffer& out) {
    return make_buffer(size, usage, Kind::card, out);
}

VkResult MemoryPool::device_buffer(VkDeviceSize size, VkBufferUsageFlags usage, PoolBuffer& out) {
    return make_buffer(size, usage, Kind::device, out);
}

VkResult MemoryPool::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Kind kind, PoolBuffer& out) {
    out = {};
    auto bci = vk<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bci.size = size;
    bci.usage = usage;
    VkResult r = vkCreateBuffer(gpu_.device, &bci, nullptr, &out.buffer);
    if (r != VK_SUCCESS) return out.buffer = VK_NULL_HANDLE, r;
    auto info = vk<VkBufferMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2);
    info.buffer = out.buffer;
    auto ded = vk<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    auto req = vk<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    req.pNext = &ded;
    vkGetBufferMemoryRequirements2(gpu_.device, &info, &req);
    const uint32_t bits = req.memoryRequirements.memoryTypeBits;
    uint32_t type = UINT32_MAX;
    if (kind == Kind::readable)  // (the first such type: Vulkan lists the faster ones first)
        for (uint32_t i = 0; i < gpu_.memory.memoryTypeCount && type == UINT32_MAX; ++i)
            if ((bits & (1u << i)) && (gpu_.memory.memoryTypes[i].propertyFlags &
                                       (kVisible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                                          (kVisible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
                type = i;
    if (kind == Kind::card && (type = card_type(bits)) == UINT32_MAX) {
        vkDestroyBuffer(gpu_.device, out.buffer, nullptr);
        out = {};
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (type == UINT32_MAX) type = gpu_.memory_type(bits, kind == Kind::device ? VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) : kVisible);
    const bool dedicated = ded.prefersDedicatedAllocation || ded.requiresDedicatedAllocation;
    r = allocate(req.memoryRequirements, type, true, dedicated, VK_NULL_HANDLE, out.buffer, out.memory);
    if (r == VK_SUCCESS) {
        r = vkBindBufferMemory(gpu_.device, out.buffer, out.memory.memory, out.memory.offset);
        if (r != VK_SUCCESS) free(out.memory);
    }
    if (r != VK_SUCCESS) {
        vkDestroyBuffer(gpu_.device, out.buffer, nullptr);
        out = {};
        return r;
    }
    out.size = size;
    out.mapped = out.memory.mapped;
    return VK_SUCCESS;
}

void MemoryPool::destroy(PoolBuffer& b) {
    if (b.buffer) vkDestroyBuffer(gpu_.device, b.buffer, nullptr);
    free(b.memory);
    b = {};
}

MemoryPool::Counts MemoryPool::counts() const {
    std::lock_guard lock(mutex_);
    Counts c;
    c.dedicated = dedicated_, c.dedicated_bytes = dedicated_bytes_, c.allocations = dedicated_, c.most_bytes = most_;
    for (const auto& b : blocks_)
        if (b) {
            ++c.blocks;
            c.block_bytes += b->space.size(), c.used_bytes += b->space.used();
            c.allocations += b->allocations;
        }
    return c;
}

}  // namespace nx::render::detail
