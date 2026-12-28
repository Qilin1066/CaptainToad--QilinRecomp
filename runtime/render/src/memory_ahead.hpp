// The memory a course's first picture takes, asked for while the course loads: its textures are handed over then, but laid
// out and given to the card at their first draw, all in one picture. Of a new upload chunk every page comes from the system
// at its first write, and a new block for images takes the driver several ms: the picture stood still for both.
//
// A thread makes them while the textures arrive. What nothing takes is given back (release).
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "memory_pool.hpp"
#include "qilin/rt/options.hpp"

namespace nx::render::detail {

class MemoryAhead {
public:
    static constexpr size_t kMostChunks = 8;
    struct Counts {
        uint64_t made = 0, taken = 0, image_blocks = 0;
    };

    MemoryAhead(MemoryPool& pool, VkDeviceSize chunk, VkBufferUsageFlags usage) : pool_(pool), chunk_(chunk), usage_(usage) {}
    ~MemoryAhead();  // (before the pool)
    MemoryAhead(const MemoryAhead&) = delete;
    MemoryAhead& operator=(const MemoryAhead&) = delete;

    // `bytes` of texels handed over and not drawn yet. `images`: room for as many images too.
    void want(VkDeviceSize bytes, bool images);
    void check_device() const;  // renderer thread: report a loss from the worker
    bool take(PoolBuffer& out);  // a chunk made ahead, its pages there; false: none
    void release();              // all that nothing took, given back
    bool holds();                // is there something to release?
    void wait_idle();            // (tests)
    Counts counts();

    // How many chunks for so much: what is over half of one more than the frame's own.
    static size_t chunks_for(VkDeviceSize bytes, VkDeviceSize chunk) {
        const VkDeviceSize whole = bytes / chunk;
        if (whole >= kMostChunks) return kMostChunks;
        return size_t(whole) + (bytes % chunk >= chunk - chunk / 2);
    }

private:
    void work();

    MemoryPool& pool_;
    const VkDeviceSize chunk_;
    const VkBufferUsageFlags usage_;
    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::array<PoolBuffer, kMostChunks> ready_{};
    size_t ready_count_ = 0;
    size_t wanted_ = 0;
    VkDeviceSize image_bytes_ = 0;
    bool blocks_ = false;  // blocks for images were made and not released since
    const bool off_ = !qilin::rt::env_switch("TOAD_MEMORY_AHEAD", true);
    bool busy_ = false, stop_ = false, refused_ = false;
    std::atomic<const char*> device_lost_{nullptr};
    Counts counts_;
    std::thread thread_;
};

}  // namespace nx::render::detail
