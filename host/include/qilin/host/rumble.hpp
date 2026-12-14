#pragma once

#include <cstdint>

namespace qilin::host {

// Keep the last command the device accepted. A failed motor start cannot
// delay a stop, and a failed stop is retried sooner than a failed start.
class RumbleOutput {
public:
    template <class Send>
    void update(uint64_t now, uint16_t low, uint16_t high, Send send) {
        const bool active = low || high;
        if (low == low_ && high == high_ && (!active || now < renew_at_)) return;
        uint64_t& retry_at = active ? retry_start_at_ : retry_stop_at_;
        if (now < retry_at) return;
        if (send(low, high)) {
            low_ = low;
            high_ = high;
            renew_at_ = now + 100;
            retry_start_at_ = retry_stop_at_ = 0;
        } else {
            retry_at = now + (active ? 100 : 20);
        }
    }

private:
    uint16_t low_ = 0, high_ = 0;
    uint64_t renew_at_ = 0, retry_start_at_ = 0, retry_stop_at_ = 0;
};

}  // namespace qilin::host
