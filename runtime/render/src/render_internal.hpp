#pragma once
// What the renderer offers beyond render.hpp, for its tests.
#include <cstdint>

#include "nx/render/render.hpp"

namespace nx::render {

// The last picture FSR 3 made to go between two of the game's; empty without one.
Screenshot picture_between();

// How many textures have a Vulkan image now (they are made on first use).
uint64_t live_images();

namespace detail {

Rect scaled_present_crop(Rect crop, uint32_t guest_width, uint32_t guest_height,
                         uint32_t image_width, uint32_t image_height);

}  // namespace detail

}  // namespace nx::render
