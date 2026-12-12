#pragma once

#include <array>
#include <optional>

#include <nx/scene_capture.hpp>

namespace nx::render::detail {

using Reprojection = std::array<float, 16>;

// Takes (x, y, depth, 1) in the current image to the previous image, before division by w.
std::optional<Reprojection> scene_reprojection(const SceneCapture& current, const SceneCapture& previous,
                                               uint32_t width, uint32_t height, bool minus_w);

}  // namespace nx::render::detail
