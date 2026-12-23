// spirv_patch.hpp's integer vertex inputs on a hand-made vertex shader (no device): an input an integer format feeds
// is declared an integer vector and each load bitcast to the float the shader reads, or converted for an I2F
// format's input; an input nothing reads goes.
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "spirv_patch.hpp"

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

uint32_t word(uint32_t op, uint32_t count) { return count << 16 | op; }

// in vec4 a (location 0, read), in vec4 b (location 1, not read); main loads a.
std::vector<uint32_t> shader() {
    enum : uint32_t { kVoid = 1, kFn, kFloat, kVec4, kPtr, kA, kB, kMain, kLabel, kLoaded, kBound };
    std::vector<uint32_t> w = {0x07230203, 0x00010000, 0, kBound, 0};
    auto add = [&](uint32_t op, std::initializer_list<uint32_t> operands) {
        w.push_back(word(op, uint32_t(operands.size() + 1)));
        w.insert(w.end(), operands);
    };
    add(17, {1});                         // OpCapability Shader
    add(14, {0, 1});                      // OpMemoryModel Logical GLSL450
    add(15, {0, kMain, 0x6e69616d, 0, kA, kB});  // OpEntryPoint Vertex %main "main" %a %b
    add(71, {kA, 30, 0});                 // OpDecorate %a Location 0
    add(71, {kB, 30, 1});                 // OpDecorate %b Location 1
    add(19, {kVoid});                     // OpTypeVoid
    add(33, {kFn, kVoid});                // OpTypeFunction
    add(22, {kFloat, 32});                // OpTypeFloat 32
    add(23, {kVec4, kFloat, 4});          // OpTypeVector
    add(32, {kPtr, 1, kVec4});            // OpTypePointer Input
    add(59, {kPtr, kA, 1});               // OpVariable Input
    add(59, {kPtr, kB, 1});
    add(54, {kVoid, kMain, 0, kFn});      // OpFunction
    add(248, {kLabel});                   // OpLabel
    add(61, {kVec4, kLoaded, kA});        // OpLoad %vec4 %loaded %a
    add(253, {});                         // OpReturn
    add(56, {});                          // OpFunctionEnd
    return w;
}

// The instructions of a module with opcode `op`.
std::vector<std::span<const uint32_t>> find(const std::vector<uint32_t>& w, uint32_t op) {
    std::vector<std::span<const uint32_t>> out;
    for (size_t at = 5; at < w.size();) {
        const uint32_t count = w[at] >> 16;
        if (!count || at + count > w.size()) break;
        if ((w[at] & 0xFFFF) == op) out.emplace_back(w.data() + at, count);
        at += count;
    }
    return out;
}

}  // namespace

int main() {
    using nx::render::detail::patch_spirv;
    const std::vector<uint32_t> spirv = shader();
    constexpr uint32_t kOpLoad = 61, kOpBitcast = 124, kOpConvertSToF = 111, kOpConvertUToF = 112, kOpTypeInt = 21;

    const auto plain = patch_spirv(spirv, true, {});
    check(!plain.words.empty() && find(plain.words, 59).size() == 1, "an input nothing reads is taken out");
    check(find(plain.words, kOpBitcast).empty(), "a float input is loaded as it is");

    const auto bits = patch_spirv(spirv, true, {}, 1, 0, 0);
    check(bits.integer_inputs == 1, "an integer format's input is declared an integer");
    const auto ints = find(bits.words, kOpTypeInt);
    check(ints.size() == 1 && ints[0][2] == 32 && ints[0][3] == 0, "unsigned: a 32-bit uint type");
    const auto cast = find(bits.words, kOpBitcast);
    check(cast.size() == 1 && cast[0][2] == 10, "its load is bitcast to the float the shader reads (the fetch's bits)");

    const auto converted = patch_spirv(spirv, true, {}, 1, 0, 1);
    const auto to_float = find(converted.words, kOpConvertUToF);
    check(to_float.size() == 1 && to_float[0][2] == 10 && find(converted.words, kOpBitcast).empty(),
          "an unsigned I2F input's load is converted to float, not bitcast");
    const auto loads = find(converted.words, kOpLoad);
    check(loads.size() == 1 && to_float.size() == 1 && loads[0][2] == to_float[0][3], "the conversion takes the load");

    const auto signed_float = patch_spirv(spirv, true, {}, 0, 1, 1);
    const auto sints = find(signed_float.words, kOpTypeInt);
    check(find(signed_float.words, kOpConvertSToF).size() == 1 && sints.size() == 1 && sints[0][3] == 1,
          "a signed I2F input: an int vector converted with OpConvertSToF");

    const auto fragment = patch_spirv(spirv, false, {}, 1, 0, 1);
    check(fragment.integer_inputs == 0, "only a vertex shader's inputs are vertex inputs");

    if (failures) std::printf("%d failed\n", failures);
    return failures ? 1 : 0;
}
