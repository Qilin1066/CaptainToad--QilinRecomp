#pragma once

#include <array>
#include <cstdint>

namespace nx {

// At the end of the scene composite, before the layout passes. The engine supplies guest NVNtexture
// addresses; the command recorder replaces them with the renderer's texture IDs for replay.
struct SceneCapture {
    uint64_t color = 0, depth = 0;
    uint32_t view = 0;
    uint32_t output_width = 0, output_height = 0;
    std::array<float, 12> camera{};
    std::array<float, 16> projection{};
    float near_plane = 0, far_plane = 0, fov_y = 0;
};

enum class ScenePhase { depth, begin_composite, end_composite };
using SceneCaptureFn = void (*)(const SceneCapture& scene, ScenePhase phase);

}  // namespace nx
