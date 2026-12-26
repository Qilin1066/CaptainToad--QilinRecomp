// When a controller's battery is nearly empty: each one said once until it has been charged, one message at a time.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace nx::settings {

class BatteryWatch {
public:
    static constexpr uint64_t kShown = 8'000;  // how long a message stands (ms)

    // The controller to name at `now` (ms), or null. `Controllers`: those connected (id, battery, charging).
    template <class Controllers>
    const typename Controllers::value_type* look(uint64_t now, const Controllers& controllers) {
        if (now < next_) return nullptr;
        next_ = now + 30'000;
        for (const auto& device : controllers) {
            const auto said = std::ranges::find(said_, device.id);
            if (said == said_.end() && device.battery >= 0 && device.battery <= 15 && !device.charging) {
                said_.push_back(device.id);
                next_ = now + kShown + 500;  // (the next one's message would take this one's place)
                return &device;
            }
            if (said != said_.end() && (device.charging || device.battery > 20)) said_.erase(said);
        }
        return nullptr;
    }
    bool due(uint64_t now) const { return now >= next_; }

private:
    uint64_t next_ = 0;
    std::vector<uint32_t> said_;
};

}  // namespace nx::settings
