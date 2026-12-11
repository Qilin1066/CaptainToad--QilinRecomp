#pragma once
// The kernel-region memory each guest thread's TLS takes: a page for its TLS region (TPIDRRO_EL0, IPC buffers) and
// 16 KiB for its static TLS block (TPIDR_EL0). The kernel region is handed out once and never back (kernel_alloc), so
// a thread's pair comes back here when its KThread goes, and the next thread made takes it, zeroed: a game making and
// ending threads all session no longer adds 20 KiB a thread.
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace nx {

class TlsPool {
public:
    static constexpr uint64_t kRegionBytes = 0x1000, kBlockBytes = 0x4000;
    struct Pages {
        uint64_t region = 0, block = 0;  // guest (= host) addresses
    };
    using Alloc = uint64_t (*)(uint64_t size);  // new memory, zeroed (kernel_alloc)

    explicit TlsPool(Alloc alloc) : alloc_(alloc) {}

    // A thread's pair: one given back before (zeroed here), else new.
    Pages acquire() {
        Pages p;
        {
            std::lock_guard lk(lock_);
            if (!free_.empty()) {
                p = free_.back();
                free_.pop_back();
            }
        }
        if (p.region) {
            std::memset(reinterpret_cast<void*>(p.region), 0, kRegionBytes);
            std::memset(reinterpret_cast<void*>(p.block), 0, kBlockBytes);
            return p;
        }
        p.region = alloc_(kRegionBytes);
        p.block = alloc_(kBlockBytes);
        std::lock_guard lk(lock_);
        ++made_;
        return p;
    }
    // A thread's pair, no longer used by anything.
    void release(Pages p) {
        if (!p.region || !p.block) return;
        std::lock_guard lk(lock_);
        free_.push_back(p);
    }
    size_t spare() const {
        std::lock_guard lk(lock_);
        return free_.size();
    }
    uint64_t made() const {  // pairs taken from the kernel region in all
        std::lock_guard lk(lock_);
        return made_;
    }

private:
    Alloc alloc_;
    mutable std::mutex lock_;
    std::vector<Pages> free_;
    uint64_t made_ = 0;
};

}  // namespace nx
