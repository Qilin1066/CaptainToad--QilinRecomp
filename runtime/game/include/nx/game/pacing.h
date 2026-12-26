// The game's logic step at a fixed 60 Hz while the host draws at its own rate: the engine's side of nx::pacing
// (runtime/pacing), tested in runtime/game/tests/game_test.cpp.
//
// The game is built for one logic step per drawn frame at 60 Hz (sead::GameFrameworkNx's CreateArg asks for a vsync
// wait interval of 1, docs/engine-map.md), and everything it simulates counts frames. To draw at another rate without
// changing the speed of play, each host frame is given the number of 60 Hz steps that elapsed since the last one
// (0 on a frame that only draws, 2 a frame at 30) and the fraction of a step left over, by which cameras are
// interpolated. The overrides use nx::pacing::Stepper with the frame grid of the cap; FixedStep is the same
// arithmetic on each frame's measured time alone.
#pragma once

#include <cstdint>

#include "nx/pacing/pacing.hpp"

namespace nx::game {

struct StepPlan {
    int ticks = 1;       // logic steps to run this frame (0: draw only)
    float alpha = 1.0f;  // 0..1: how far between the last two steps the picture is
};

class FixedStep {
public:
    static constexpr uint64_t kTickNs = pacing::Stepper::kTickNs;    // 60 Hz
    static constexpr uint64_t kHitchNs = pacing::Stepper::kHitchNs;  // a pause longer than this is not caught up
    static constexpr int kMaxTicks = pacing::Stepper::kMaxTicks;     // steps one frame may catch up at most

    // `fast_forward`: four times the elapsed time, up to eight steps a frame (Inputs::fast_speed: less).
    StepPlan advance(uint64_t now_ns, bool fast_forward = false) {
        pacing::StepConfig c;
        c.grid = {0, 0};
        c.fast_forward = fast_forward;
        const pacing::Step s = step_.advance(now_ns, c);
        return {s.ticks, s.alpha};
    }
    // Forget the clock (a new scene, interpolation switched off): the next frame steps once.
    void reset() { step_.reset(); }
    uint64_t accumulated_ns() const { return step_.remainder_ns(); }

private:
    pacing::Stepper step_;
};

}  // namespace nx::game
