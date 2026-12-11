// The game's logic step at a fixed 60 Hz while the host draws at its own rate: pure arithmetic, tested in
// runtime/game/tests/game_test.cpp.
//
// The game is built for one logic step per drawn frame at 60 Hz (sead::GameFrameworkNx's CreateArg asks for a vsync
// wait interval of 1, docs/engine-map.md), and everything it simulates counts frames. To draw faster without
// changing the speed of play, each host frame is given the number of 60 Hz steps that elapsed since the last one
// (0 on a frame that only draws) and the fraction of a step left over, by which cameras are interpolated.
#pragma once

#include <cstdint>

namespace nx::game {

struct StepPlan {
    int ticks = 1;       // logic steps to run this frame (0: draw only)
    float alpha = 1.0f;  // 0..1: how far between the last two steps the picture is
};

class FixedStep {
public:
    static constexpr uint64_t kTickNs = 16'666'667;   // 60 Hz
    static constexpr uint64_t kHitchNs = 100'000'000;  // a pause longer than this is not caught up
    static constexpr int kMaxTicks = 3;                // steps one frame may catch up at most

    // `fast_forward`: four times the elapsed time, up to eight steps a frame.
    StepPlan advance(uint64_t now_ns, bool fast_forward = false) {
        StepPlan p;
        if (!started_) {
            started_ = true;
            last_ns_ = now_ns;
            accum_ns_ = 0;
            return p;  // the first frame steps once
        }
        uint64_t dt = now_ns > last_ns_ ? now_ns - last_ns_ : 0;
        last_ns_ = now_ns;
        if (dt > kHitchNs) dt = kTickNs;  // a hitch (loading, a breakpoint): one step, then on
        if (fast_forward) dt *= 4;
        accum_ns_ += dt;
        const int max_ticks = fast_forward ? 8 : kMaxTicks;
        p.ticks = 0;
        while (accum_ns_ >= kTickNs && p.ticks < max_ticks) {
            accum_ns_ -= kTickNs;
            ++p.ticks;
        }
        if (accum_ns_ >= kTickNs) accum_ns_ = kTickNs - 1;  // behind by more than the cap: let it go
        p.alpha = float(double(accum_ns_) / double(kTickNs));
        return p;
    }
    // Forget the clock (a new scene, interpolation switched off): the next frame steps once.
    void reset() { started_ = false; }
    uint64_t accumulated_ns() const { return accum_ns_; }

private:
    bool started_ = false;
    uint64_t last_ns_ = 0, accum_ns_ = 0;
};

}  // namespace nx::game
