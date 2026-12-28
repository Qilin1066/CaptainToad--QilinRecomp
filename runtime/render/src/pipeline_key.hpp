#pragma once
// A draw's pipeline state twice over: as the game set it (PipelineDesc, in NVN's terms and the same on every device:
// what the pipeline manifest holds) and as this device builds it (PipelineKey). make_key() turns the first into the
// second for the draws and for building ahead alike, so a pipeline built ahead is the one a draw asks for; canonical()
// then takes out what the device sets per draw (DynamicCaps), so one pipeline serves every value of that.
#include <array>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "replayer.hpp"

namespace nx::render::detail {

struct PipelineDesc {
    uint32_t color_nvn[8]{};   // the colour targets' NVN formats (0: none)
    uint32_t depth_nvn = 0;    // the depth target's
    uint32_t samples = 1;      // the targets' sample count
    uint32_t topology = 0;     // the VkPrimitiveTopology drawn
    uint32_t polygon_mode = 2; // NVNpolygonMode: 0 point, 1 line, 2 fill
    uint32_t alpha_to_coverage = 0;
    uint32_t minus_w = 0;      // NVN's depth mode: clip space z in -w..w
    uint32_t logic_op_enable = 0, logic_op = 0;
    uint32_t blend_enable = 0; // bit per target
    uint32_t masks = 0;        // NVNchannelMaskState: 4 bits per target
    struct Blend {
        uint32_t src_rgb = 0, dst_rgb = 0, src_a = 0, dst_a = 0, eq_rgb = 0, eq_a = 0;  // NVN's
    } blend[8]{};
    struct Attrib {
        uint32_t nvn_format = 0, stream = 0, offset = 0;  // nvn_format 0: none set
    } attribs[32]{};
    uint32_t instanced = 0;  // bit per stream with a divisor
    uint32_t depth_clamp = 0;
    uint32_t late_tests = 0;  // 1: draw_tests_late() said so of the draw (PipelineKey's)
};
static_assert(std::has_unique_object_representations_v<PipelineDesc>,
              "PipelineDesc: no padding (hashed and compared as bytes)");

// The formats of a pass on a draw's targets: 0..7 colour, 8 depth.
struct TargetFormats {
    std::array<VkFormat, 9> formats{};
    uint32_t slots = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};
// What the renderer makes of these NVN formats as render targets (its fallbacks included), for building ahead.
TargetFormats predict_targets(const PipelineDesc& d, const qilin::host::Gpu& gpu);

struct KeyResult {
    PipelineKey key;            // everything (canonical() takes the dynamic part out)
    uint32_t streams = 0;       // the vertex streams read
    bool dummy = false;         // an input the zero buffer feeds
    bool filled = false;        // a point or line mode drawn filled (the device lacks them)
    uint32_t bad_format = 0;    // a vertex format the device can't read (NVN's), fed zeros
};
KeyResult make_key(const PipelineDesc& d, const TargetFormats& targets, uint64_t program_lo, uint64_t program_hi,
                   uint32_t vs_input_mask, uint32_t outputs, const qilin::host::Gpu& gpu);

// The colour targets a draw writes, a bit each: a channel its masks leave open and its fragment shader has an output for
// (`outputs`: ShaderInfo::fragment_output_map; 0: not known, all). On the console a target without an output stays as it
// is; in Vulkan it takes an undefined value wherever the mask is open.
uint32_t written_targets(uint32_t masks, uint32_t outputs);
uint32_t attachment_writes(uint32_t masks, uint32_t outputs, uint32_t slots, bool independent_blend);

// The key with what the device sets per draw taken out (left as in a default state).
PipelineKey canonical(const PipelineKey& full, const DynamicCaps& caps);
// A temporary pipeline may differ in blend factors and equations. Both keys are canonical for the same device.
std::optional<uint32_t> substitution_distance(const PipelineKey& built, const PipelineKey& wanted);
// Decode only the dynamic fields of a full key into a fresh draw state. The attachment and vertex-input masks
// are the ones used to build the key. The draw supplies the vertex strides.
void dynamic_from_key(const PipelineKey& full, const DynamicCaps& caps, uint32_t color_slots, uint32_t vertex_inputs,
                      DynamicValues& v);

VkPrimitiveTopology topology_class(VkPrimitiveTopology t);
VkBlendFactor blend_factor(uint32_t nvn);
VkBlendOp blend_op(uint32_t nvn);

}  // namespace nx::render::detail
