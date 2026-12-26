// One controller seen twice: DS4Windows, BetterJoy and the like show the system a virtual controller beside the real
// one, and each press comes from both. Both joined, and one person was player one and player two.
#pragma once

#include <cstdint>

namespace qilin::host {

// A controller's last new press: which buttons, and when (nanoseconds).
class LastPress {
public:
    void sample(uint32_t held, uint64_t now) {
        if (const uint32_t fresh = held & ~held_) bits_ = fresh, at_ = now, after_ = looked_;
        held_ = held, looked_ = now;
    }
    // Whether the other's last press is this one again: a button of it, within a moment, or at the next look where the
    // looks are further apart (30 frames a second: 33 ms, and a copy's press now and then comes a look late). (Two people
    // who press the same button at once are taken for one, until the second's next press.)
    bool same_as(const LastPress& other) const {
        const LastPress &first = at_ < other.at_ ? *this : other, &second = at_ < other.at_ ? other : *this;
        const uint64_t apart = second.at_ - first.at_;
        return (bits_ & other.bits_) != 0 && (apart <= kMoment || (apart <= kLook && second.after_ && second.after_ <= first.at_));
    }

private:
    static constexpr uint64_t kMoment = 20'000'000, kLook = 5 * kMoment;
    uint32_t held_ = 0, bits_ = 0;
    uint64_t at_ = 0, after_ = 0, looked_ = 0;  // the press, the look before it, the last look
};

}  // namespace qilin::host
