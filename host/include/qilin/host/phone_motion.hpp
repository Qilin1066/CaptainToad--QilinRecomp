// A phone's or tablet's own accelerometer and gyroscope as a controller's
// (pad.hpp MotionReading), for a game played with the controls on its screen.
#pragma once

#include <algorithm>
#include <cstdint>

namespace qilin::host {

// `device`: a reading in the device's own axes (x to its right edge, y to its
// top, z out of the screen, held upright). `quarters`: how many quarter turns
// anticlockwise it is held turned from that (one: its right edge is up).
// `pad`: the same in the axes of a pad held in front of the player, the
// screen being the pad's face: x right, y out of the face, z towards the
// player.
inline void phone_to_pad(int quarters, const float (&device)[3], float (&pad)[3]) {
    float right = device[0], up = device[1];
    switch (quarters & 3) {
    case 1: right = -device[1], up = device[0]; break;
    case 2: right = -device[0], up = -device[1]; break;
    case 3: right = device[1], up = -device[0]; break;
    default: break;
    }
    pad[0] = right, pad[1] = device[2], pad[2] = -up;
}

// phone_to_pad's `quarters`, from how the display is held and how the device is held by nature (a phone upright, many a
// tablet across), each in quarter turns from upright, -1 where the system doesn't say: the game is played across.
inline int phone_quarters(int held, int natural) { return ((held < 0 ? 1 : held) - (natural < 0 ? 0 : natural)) & 3; }

// The gyroscope's readings, each at a time of its own. SDL on Android stamps them with the time its thread last went to
// sleep: several handed over at once all have the same one, and all but the first would be dropped as old. Those get the
// readings' usual distance here, which the next new stamp takes back: over any while the time is the stamps'.
class PhoneClock {
public:
    uint64_t advance(uint64_t stamp) {
        if (!time_) {
            stamp_ = stamp;
            return time_ = std::max(stamp, uint64_t{1});
        }
        if (stamp <= stamp_) {
            ++same_;
            ahead_ += period_;
            return time_ += period_;
        }
        const uint64_t passed = stamp - stamp_;
        stamp_ = stamp;
        if (passed > kGap) {
            same_ = ahead_ = 0;
            return time_ += passed;
        }
        period_ = std::clamp((period_ * 7 + passed / (same_ + 1)) / 8, kLeast, kGap);
        const uint64_t step = passed > ahead_ + kLeast ? passed - ahead_ : kLeast;
        ahead_ = ahead_ + step - passed;
        same_ = 0;
        return time_ += step;
    }

private:
    static constexpr uint64_t kLeast = 500'000, kGap = 100'000'000;
    uint64_t time_ = 0, stamp_ = 0, period_ = 16'666'667, ahead_ = 0, same_ = 0;
};

}  // namespace qilin::host
