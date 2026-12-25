#pragma once
// Bounds on what the renderer keeps from frame to frame (no Vulkan calls here, for the tests).
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <map>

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

// A sampler's border colour (NVN's RGBA floats) as Vulkan takes it. One of Vulkan's three where it is exactly that
// colour; else VK_BORDER_COLOR_FLOAT_CUSTOM_EXT where `custom` (the device has VK_EXT_custom_border_color and room for
// another such sampler); else the nearest of the three (each channel clamped to [0, 1], NaN taken as 0). Only black
// and white used to be chosen: any colour with red, green or blue in it became opaque white, and a black of any alpha
// but 0 opaque black.
inline VkBorderColor border_color(const float rgba[4], bool custom) {
    static constexpr float kStandard[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1, 1}};
    static constexpr VkBorderColor kColor[3] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
                                                VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE};
    if (rgba[0] == 0.0f && rgba[1] == 0.0f && rgba[2] == 0.0f) {
        if (rgba[3] == 0.0f) return kColor[0];
        if (rgba[3] == 1.0f) return kColor[1];
    } else if (rgba[0] == 1.0f && rgba[1] == 1.0f && rgba[2] == 1.0f && rgba[3] == 1.0f) {
        return kColor[2];
    }
    if (custom) return VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    float c[4];
    for (int k = 0; k < 4; ++k) c[k] = rgba[k] > 0.0f ? std::min(rgba[k], 1.0f) : 0.0f;  // (NaN fails the test: 0)
    int best = 0;
    float best_distance = 1e9f;
    for (int s = 0; s < 3; ++s) {
        float distance = 0;
        for (int k = 0; k < 4; ++k) distance += (c[k] - kStandard[s][k]) * (c[k] - kStandard[s][k]);
        if (distance < best_distance) best = s, best_distance = distance;
    }
    return kColor[best];
}

// Keep frequently used samplers and the stand-in. Evicted handles remain alive
// until the renderer reaps the frame that could still use them.
class SamplerCache {
public:
    using Key = std::array<uint32_t, 17>;
    static constexpr size_t kLimit = 1024;
    explicit SamplerCache(size_t limit = kLimit) : limit_(std::max<size_t>(limit, 2)) {}
    SamplerCache(const SamplerCache&) = delete;
    SamplerCache& operator=(const SamplerCache&) = delete;

    // Only the Vulkan state used by our samplers is included.
    // (`reduction`: VkSamplerReductionMode chained to it, 0 for the default weighted average. `custom`: the colour of
    // a VK_BORDER_COLOR_FLOAT_CUSTOM_EXT border.)
    static Key key(const VkSamplerCreateInfo& ci, uint32_t reduction = 0, const float* custom = nullptr) {
        const auto bits = [](float value) { return value == 0.0f ? 0u : std::bit_cast<uint32_t>(value); };
        const bool border = ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                            ci.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                            ci.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        return {uint32_t(ci.magFilter), uint32_t(ci.minFilter), uint32_t(ci.mipmapMode),
                uint32_t(ci.addressModeU), uint32_t(ci.addressModeV), uint32_t(ci.addressModeW),
                bits(ci.mipLodBias), ci.anisotropyEnable ? bits(ci.maxAnisotropy) : 0u,
                ci.compareEnable ? uint32_t(ci.compareOp) + 1u : 0u, bits(ci.minLod), bits(ci.maxLod),
                border ? uint32_t(ci.borderColor) : 0u, reduction,
                border && custom ? bits(custom[0]) : 0u, border && custom ? bits(custom[1]) : 0u,
                border && custom ? bits(custom[2]) : 0u, border && custom ? bits(custom[3]) : 0u};
    }

    VkSampler find(const Key& k) {
        const auto it = map_.find(k);
        if (it == map_.end()) return VK_NULL_HANDLE;
        recent_.splice(recent_.begin(), recent_, it->second);
        return it->second->second;
    }
    // Adds a new sampler and returns the handle to retire if the cache was full.
    VkSampler add(const Key& k, VkSampler sampler, VkSampler keep) {
        recent_.emplace_front(k, sampler);
        try {
            if (!map_.emplace(k, recent_.begin()).second) {
                recent_.pop_front();
                return sampler;
            }
        } catch (...) {
            recent_.pop_front();
            throw;
        }
        if (map_.size() <= limit_) return VK_NULL_HANDLE;
        auto last = std::prev(recent_.end());
        if (last->second == keep) --last;
        const VkSampler evicted = last->second;
        map_.erase(last->first);
        recent_.erase(last);
        return evicted;
    }
    template <class F>
    void each(F&& f) const {
        for (const auto& [k, sampler] : recent_) f(sampler);
    }
    size_t size() const { return map_.size(); }
    void clear() { map_.clear(); recent_.clear(); }

private:
    std::list<std::pair<Key, VkSampler>> recent_;
    std::map<Key, decltype(recent_)::iterator> map_;
    size_t limit_;
};

}  // namespace nx::render::detail
