#include "memory_ahead.hpp"

#include <exception>
#include <utility>

namespace nx::render::detail {

MemoryAhead::~MemoryAhead() {
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
    for (size_t i = 0; i < ready_count_; ++i) pool_.destroy(ready_[i]);
}

void MemoryAhead::want(VkDeviceSize bytes, bool images) {
    const std::lock_guard lock(mutex_);
    if (off_ || refused_ || device_lost_.load(std::memory_order_relaxed)) return;
    wanted_ = chunks_for(bytes, chunk_);
    image_bytes_ = images && wanted_ ? bytes : 0;
    if (wanted_ <= ready_count_ && !image_bytes_) return;
    if (!thread_.joinable()) {
        // With two cores or three the renderer and the game have them all.
        refused_ = std::thread::hardware_concurrency() < 4;
        if (!refused_) try {
            thread_ = std::thread([this] { work(); });
        } catch (const std::exception&) {
            refused_ = true;
        }
        if (refused_) return;
    }
    wake_.notify_one();
}

void MemoryAhead::check_device() const {
    if (const char* operation = device_lost_.load(std::memory_order_relaxed))
        qilin::host::check(VK_ERROR_DEVICE_LOST, operation);
}

bool MemoryAhead::take(PoolBuffer& out) {
    const std::lock_guard lock(mutex_);
    check_device();
    if (!ready_count_) return false;
    out = std::exchange(ready_[--ready_count_], {});
    if (wanted_) --wanted_;  // (what it is for is on its way out of the wish too)
    ++counts_.taken;
    return true;
}

void MemoryAhead::release() {
    decltype(ready_) gone;
    size_t count;
    {
        std::unique_lock lock(mutex_);
        wanted_ = 0, image_bytes_ = 0;
        idle_.wait(lock, [&] { return !busy_; });
        gone = std::exchange(ready_, {});
        count = std::exchange(ready_count_, 0);
        blocks_ = false;
    }
    for (size_t i = 0; i < count; ++i) pool_.destroy(gone[i]);
    pool_.drop_empty();
}

bool MemoryAhead::holds() {
    const std::lock_guard lock(mutex_);
    return ready_count_ || blocks_;
}

void MemoryAhead::wait_idle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return !busy_ && (refused_ || !thread_.joinable() || (ready_count_ >= wanted_ && !image_bytes_)); });
}

MemoryAhead::Counts MemoryAhead::counts() {
    const std::lock_guard lock(mutex_);
    return counts_;
}

// (At the game's own priority, not below it: the pool's lock is held while the driver makes memory, and the picture
// must not wait for a thread that gets no processor. It works some ms a course.)
void MemoryAhead::work() {
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return stop_ || ready_count_ < wanted_ || image_bytes_; });
        if (stop_) return;
        busy_ = true;
        const char* lost = nullptr;
        if (ready_count_ < wanted_) {
            lock.unlock();
            PoolBuffer b;
            const VkResult result = pool_.host_buffer(chunk_, usage_, false, b);
            const bool made = result == VK_SUCCESS && b.mapped;
            if (made)
                for (VkDeviceSize at = 0; at < chunk_; at += 4096) static_cast<volatile uint8_t*>(b.mapped)[at] = 0;
            else
                pool_.destroy(b);
            lock.lock();
            if (made) ready_[ready_count_++] = b, ++counts_.made;
            else wanted_ = 0;  // (no memory just now: the draw asks for it itself, and says so)
            if (result == VK_ERROR_DEVICE_LOST) lost = "prepare upload memory";
        } else {
            const VkDeviceSize bytes = std::exchange(image_bytes_, 0);
            lock.unlock();
            const auto reserved = pool_.reserve_images(bytes);
            lock.lock();
            counts_.image_blocks += reserved.blocks;
            blocks_ = blocks_ || reserved.blocks;
            if (reserved.device_lost) lost = "prepare image memory";
        }
        if (lost) {
            wanted_ = 0;
            image_bytes_ = 0;
            device_lost_.store(lost, std::memory_order_relaxed);
        }
        busy_ = false;
        idle_.notify_all();
    }
}

}  // namespace nx::render::detail
