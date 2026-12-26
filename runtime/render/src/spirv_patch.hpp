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
// 3. Fragment inputs no stage before writes. Vulkan leaves their value undefined, and doesn't allow the pipeline at all
//    (VUID-RuntimeSpirv-OpEntryPoint-08743); some of the game's programs have them. The console's chip gives such a
//    generic attribute the value its 3D class's SET_ATTRIBUTE_DEFAULT chooses, (0,0,0,0) or (0,0,0,1), and NVN sets it
//    to (0,0,0,1) as it starts (it writes 0xE there: bit 2, GENERIC_VECTOR, is VECTOR_0001). So those inputs become
//    variables that hold (0,0,0,1).
// 4. What keeps the GPU from testing depth before it shades. (a) The translator ends every fragment shader with the console's
//    alpha test, a discard the support buffer's word turns off: with a discard in it, a pixel's depth can't be written
//    before its shader has run. (b) Many of the game's shaders write the depth they were given (gl_FragDepth =
//    gl_FragCoord.z), which puts the whole test after the shader. For a draw without alpha test into
//    targets of one sample, a variant has neither: the pixel's depth is the same by Vulkan's rules, and hidden pixels
//    aren't shaded.
// 5. A target read in place (read_in_place): a fragment shader whose one texture is read once, at a place it is given and a
//    constant added, as one that reads the pixel's own texel of a target of its pass (VK_KHR_dynamic_rendering_local_read).
//    A GPU that draws in tiles then needn't store the targets and load them again for it.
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
    uint32_t fixed_inputs = 0;       // fragment input locations now (0,0,0,1)
    bool no_alpha_test = false, own_depth = false;  // `plain`: what was taken out
};

// `uint_inputs` / `sint_inputs`: the vertex input locations an integer format feeds (a bit each): declared uint / int
// vectors, each load bitcast to the float the shader reads, so it gets the fetch's bits (as on the console; Vulkan
// leaves an integer format into a float input undefined). `float_inputs`: of those, the ones whose format converts
// the integer to a float (NVN's *_I2F formats where the device has no matching SCALED format): converted, not bitcast.
// `plain`: a fragment shader for draws without alpha test into targets of one sample (4. above).
// `unwritten_inputs`: a fragment shader's input locations that the stage before it doesn't write.
SpirvPatch patch_spirv(std::span<const uint32_t> spirv, bool vertex, const SpirvLimits& limits,
                       uint32_t uint_inputs = 0, uint32_t sint_inputs = 0, uint32_t float_inputs = 0,
                       uint32_t unwritten_inputs = 0, bool plain = false);

// Whether a fragment shader may leave samples of its own out: a discard, or a sample mask it writes.
bool leaves_samples_out(std::span<const uint32_t> spirv);
// Whether a shader reads its textures by samplers alone: no texel by its place, no gather, no question of a size or level.
// A sampler that allows one level then says which texels it can reach.
bool samples_only(std::span<const uint32_t> spirv);

// How far into each uniform buffer a shader can read: the bytes from its start its access chains reach (an array indexed
// by what only the GPU knows: all of it). Not listed: a buffer nothing reads, or one that is passed on whole.
struct UniformReach {
    uint32_t set = 0, binding = 0, bytes = 0;  // UINT32_MAX: not known
};
std::vector<UniformReach> uniform_reach(std::span<const uint32_t> spirv);

// 5. above. `words` empty: the shader isn't of that kind. The caller makes sure that the place is the pixel's own: what the
// input at `location` holds (own_pixel(), cover.hpp), and that the two floats at `offsets` of the uniform buffer are 0.
struct InPlaceRead {
    std::vector<uint32_t> words;
    uint32_t location = 0;                    // its x and y (interpolated without perspective)
    uint32_t uniform_set = 0, uniform_binding = 0;
    uint32_t offsets[2]{};                    // in bytes, added to x and y
    uint32_t channels = 0;                    // of the texture, that anything looks at (a bit each)
};
// `attachment`: the target's number (its location in the pass).
InPlaceRead read_in_place(std::span<const uint32_t> spirv, uint32_t set, uint32_t binding, uint32_t attachment);

}  // namespace nx::render::detail
