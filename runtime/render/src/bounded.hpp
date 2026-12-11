#pragma once
// Bounds on what the renderer keeps from frame to frame (no Vulkan calls here, for the tests).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "nx/render/render.hpp"
#include "qilin/host/vulkan.hpp"

namespace nx::render::detail {

// How many upload chunks a frame slot keeps. A spike (a frame that needed many) would otherwise keep them all for the
// session: once a window of the slot's uses is over, those beyond the most any use in it needed are freed, down to
// kReserve.
struct UploadTrim {
    static constexpr size_t kReserve = 2;
    static constexpr uint32_t kWindow = 300;  // uses of one slot (of three: some 15 seconds at 60 frames a second)
    size_t peak = 0;                          // the most chunks one use needed in this window
    uint32_t uses = 0;

    // A use of the slot is over, having needed `used` of the `have` chunks: how many to keep.
    size_t keep(size_t used, size_t have) {
        peak = std::max(peak, used);
        if (++uses < kWindow) return have;
        const size_t k = std::min(have, std::max(peak, kReserve));
        peak = 0, uses = 0;
        return k;
    }
};

// The renderer's samplers, by NVN sampler state and the anisotropy override. The game's samplers are a fixed set in
// practice, but their states hold floats (LOD bias and range) a game could vary without end: at the limit (well under
// the 4000 samplers Vulkan guarantees, maxSamplerAllocationCount) every sampler but one kept for good (the renderer's
// stand-in) is handed back, to be destroyed once the GPU is done with the frames that use them, and the cache starts
// again.
class SamplerCache {
public:
    using Key = std::array<uint8_t, sizeof(SamplerDesc) + sizeof(float)>;
    static constexpr size_t kLimit = 1024;
    explicit SamplerCache(size_t limit = kLimit) : limit_(std::max<size_t>(limit, 1)) {}

    VkSampler find(const Key& k) const {
        const auto it = map_.find(k);
        return it == map_.end() ? VK_NULL_HANDLE : it->second;
    }
    // Adds `s` (not there yet). At the limit, every sampler but `keep` goes into `evicted` first.
    void add(const Key& k, VkSampler s, VkSampler keep, std::vector<VkSampler>& evicted) {
        if (map_.size() >= limit_) {
            ++flushes_;
            for (auto it = map_.begin(); it != map_.end();)
                if (it->second == keep) {
                    ++it;
                } else {
                    evicted.push_back(it->second);
                    it = map_.erase(it);
                }
        }
        map_.emplace(k, s);
    }
    template <class F>
    void each(F&& f) const {
        for (const auto& [k, s] : map_) f(s);
    }
    size_t size() const { return map_.size(); }
    uint64_t flushes() const { return flushes_; }
    void clear() { map_.clear(); }

private:
    std::map<Key, VkSampler> map_;
    size_t limit_;
    uint64_t flushes_ = 0;
};

}  // namespace nx::render::detail
