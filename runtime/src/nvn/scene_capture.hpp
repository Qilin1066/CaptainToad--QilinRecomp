#pragma once

#include <nx/scene_capture.hpp>

namespace nx::nvn {

void capture_scene(const SceneCapture& scene, ScenePhase phase);
void fit_viewports(float scale, float side);  // (game::set_viewport_fit)

}  // namespace nx::nvn
