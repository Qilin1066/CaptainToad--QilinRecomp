#pragma once
// What the renderer offers beyond render.hpp, for its tests.
#include <cstdint>

namespace nx::render {

// How many textures have a Vulkan image now (they are made on first use).
uint64_t live_images();

}  // namespace nx::render
