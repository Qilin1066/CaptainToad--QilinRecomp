#pragma once
// The present path's hooks for the post-processing library (runtime/post): Vulkan types, so apart from render.hpp
// (which the NVN layer includes without the host layer).
#include <cstdint>
#include <functional>

#include "qilin/host/vulkan.hpp"

namespace nx::render {

// Between the present copy and the display: given the frame (the copy of the window texture, in TRANSFER_SRC_OPTIMAL
// layout, sampled), returns the image to present, in the same layout, valid until the second present after. Called
// on the main thread with the frame's command buffer, before it is submitted. Empty: none.
struct PresentFrame {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};
using PresentFilter = std::function<PresentFrame(VkCommandBuffer cmd, const PresentFrame& frame)>;
// `idle`: whether the filter would give back a frame of this size as it is, shown as one of `lines` lines (none given: it is
// taken to change them all).
using FilterIdle = std::function<bool(uint32_t width, uint32_t height, uint32_t lines)>;
void set_present_filter(PresentFilter filter, FilterIdle idle = {});  // main thread; may be set before attach

// Called (main thread) when a frame view the filter was given is destroyed, after the GPU is done with it: a filter
// keeping descriptor sets per view drops that one. Empty: none.
using ViewRetired = std::function<void(VkImageView view)>;
void set_view_retired(ViewRetired hook);  // main thread; may be set before attach

}  // namespace nx::render
