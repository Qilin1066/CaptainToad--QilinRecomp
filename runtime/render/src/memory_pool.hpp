#pragma once
// The renderer's device memory: images and buffers placed in large blocks instead of one vkAllocateMemory each
// (drivers allow as few as 4096 allocations in all, VkPhysicalDeviceLimits::maxMemoryAllocationCount).
//
// - Blocks of one memory type and one kind: buffers (linear) and optimal-tiling images never share a block, so
//   bufferImageGranularity never applies between neighbours; within a block only each resource's own alignment does.
// - An allocation over half a block, or one the driver requires or would rather have on its own
//   (VkMemoryDedicatedRequirements), gets memory of its own, made with VkMemoryDedicatedAllocateInfo.
// - So does an image that is drawn into (an attachment): with NVIDIA's 581.80 on a GTX 1080 Ti, one bound into a block
//   already in use, just after buffers were allocated, lost all that was drawn into it for as long as it lived. One
//   that is uploaded, or written by compute shaders, doesn't.
// - A type and kind's first blocks are smaller (an eighth of the whole size, a quarter, a half), where what is asked for is
//   no more than half of one.
// - Host-visible blocks are mapped once, whole; an allocation's `mapped` points at its own bytes.
// - A block left empty is freed, unless it is the only one of its type and kind (kept for the next allocation, so a
//   texture made and destroyed every frame doesn't make and free a block every frame).
// Any thread (one lock).
//
// BlockSpace is the placement within one block, without Vulkan (for the tests).
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "qilin/host/vulkan.hpp"

namespace nx::render::detail {

// Free ranges of one block: first fit, an alignment's padding left free, neighbours merged when given back.
class BlockSpace {
public:
    explicit BlockSpace(VkDeviceSize size) : size_(size) {
        if (size) free_.emplace(0, size);
    }
    // The offset of `size` bytes (more than 0) at a multiple of `align` (a power of two), or none.
    std::optional<VkDeviceSize> take(VkDeviceSize size, VkDeviceSize align);
    bool give(VkDeviceSize offset, VkDeviceSize size);  // returns false for a range outside the block or already free
    VkDeviceSize size() const { return size_; }
    VkDeviceSize used() const { return used_; }
    bool empty() const { return used_ == 0; }
    size_t free_ranges() const { return free_.size(); }
    VkDeviceSize largest_free() const;

private:
    VkDeviceSize size_, used_ = 0;
    std::map<VkDeviceSize, VkDeviceSize> free_;  // offset -> size
};

// Memory for one image or buffer: a piece of a block, or memory of its own (block == kDedicated).
struct Allocation {
    static constexpr uint32_t kDedicated = UINT32_MAX;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    void* mapped = nullptr;  // host-visible memory: this allocation's bytes
    uint32_t type = 0;       // memory type index
    uint32_t block = kDedicated;
    explicit operator bool() const { return memory != VK_NULL_HANDLE; }
};

// A buffer with its memory bound (MemoryPool::host_buffer).
struct PoolBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* mapped = nullptr;
    Allocation memory;
    explicit operator bool() const { return buffer != VK_NULL_HANDLE; }
};

class MemoryPool {
public:
    static constexpr VkDeviceSize kBlockSize = VkDeviceSize{64} << 20;
    // `block_size`: the most a block holds (an eighth of its heap at most, where the heap is small).
    explicit MemoryPool(const qilin::host::Gpu& gpu, VkDeviceSize block_size = kBlockSize);
    ~MemoryPool();  // frees every block (and so whatever is still allocated from them)
    MemoryPool(const MemoryPool&) = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;

