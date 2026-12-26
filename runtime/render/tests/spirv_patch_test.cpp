// spirv_patch.hpp's integer vertex inputs on a hand-made vertex shader (no device): an input an integer format feeds
// is declared an integer vector and each load bitcast to the float the shader reads, or converted for an I2F
// format's input; an input nothing reads goes.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <span>
#include <vector>

#include "../../gpu/tests/alpha_test_spv.inc"
#include "cover.hpp"
#include "spirv_patch.hpp"

namespace {

#include "test_spv.inc"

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

// A block { float clip[8]; float cull[1]; } written through its cull distance alone, in an array of one.
std::vector<uint32_t> clip_shader() {
    enum : uint32_t { kVoid = 1, kFn, kFloat, kUint, kEight, kOne, kZero, kClip, kCull, kBlock, kBlocks, kPtr, kPtrFloat, kOut,
                      kMain, kLabel, kChain, kValue, kBound };
    std::vector<uint32_t> w = {0x07230203, 0x00010000, 0, kBound, 0};
    auto add = [&](uint32_t op, std::initializer_list<uint32_t> operands) {
        w.push_back(word(op, uint32_t(operands.size() + 1)));
        w.insert(w.end(), operands);
    };
    add(17, {1}), add(14, {0, 1}), add(15, {0, kMain, 0x6e69616d, 0, kOut});
    add(72, {kBlock, 0, 11, 3}), add(72, {kBlock, 1, 11, 4});  // OpMemberDecorate BuiltIn ClipDistance, CullDistance
    add(19, {kVoid}), add(33, {kFn, kVoid}), add(22, {kFloat, 32}), add(21, {kUint, 32, 0});
    add(43, {kUint, kEight, 8}), add(43, {kUint, kOne, 1}), add(43, {kUint, kZero, 0});
    add(28, {kClip, kFloat, kEight}), add(28, {kCull, kFloat, kOne});
    add(30, {kBlock, kClip, kCull}), add(28, {kBlocks, kBlock, kOne});
    add(32, {kPtr, 3, kBlocks}), add(32, {kPtrFloat, 3, kFloat}), add(59, {kPtr, kOut, 3});
    add(43, {kFloat, kValue, 0x3f800000});
    add(54, {kVoid, kMain, 0, kFn}), add(248, {kLabel});
    add(65, {kPtrFloat, kChain, kOut, kZero, kOne, kZero});  // out[0].cull[0]
    add(62, {kChain, kValue}), add(253, {}), add(56, {});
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

// What a draw covers (cover.hpp), on a target of 64 x 32.
void covering() {
    using nx::render::detail::covers;
    using nx::render::detail::PositionCode;
    using Point = std::array<float, 4>;
    PositionCode code{kFlatVert};
    const float in[] = {1, 2, 3, 4};
    check(code.known() && code.inputs().size() == 4 && code.inputs()[1] == PositionCode::Input{0, 1} && code.run(in, {}) == Point{1, 2, 3, 4},
          "a vertex shader that hands its position on");
    check(!PositionCode{kFlatFrag}.known(), "a fragment shader has no position");
    bool sound = true;
    for (size_t k = 0; k < std::size(kFlatVert); ++k)  // (damaged anywhere: some answer, no crash)
        for (const uint32_t w : {0u, 0xFFFFFFFFu, 0x00020000u, uint32_t(kFlatVert[k] ^ 1)}) {
            std::vector<uint32_t> damaged(std::begin(kFlatVert), std::end(kFlatVert));
            damaged[k] = w;
            PositionCode c{damaged};
            sound = sound && c.inputs().size() <= 32;
        }
    check(sound, "a damaged vertex shader");

    const VkViewport down{0, 0, 64, 32, 0, 1}, up{0, 32, 64, -32, 0, 1};
    const auto over = [&](std::vector<Point> p, VkCullModeFlags cull = VK_CULL_MODE_NONE, VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE,
                          const VkViewport* v = nullptr) { return covers(p, v ? *v : down, 64, 32, false, cull, front); };
    const Point a{-1, -1, 0, 1}, b{1, -1, 0, 1}, c{1, 1, 0, 1}, d{-1, 1, 0, 1};
    check(over({{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}}), "one large triangle covers");
    check(!over({{-1, -1, 0, 1}, {2.9f, -1, 0, 1}, {-1, 2.9f, 0, 1}}), "one a little too small doesn't");
    check(over({a, b, c, a, c, d}) && over({a, b, c, d, a, c}) && over({c, b, a, a, c, d}), "two triangles of a square cover");
    check(!over({a, b, c}) && !over({a, b, c, a, b, d}) && !over({a, b, c, a, b, c}), "half of it, or two that overlap, don't");
    check(!over({a, b, c, a, {1, 1.0001f, 0, 1}, d}), "two that don't quite share the edge don't");
    check(!over({a, b, c, a, c, {-0.98f, 1, 0, 1}}), "one with a corner missing doesn't");
    // a, b, c turn clockwise on the screen here (y goes down): the back of what counts as front counter-clockwise.
    check(over({a, b, c, a, c, d}, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_CLOCKWISE) && !over({a, b, c, a, c, d}, VK_CULL_MODE_BACK_BIT) &&
              over({a, b, c, a, c, d}, VK_CULL_MODE_FRONT_BIT) && !over({a, b, c, a, c, d}, VK_CULL_MODE_FRONT_AND_BACK),
          "culled triangles cover nothing");
    check(over({a, b, c, a, c, d}, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE, &up), "a viewport upside down turns them round");
    check(!over({{-1, -1, 2, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}}) && !over({{-1, -1, -0.5f, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}}) &&
              !over({{-1, -1, 0, -1}, {3, -1, 0, 1}, {-1, 3, 0, 1}}) && !over({{NAN, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}}),
          "a corner cut off, behind, or no number: not known");
}

// A shader that reads a target where it draws, as one that reads it in place.
void in_place() {
    using nx::render::detail::own_pixel;
    using nx::render::detail::read_in_place;
    check(own_pixel(kPlaceVert, 0), "an output that is the place in the window");
    check(!own_pixel(kPlaceVert, 1) && !own_pixel(kFlatVert, 0) && !own_pixel(kPlaceFrag, 0), "one that isn't, or isn't there");
    const auto r = read_in_place(kPlaceFrag, 2, 256, 3);
    check(!r.words.empty() && r.location == 0 && r.uniform_set == 0 && r.uniform_binding == 22 && r.offsets[0] == 16 && r.offsets[1] == 20 && r.channels == 1,
          "a fragment shader that reads there: what it adds to the place, and the channel it looks at");
    const auto images = find(r.words, 25), reads = find(r.words, 98), decorations = find(r.words, 71);
    check(images.size() == 1 && images[0][3] == 6 && images[0][7] == 2 && reads.size() == 1 && find(r.words, 87).empty() && find(r.words, 27).empty(),
          "its texture is the target itself, read and not sampled");
    check(std::ranges::count_if(decorations, [](const auto& d) { return d.size() == 4 && d[2] == 43 && d[3] == 3; }) == 1, "the third one of the pass");
    check(read_in_place(kPlaceFrag, 2, 257, 3).words.empty() && read_in_place(kTexturedFrag, 2, 256, 3).words.empty() &&
              read_in_place(kFlatFrag, 2, 256, 3).words.empty() && read_in_place(kPlaceVert, 2, 256, 3).words.empty(),
          "any other shader is left alone");
    bool sound = true;
    for (size_t k = 0; k < std::size(kPlaceFrag); ++k)  // (damaged anywhere: some answer, no crash)
        for (const uint32_t w : {0u, 0xFFFFFFFFu, 0x00020000u, uint32_t(kPlaceFrag[k] ^ 1)}) {
            std::vector<uint32_t> damaged(std::begin(kPlaceFrag), std::end(kPlaceFrag));
            damaged[k] = w;
            sound = sound && read_in_place(damaged, 2, 256, 3).words.size() < 2 * std::size(kPlaceFrag);
        }
    for (size_t k = 0; k < std::size(kPlaceVert); ++k) {
        std::vector<uint32_t> damaged(std::begin(kPlaceVert), std::end(kPlaceVert));
        damaged[k] ^= 1;
        (void)own_pixel(damaged, 0);
    }
    check(sound, "a damaged one");
}

}  // namespace

int main() {
    covering();
    in_place();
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

    // A fragment input the stage before doesn't write holds (0,0,0,1), as on the console.
    const auto fixed = patch_spirv(spirv, false, {}, 0, 0, 0, 1);
    const auto variables = find(fixed.words, 59);
    const auto composites = find(fixed.words, 44);
    const auto entry = find(fixed.words, 15);
    check(fixed.fixed_inputs == 1 && variables.size() == 2 && composites.size() == 1 && composites[0].size() == 7,
          "an unwritten fragment input becomes a variable with a value");
    size_t own = 0, inputs = 0;
    for (const auto& v : variables) {
        if (v[3] == 6 && v.size() == 5 && !composites.empty() && v[4] == composites[0][2]) ++own;
        if (v[3] == 1) ++inputs;
    }
    check(own == 1 && inputs == 1 && entry.size() == 1 && entry[0].size() == 6 && find(fixed.words, 71).size() == 1,
          "the other input stays, the interface and the location of the first are gone");
    if (composites.size() == 1 && composites[0].size() == 7) {
        const auto value = [&](uint32_t id) {
            for (const auto& c : find(fixed.words, 43))
                if (c[2] == id) return c[3];
            return ~0u;
        };
        check(value(composites[0][3]) == 0 && value(composites[0][4]) == 0 && value(composites[0][5]) == 0 &&
                  value(composites[0][6]) == 0x3F800000, "the value is (0,0,0,1)");
    }
    check(patch_spirv(spirv, false, {}, 0, 0, 0, 4).words.empty(), "a location the shader doesn't read changes nothing");
    check(patch_spirv(spirv, true, {}, 0, 0, 0, 1).fixed_inputs == 0, "a vertex shader's inputs are the attributes'");

    const auto clip = patch_spirv(clip_shader(), false, {});
    check(clip.clip_trimmed && !patch_spirv(clip_shader(), false, {8, 8, 9}).clip_trimmed,
          "a clip distance nothing writes is cut to one where the device allows eight in all");

    // For draws without an alpha test: the test's discard and a shader's own copy of its depth go.
    const auto has = [](std::span<const uint32_t> words, uint32_t opcode, uint32_t operand = ~0u) {
        for (size_t at = 5; at < words.size() && words[at] >> 16; at += words[at] >> 16)
            if ((words[at] & 0xFFFF) == opcode &&
                (operand == ~0u || std::ranges::contains(words.subspan(at + 1, (words[at] >> 16) - 1), operand)))
                return true;
        return false;
    };
    constexpr uint32_t kKill = 252, kExecutionMode = 16, kDepthReplacing = 12, kStore = 62;
    const auto for_plain = [](std::span<const uint32_t> words) { return patch_spirv(words, false, {}, 0, 0, 0, 0, true); };
    const auto untested = for_plain(kAlphaTestFrag);
    check(has(kAlphaTestFrag, kKill) && untested.no_alpha_test && !untested.own_depth && !untested.words.empty() && !has(untested.words, kKill),
          "plain: the alpha test's discard goes");
    check(!patch_spirv(kAlphaTestFrag, false, {}).no_alpha_test && !patch_spirv(kAlphaTestVert, true, {}, 0, 0, 0, 0, true).no_alpha_test,
          "plain: only where asked for, and in fragment shaders");
    const auto given = for_plain(kOwnDepthFrag);
    check(has(kOwnDepthFrag, kExecutionMode, kDepthReplacing) && given.own_depth && !given.no_alpha_test &&
              !has(given.words, kExecutionMode, kDepthReplacing) && has(given.words, kStore),
          "plain: a depth that is the fragment's own isn't written, the colour is");
    std::vector<uint32_t> other(std::begin(kOwnDepthFrag), std::end(kOwnDepthFrag));
    bool turned = false;  // (gl_FragCoord.w in place of .z: a depth of the shader's making stays)
    for (size_t at = 5; at < other.size(); at += other[at] >> 16)
        if (!turned && (other[at] & 0xFFFF) == 43 && other[at] >> 16 == 4 && other[at + 3] == 2) other[at + 3] = 3, turned = true;
    check(turned && !for_plain(other).own_depth, "plain: any other depth stays");
    check(!for_plain(kFlatFrag).no_alpha_test && for_plain(kFlatFrag).words.empty(), "plain: nothing to take out, nothing changed");

    // How far a shader reads into its uniform buffers.
    using nx::render::detail::uniform_reach;
    const auto flat = uniform_reach(kFlatFrag);
    check(flat.size() == 1 && flat[0].set == 0 && flat[0].binding == 22 && flat[0].bytes == 16, "one vector is 16 bytes");
    const auto banks = uniform_reach(kBanksFrag);
    const auto reach = [&](uint32_t binding) {
        const auto it = std::ranges::find(banks, binding, &nx::render::detail::UniformReach::binding);
        return it == banks.end() ? 0u : it->bytes;
    };
    check(banks.size() == 2 && reach(19) == 0x51 * 16 + 12 && reach(21) == 2 * 16 + 4, "as far as the last word named");
    // (An index that is no constant: the array's whole length.)
    std::vector<uint32_t> unknown(std::begin(kBanksFrag), std::end(kBanksFrag));
    for (size_t at = 5; at < unknown.size(); at += unknown[at] >> 16)
        if ((unknown[at] & 0xFFFF) == 43 && unknown[at] >> 16 == 4 && unknown[at + 3] == 0x51) unknown[at] = 4u << 16 | 50;  // OpSpecConstant
    const auto whole = uniform_reach(unknown);
    check(whole.size() == 2 && std::max(whole[0].bytes, whole[1].bytes) == 128 * 16, "indexed by what isn't known: all of it");

    // By its samplers alone, or by a texel's place, a gather or a question of the size as well.
    std::vector<uint32_t> asks(std::begin(kTexturedFrag), std::end(kTexturedFrag));
    check(nx::render::detail::samples_only(asks), "a shader that only samples");
    for (const uint32_t op : {95u, 96u, 97u, 98u, 103u, 104u, 105u, 106u, 313u}) {
        auto reads = asks;
        reads.insert(reads.end(), {5u << 16 | op, 1, 2, 3, 4});
        check(!nx::render::detail::samples_only(reads), "a shader that reads or asks otherwise");
    }

    // Damaged modules (a shader pack with a bad sector): an answer for each, whatever its words say.
    uint64_t state = 0x9E3779B97F4A7C15ull;
    const auto any = [&](size_t below) {
        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        return size_t(state >> 16) % below;
    };
    size_t edited = 0;
    for (int round = 0; round < 60000; ++round) {
        std::vector<uint32_t> damaged = round & 1 ? clip_shader() : shader();
        if (round % 8 == 6) damaged.assign(std::begin(kBanksFrag), std::end(kBanksFrag));
        if (round % 8 == 7) damaged.assign(std::begin(kAlphaTestFrag), std::end(kAlphaTestFrag));
        if (round % 8 == 3) damaged.assign(std::begin(kOwnDepthFrag), std::end(kOwnDepthFrag));
        for (size_t times = 1 + any(3); times; --times) {
            uint32_t& w = damaged[any(damaged.size())];
            switch (any(5)) {
            case 0: w ^= 1u << any(32); break;
            case 1: w = uint32_t(any(24)); break;  // (another id, mostly)
            case 2: w = ~0u; break;
            case 3: w += 1; break;
            case 4: damaged.resize(1 + any(damaged.size())); break;
            }
        }
        damaged.shrink_to_fit();
        (void)uniform_reach(damaged);
        (void)nx::render::detail::samples_only(damaged);
        edited += !patch_spirv(damaged, round % 4 < 3, {}, 1, 2, uint32_t(any(4)), uint32_t(any(4)), round % 4 == 3).words.empty();
    }
    check(edited > 1000, "damaged modules are edited or left, without a crash or a hang");

    if (failures) std::printf("%d failed\n", failures);
    return failures ? 1 : 0;
}
