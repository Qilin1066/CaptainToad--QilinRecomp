// Whether a draw covers a pass's whole area, worked out before it is recorded (no device): the first draw of a bloom's,
// a composition's or the last pass is a triangle or two over everything, and a GPU that draws in tiles then needn't load
// what they hide. Only what is certain counts: a vertex shader whose position is plain arithmetic on its inputs and uniform
// buffers, and one triangle, or two that share an edge, over every pixel's centre with room to spare. Everything else: no.
//
// And whether a draw samples a target of the pass's size at its own pixel only (own_pixel): such a one can read the target
// in place, without the pass ending (Replayer::reads_in_place).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "qilin/host/vulkan.hpp"

namespace nx::render::detail {

// A vertex shader's gl_Position as steps on numbers (clip space as the shader leaves it: kDepthRemapSpecId's step, off).
class PositionCode {
public:
    PositionCode() = default;
    // `beside`: the location of an output whose x and y are worked out too (not known(): what they come from isn't plain).
    explicit PositionCode(std::span<const uint32_t> spirv, uint32_t beside = UINT32_MAX);
    bool known() const { return known_; }

    struct Input {
        uint32_t location = 0, component = 0;
        bool operator==(const Input&) const = default;
    };
    struct Uniform {
        uint32_t set = 0, binding = 0, offset = 0;  // a float `offset` bytes into the buffer
        bool operator==(const Uniform&) const = default;
    };
    std::span<const Input> inputs() const { return inputs_; }
    std::span<const Uniform> uniforms() const { return uniforms_; }
    // Of a vertex: the values of inputs() and uniforms(), in their order.
    std::array<float, 4> run(std::span<const float> inputs, std::span<const float> uniforms);
    std::array<float, 2> beside() const { return {values_[beside_[0]], values_[beside_[1]]}; }  // of the last vertex run

private:
    enum class Do : uint8_t { constant, input, uniform, negate, add, subtract, multiply, divide, fma, less, greater, less_equal, greater_equal, equal, select };
    struct Step {
        Do what = Do::constant;
        uint32_t a = 0, b = 0, c = 0;  // steps before it; of an input or a uniform, a: its place
        float value = 0;
    };
    friend struct PositionReader;
    std::vector<Step> steps_;
    std::vector<float> values_;
    std::vector<Input> inputs_;
    std::vector<Uniform> uniforms_;
    std::array<uint32_t, 4> out_{};
    std::array<uint32_t, 2> beside_{};
    bool known_ = false;
};

// Whether a vertex shader's output at `location` is the place in the window of the vertex, 0 to 1 from the top left: over a
// viewport that is the whole target, and between vertices in front of the camera, that is each pixel's own place. And whether
// the position's w is even in the vertex's inputs (a sum of each by a factor), which makes "in front" quick to tell.
bool own_pixel(std::span<const uint32_t> vertex_spirv, uint32_t location);

// A fragment shader that does nothing but look one texture up at the place an input holds, and write what it finds: where
// that input is, and the texture. (Its alpha test isn't looked at: the caller sees to it that there is none.)
struct PlainCopy {
    uint32_t location = 0, set = 0, binding = 0;
};
std::optional<PlainCopy> plain_copy(std::span<const uint32_t> fragment_spirv);

// Whether the triangles (three clip positions each) cover the centre of every pixel of `width` x `height`. `minus_w`: clip
// depth goes from -w, not 0.
bool covers(std::span<const std::array<float, 4>> positions, const VkViewport& viewport, uint32_t width, uint32_t height,
            bool minus_w, VkCullModeFlags cull, VkFrontFace front);

}  // namespace nx::render::detail
