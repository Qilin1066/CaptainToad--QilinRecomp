// Edits to the shader pack's SPIR-V that make it valid on any device, applied as a module is made
// (PipelineStore::module). Pure word editing: no device, no other library.
//
// 1. Integer vertex inputs. The translator declares every vertex input a float vector, and a Maxwell shader that
//    reads an integer attribute (NVN's *_UI and *_I formats: bone indices, say) takes the register's bits as they
//    are and bitcasts them to an integer later. Vulkan leaves an integer format feeding a float input undefined
//    (without legacyVertexAttributes, which not every device has). So each pipeline's vertex shader is a variant
//    for the integer formats bound (PipelineKey::vs_uint_inputs / vs_sint_inputs, which the pipeline manifest's
//    states give for building ahead): those inputs declared uint / int vectors, each load bitcast straight to the
//    float the shader reads, so every register holds the fetch's bits, as on the console, on every device.
//    An input no instruction reads at all is taken out, so no format can mismatch it.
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
    uint32_t integer_inputs = 0;     // vertex input locations now declared uint or int
    bool clip_trimmed = false;
};

// `uint_inputs` / `sint_inputs`: the vertex input locations an integer format feeds (a bit each): declared uint / int
// vectors, each load bitcast to the float the shader reads, so it gets the fetch's bits (as on the console; Vulkan
// leaves an integer format into a float input undefined). `float_inputs`: of those, the ones whose format converts
// the integer to a float (NVN's *_I2F formats where the device has no matching SCALED format): converted, not bitcast.
SpirvPatch patch_spirv(std::span<const uint32_t> spirv, bool vertex, const SpirvLimits& limits,
                       uint32_t uint_inputs = 0, uint32_t sint_inputs = 0, uint32_t float_inputs = 0);

}  // namespace nx::render::detail
