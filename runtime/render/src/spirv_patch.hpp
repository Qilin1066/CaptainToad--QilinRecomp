// Edits to the shader pack's SPIR-V that make it valid on any device, applied as a module is made
// (PipelineStore::module). Pure word editing: no device, no other library.
//
// 1. Integer vertex inputs. The translator declares every vertex input a float vector, and a Maxwell shader that
//    reads an integer attribute (NVN's *_UI formats: bone indices, say) takes the register's bits as they are and
//    bitcasts them to an integer. Vulkan leaves a UINT format feeding a float input undefined (without
//    legacyVertexAttributes). An input whose every load is only ever bitcast to an integer is declared uint
//    instead (the bitcasts become copies, or uint-to-int bitcasts): a UINT format then feeds it as the console's
//    fetch does, bit for bit, on every device. The pipeline feeds such an input from an integer format
//    (pipeline_key.cpp). An input no instruction reads at all is taken out, so no format can mismatch it.
//    Inputs read some other way (through the translator's register variables) are left as they are: making those
//    exact takes the bound format's type at pipeline build (or a device's legacyVertexAttributes).
// 2. Clip and cull distances. The translator's gl_PerVertex holds ClipDistance[8] and CullDistance[1] whether the
//    shader writes them or not, 9 where a device may allow only 8 (maxCombinedClipAndCullDistances). A ClipDistance
//    member no access chain ever selects is declared float[1] instead when the arrays are over the device's limits.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace nx::render::detail {

struct SpirvLimits {
    uint32_t clip = 8, cull = 8, combined = 8;  // VkPhysicalDeviceLimits::max{Clip,Cull,CombinedClipAndCull}Distances
};

struct SpirvPatch {
    std::vector<uint32_t> words;     // the edited module (empty: none needed, use the original)
    uint32_t integer_inputs = 0;     // vertex input locations now declared uint
    bool clip_trimmed = false;
};

SpirvPatch patch_spirv(std::span<const uint32_t> spirv, bool vertex, const SpirvLimits& limits);

}  // namespace nx::render::detail
