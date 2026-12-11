#pragma once
// The dynamic state of a draw, recorded as a difference: only the states whose value changed since the last draw in
// the same command buffer.
//
// Every draw pipeline declares the same dynamic states, and binding one leaves the values the command buffer holds
// as they were. So the values recorded last are still in force unless something else set them: a new command buffer
// (begin_frame), or a pipeline of the renderer's own with fewer dynamic states (the masked clear). Both call
// invalidate(), and the next draw records the whole set again.
#include <cstdint>
#include <cstring>

#include "qilin/host/vulkan.hpp"

namespace nx::render::detail {

// The values, as Vulkan takes them. Value-initialized and compared as bytes (no padding: 4-byte members only).
struct DynamicValues {
    VkViewport viewport{};
    VkRect2D scissor{};
    float line_width = 1;
    float bias_constant = 0, bias_clamp = 0, bias_slope = 0;
    float blend_constants[4]{};
    uint32_t compare_mask[2]{}, write_mask[2]{}, reference[2]{};  // front, back
    uint32_t cull = 0, front_face = 0, topology = 0;
    uint32_t depth_test = 0, depth_write = 0, depth_compare = 0, bounds_test = 0, stencil_test = 0;
    uint32_t stencil_op[2][4]{};  // fail, pass, depth fail, compare; front, back
    uint32_t bias_enable = 0, discard = 0, restart = 0;
};

class DynamicStates {
public:
    void invalidate() { valid_ = false; }
    // Records what differs from the last call's values (all of it after invalidate()). Returns the commands recorded.
    uint32_t apply(VkCommandBuffer cmd, const DynamicValues& v);
    uint64_t recorded() const { return recorded_; }
    uint64_t skipped() const { return skipped_; }
    static constexpr uint32_t kCommands = 24;  // a full set

private:
    bool valid_ = false;
    DynamicValues last_{};
    uint64_t recorded_ = 0, skipped_ = 0;
};

}  // namespace nx::render::detail