    // Device-local memory for an optimal-tiling image made with `usage`, bound to it: its own where it is drawn into.
    // Not VK_SUCCESS: none to be had (left unbound).
    // `anywhere`: in the computer's memory rather than nowhere, where the device allows it.
    VkResult bind_image(VkImage image, VkImageUsageFlags usage, Allocation& out, bool anywhere = false);
    // A buffer, host-visible and coherent (host-cached too where `readable` and the device has such memory: for what
    // the CPU reads back), mapped. Not VK_SUCCESS: none made.
    VkResult host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readable, PoolBuffer& out);
    // The memory type of `bits` that is the card's own and yet written by the CPU, if the device has one apart from what
    // host_buffer takes (UINT32_MAX: none, or that one is the card's already).
    uint32_t card_type(uint32_t bits = ~0u) const;
    // A buffer in such memory, mapped, for what the CPU only writes, whole lines of it best (write_lines). Not
    // VK_SUCCESS: none made; host_buffer's does as well, read across the bus.
    VkResult card_buffer(VkDeviceSize size, VkBufferUsageFlags usage, PoolBuffer& out);
    // A buffer in the card's own memory (mapped only where that is the host's too).
    VkResult device_buffer(VkDeviceSize size, VkBufferUsageFlags usage, PoolBuffer& out);
    void destroy(PoolBuffer& b);  // the buffer and its memory (the GPU done with it)

    // The lower level: memory for `req` in memory type `type`. `dedicated`: memory of its own whatever the size
    // (made for `image` or `buffer` where one is given). Not VK_SUCCESS: none.
    VkResult allocate(const VkMemoryRequirements& req, uint32_t type, bool linear, bool dedicated, VkImage image,
                      VkBuffer buffer, Allocation& out);
    void free(Allocation& a);  // and a is cleared

    // Blocks made ahead until images of `bytes` in all find room, two at most at a time; how many were made. (Of the memory
    // type images were last put in: none before the first. Not on a card, or a phone, of little memory.)
    static constexpr VkDeviceSize kReserveHeap = VkDeviceSize{3} << 30;
    struct ImageReservation {
        uint64_t blocks = 0;
        bool device_lost = false;
    };
    ImageReservation reserve_images(VkDeviceSize bytes, VkDeviceSize least_heap = kReserveHeap);
    void drop_empty();  // empty blocks, but for the one of its type and kind

    struct Counts {
        uint64_t blocks = 0, dedicated = 0, allocations = 0;  // blocks + dedicated: the vkAllocateMemory's held now
        VkDeviceSize block_bytes = 0, used_bytes = 0, dedicated_bytes = 0;
        VkDeviceSize most_bytes = 0;  // of blocks and dedicated ones together, at any one time
    };
    Counts counts() const;
    VkDeviceSize block_size_for(uint32_t type) const;

private:
    struct Block {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t type = 0;
        bool linear = false;
        uint8_t* mapped = nullptr;
        BlockSpace space;
        uint64_t allocations = 0;
        Block(uint32_t t, bool l, VkDeviceSize size) : type(t), linear(l), space(size) {}
    };
    enum class Kind { host, readable, card, device };
    VkResult make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Kind kind, PoolBuffer& out);
    VkResult raw_allocate(VkDeviceSize size, uint32_t type, VkImage image, VkBuffer buffer, VkDeviceMemory& memory,
                          void*& mapped);
    bool host_visible(uint32_t type) const;

    const qilin::host::Gpu& gpu_;
    VkDeviceSize block_size_;
    mutable std::mutex mutex_;
    VkDeviceSize next_block(uint32_t type, bool linear, VkDeviceSize size) const;  // (locked)
    std::vector<std::unique_ptr<Block>> blocks_;  // null: a freed block's slot (used again)
    uint32_t image_type_ = UINT32_MAX;  // where bind_image last put an image in a block
    uint64_t dedicated_ = 0;
    VkDeviceSize dedicated_bytes_ = 0;
    VkDeviceSize held_ = 0, most_ = 0;  // of the device's memory: now, and the most so far
    void hold(VkDeviceSize size) { most_ = std::max(most_, held_ += size); }
};

}  // namespace nx::render::detail
