#pragma once
// The dynamic state of a draw, recorded as a difference: only the states whose value changed since the last draw in
// the same command buffer.
//
// Every draw pipeline declares the same dynamic states, and binding one leaves the values the command buffer holds
// as they were. So the values recorded last are still in force unless something else set them: a new command buffer
// (begin_frame), or a pipeline of the renderer's own with fewer dynamic states (the masked clear). Both call
// invalidate(), and the next draw records the whole set again.
//
// Beyond Vulkan 1.3's dynamic states, a device may set more per draw (the host's optional dynamic states,
// DynamicCaps): those values then stay out of the pipeline key (canonical() in pipeline_key.hpp), so one pipeline
// serves all of them, and are recorded here with the rest.
#include <cstdint>
#include <cstring>

#include "qilin/host/vulkan.hpp"

namespace nx::render::detail {

// What the renderer sets per draw beyond Vulkan 1.3's dynamic states, as the device allows.
struct DynamicCaps {
    bool blend = false;              // blend enable, equation and write mask (VK_EXT_extended_dynamic_state3)
    bool logic = false;              // the logic op and its enable
    bool polygon = false;            // the polygon mode
    bool alpha_to_coverage = false;  //
    bool clip = false;               // clip space depth -1..1 (VK_EXT_depth_clip_control's negativeOneToOne)
    bool topology = false;           // any topology with any pipeline (dynamicPrimitiveTopologyUnrestricted)
    bool vertex_input = false;       // the vertex attributes and bindings (VK_EXT_vertex_input_dynamic_state)
    // VK_EXT_depth_bias_control's forced UNORM steps for a polygon offset (exact: exactly 2^-24). Not pipeline state:
    // outside bits(), and on whether or not the other dynamic states are allowed.
    bool bias_unorm = false, bias_exact = false;
    uint32_t bits() const;           // one bit each, in this order (the journal's header keeps them)
    uint32_t commands() const;       // the commands of a full set
};
// The device's (the host enabled them), unless `allowed` is false.
DynamicCaps dynamic_caps(const qilin::host::Gpu& gpu, bool allowed);

// The console's depth bits for an NVN depth format that is UNORM (DEPTH16: 16; DEPTH24, DEPTH24_STENCIL8: 24), else 0.
uint32_t unorm_depth_bits(uint32_t nvn_format);

// A polygon offset's constant as Vulkan takes it. The console counts it in steps of its depth format's 2^-bits
// (`guest_bits`, unorm_depth_bits). Where that format falls back to a float one (`host_float`: D32_SFLOAT where the
// device has no D24), Vulkan counts in steps that follow each primitive's largest depth exponent: 2^-24 in [0.5, 1),
// half that below 0.5, and so on. With `force_unorm` (VK_EXT_depth_bias_control) the step is 2^-24 at every depth.
// Either way the constant is scaled from the console's step to 2^-24: exact everywhere with the extension, and
// without it exact for depths of 0.5 or more (most of a perspective scene) and smaller nearer the camera.
struct DepthBiasUnits {
    float constant = 0;
    bool force_unorm = false;  // record it in VK_EXT_depth_bias_control's forced UNORM representation
};
DepthBiasUnits depth_bias_units(float units, uint32_t guest_bits, bool host_float, bool force_unorm);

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
    uint32_t bias_unorm = 0;  // the constant in forced UNORM steps (DepthBiasUnits; only with DynamicCaps::bias_unorm)

    // DynamicCaps' (recorded only with them). From color_count on, all come from the pipeline's key and the vertex
    // streams: apply compares them at once.
    struct Blend {
        uint32_t enable = 0;
        uint32_t src_rgb = 0, dst_rgb = 0, op_rgb = 0, src_a = 0, dst_a = 0, op_a = 0;  // VkColorBlendEquationEXT's
        uint32_t mask = 0;
    };
    uint32_t color_count = 0;  // the pipeline's colour attachments (the blend states set)
    Blend blend[8]{};
    uint32_t logic_enable = 0, logic_op = 0;
    uint32_t polygon_mode = 0, alpha_to_coverage = 0, negative_one_to_one = 0;
    struct Attrib {
        uint32_t format = 0, binding = 0, offset = 0;  // format 0: location unused
    };
    Attrib attribs[32]{};
    uint32_t strides[17]{};    // by binding (16: the zero buffer's)
    uint32_t attrib_slots = 0; // bit per attribute location used
    uint32_t bindings = 0;     // bit per binding used
    uint32_t instanced = 0;    // bit per binding read per instance
};

class DynamicStates {
public:
    explicit DynamicStates(DynamicCaps caps = {}) { set_caps(caps); }
    void set_caps(DynamicCaps caps) {
        caps_ = caps;
        pipeline_state_ = caps.logic || caps.polygon || caps.alpha_to_coverage || caps.clip;
        valid_ = false;
    }
    const DynamicCaps& caps() const { return caps_; }
    void invalidate() { valid_ = false; }
    // Records what differs from the last call's values (all of it after invalidate()). Returns the commands recorded.
    // `key`: a number of the caller's for the values from color_count on, never given to others (0: none): the same one
    // again and they aren't compared.
    uint32_t apply(VkCommandBuffer cmd, const DynamicValues& v, uint64_t key = 0, uint64_t* stencil_merges = nullptr,
                   uint64_t* vertex_slots_skipped = nullptr, uint64_t* blend_slots_skipped = nullptr);
    uint32_t commands() const { return caps_.commands(); }  // a full, unmerged set
    static constexpr uint32_t kCommands = 24;               // maximum Vulkan 1.3 commands for a full set

private:
    DynamicCaps caps_;
    bool valid_ = false, pipeline_state_ = false;
    uint64_t last_key_ = 0;
    DynamicValues last_{};
};

}  // namespace nx::render::detail
