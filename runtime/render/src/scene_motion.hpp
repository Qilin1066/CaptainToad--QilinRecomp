#pragma once

#include <array>
#include <optional>

#include <nx/scene_capture.hpp>

namespace nx::render::detail {

using Reprojection = std::array<float, 16>;

struct SceneFrameTiming {
    float milliseconds;
    bool reset;
};

SceneFrameTiming scene_frame_timing(uint64_t now_ns, uint64_t previous_ns, double grid_hz, bool fixed_time);

// Takes (x, y, depth, 1) in the current image to the previous image, before division by w.
std::optional<Reprojection> scene_reprojection(const SceneCapture& current, const SceneCapture& previous,
                                               uint32_t width, uint32_t height, bool minus_w);

struct SceneHistory {
    SceneCapture scene;
    uint64_t frame = 0;
    uint32_t width = 0, height = 0;
    bool minus_w = false;

    // The renderer consumes the first capture of a view in each frame.
    bool observe(const SceneCapture& current, uint64_t current_frame, uint32_t depth_width, uint32_t depth_height,
                 bool current_minus_w, std::optional<Reprojection>& motion);
};

}  // namespace nx::render::detail
