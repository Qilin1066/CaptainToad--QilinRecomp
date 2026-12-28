// The dynamic state delta (dynamic_state.hpp).
#include "dynamic_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace nx::render::detail {

namespace {

template <class T>
bool differs(const T& a, const T& b) {
    return std::memcmp(&a, &b, sizeof a) != 0;
}

// The bytes [from, to) of both, in place: a word loop without a branch the compiler widens, where the C library's memcmp
// may go byte by byte.
template <size_t from, size_t to>
bool same_words(const DynamicValues& a, const DynamicValues& b) {
    static_assert(from % 4 == 0 && to % 4 == 0 && from < to && to <= sizeof(DynamicValues));
    const char* x = reinterpret_cast<const char*>(&a) + from;
    const char* y = reinterpret_cast<const char*>(&b) + from;
    uint32_t d = 0;
    for (size_t k = 0; k < to - from; k += 4) {
        uint32_t p, q;
        std::memcpy(&p, x + k, 4);
        std::memcpy(&q, y + k, 4);
        d |= p ^ q;
    }
    return d == 0;
}
template <size_t from, size_t to>
void copy_words(DynamicValues& to_values, const DynamicValues& v) {
    std::memcpy(reinterpret_cast<char*>(&to_values) + from, reinterpret_cast<const char*>(&v) + from, to - from);
}
// The values' three parts: Vulkan 1.3's states, those of the pipeline's key, the vertex streams'.
constexpr size_t kKeyPart = offsetof(DynamicValues, color_count), kScalarPart = offsetof(DynamicValues, logic_enable),
                 kVertexPart = offsetof(DynamicValues, attribs);

uint32_t apply_blend(VkCommandBuffer cmd, const DynamicValues& current, DynamicValues& last, bool all,
                     uint64_t* blend_slots_skipped) {
    const uint32_t count = current.color_count;
    const uint32_t common = all ? 0 : std::min(count, last.color_count);
    // The prefix still has valid Vulkan state when the attachment count changes.
    // Initialize newly exposed slots even if their bytes match an older pass's values.
    const uint32_t new_slots = (1u << count) - (1u << common);
    uint32_t enable = new_slots, equation = new_slots, mask = new_slots;
    if (common && std::memcmp(current.blend, last.blend, common * sizeof(current.blend[0]))) {
        for (uint32_t k = 0; k < common; ++k) {
            const DynamicValues::Blend& b = current.blend[k];
            const DynamicValues::Blend& p = last.blend[k];
            enable |= uint32_t(b.enable != p.enable) << k;
            equation |= uint32_t(b.src_rgb != p.src_rgb || b.dst_rgb != p.dst_rgb || b.op_rgb != p.op_rgb ||
                                 b.src_a != p.src_a || b.dst_a != p.dst_a || b.op_a != p.op_a) << k;
            mask |= uint32_t(b.mask != p.mask) << k;
        }
    }
    last.color_count = count;
    uint32_t commands = 0;
    const auto send = [&](uint32_t slots, auto set, auto value) {
        if (!slots) return;
        const auto first = static_cast<uint32_t>(std::countr_zero(slots));
        const uint32_t length = std::bit_width(slots) - first;
        std::array<decltype(value(current.blend[0])), 8> values;
        for (uint32_t k = 0; k < length; ++k) values[k] = value(current.blend[first + k]);
        set(cmd, first, length, values.data());
        if (blend_slots_skipped) *blend_slots_skipped += count - length;
        ++commands;
    };
    send(enable, vkCmdSetColorBlendEnableEXT, [](const auto& b) { return b.enable; });
    send(equation, vkCmdSetColorBlendEquationEXT, [](const auto& b) {
        return VkColorBlendEquationEXT{VkBlendFactor(b.src_rgb), VkBlendFactor(b.dst_rgb), VkBlendOp(b.op_rgb),
                                       VkBlendFactor(b.src_a), VkBlendFactor(b.dst_a), VkBlendOp(b.op_a)};
    });
    send(mask, vkCmdSetColorWriteMaskEXT, [](const auto& b) { return b.mask; });
    if (commands) std::memcpy(last.blend, current.blend, count * sizeof(current.blend[0]));
    return commands;
}

bool same_vertex_input(const DynamicValues& current, const DynamicValues& last) {
    if (current.attrib_slots != last.attrib_slots || current.bindings != last.bindings ||
        ((current.instanced ^ last.instanced) & current.bindings))
        return false;
    for (uint32_t remaining = current.attrib_slots; remaining; remaining &= remaining - 1) {
        const auto slot = std::countr_zero(remaining);
        if (differs(current.attribs[slot], last.attribs[slot])) return false;
    }
    for (uint32_t remaining = current.bindings; remaining; remaining &= remaining - 1) {
        const auto binding = std::countr_zero(remaining);
        if (current.strides[binding] != last.strides[binding]) return false;
    }
    return true;
}

}  // namespace

uint32_t DynamicCaps::bits() const {
    return uint32_t(blend) | uint32_t(logic) << 1 | uint32_t(polygon) << 2 | uint32_t(alpha_to_coverage) << 3 |
           uint32_t(clip) << 4 | uint32_t(topology) << 5 | uint32_t(vertex_input) << 6;
}

uint32_t DynamicCaps::commands() const {
    return DynamicStates::kCommands + (blend ? 3 : 0) + (logic ? 2 : 0) + uint32_t(polygon) +
           uint32_t(alpha_to_coverage) + uint32_t(clip) + uint32_t(vertex_input);
}

DynamicCaps dynamic_caps(const qilin::host::Gpu& g, bool allowed) {
    DynamicCaps c;
    c.bias_unorm = g.depth_bias_unorm;
    c.bias_exact = g.depth_bias_unorm && g.depth_bias_exact;
    if (!allowed) return c;
    c.blend = g.dynamic_blend;
    c.logic = g.dynamic_logic;
    c.polygon = g.dynamic_polygon_mode;
    c.alpha_to_coverage = g.dynamic_alpha_to_coverage;
    c.clip = g.dynamic_clip_negative_one;
    c.topology = g.dynamic_topology_unrestricted;
    c.vertex_input = g.dynamic_vertex_input;
    return c;
}

uint32_t unorm_depth_bits(uint32_t nvn_format) {
    switch (nvn_format) {
        case 0x32: return 16;           // DEPTH16
        case 0x33: case 0x35: return 24;  // DEPTH24, DEPTH24_STENCIL8
        default: return 0;
    }
}

DepthBiasUnits depth_bias_units(float units, uint32_t guest_bits, bool host_float, bool force_unorm) {
    DepthBiasUnits out;
    out.constant = units;
    if (!host_float || guest_bits == 0 || guest_bits > 24) return out;
    if (guest_bits != 24) out.constant = std::ldexp(units, int(24 - guest_bits));  // scale the console's steps to 2^-24
    out.force_unorm = force_unorm;
    return out;
}

uint32_t DynamicStates::apply(VkCommandBuffer cmd, const DynamicValues& v, uint64_t key, uint64_t* stencil_merges,
                              uint64_t* vertex_slots_skipped, uint64_t* blend_slots_skipped) {
    const bool all = !valid_;
    const DynamicValues& o = last_;
    uint32_t n = 0;
    auto changed = [&](const auto& a, const auto& b) {
        if (all || differs(a, b)) return ++n, true;
        return false;
    };
    // (Most draws in a row change none of these, and what isn't changed isn't written again.)
    if (all || !same_words<0, kKeyPart>(v, o)) {
        if (changed(v.viewport, o.viewport)) vkCmdSetViewport(cmd, 0, 1, &v.viewport);
        if (changed(v.scissor, o.scissor)) vkCmdSetScissor(cmd, 0, 1, &v.scissor);
        if (changed(v.line_width, o.line_width)) vkCmdSetLineWidth(cmd, v.line_width);
        if (all || differs(v.bias_constant, o.bias_constant) || differs(v.bias_clamp, o.bias_clamp) ||
            differs(v.bias_slope, o.bias_slope) || v.bias_unorm != o.bias_unorm) {
            ++n;
            if (caps_.bias_unorm) {
                // The representation is given with each constant: forced UNORM steps for a fallback float attachment,
                // the format's own otherwise (the console's float depth counts in float steps too).
                VkDepthBiasRepresentationInfoEXT representation{};
                representation.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT;
                representation.depthBiasRepresentation = v.bias_unorm
                                                             ? VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT
                                                             : VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORMAT_EXT;
                representation.depthBiasExact = v.bias_unorm && caps_.bias_exact ? VK_TRUE : VK_FALSE;
                VkDepthBiasInfoEXT info{};
                info.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT;
                info.pNext = &representation;
                info.depthBiasConstantFactor = v.bias_constant;
                info.depthBiasClamp = v.bias_clamp;
                info.depthBiasSlopeFactor = v.bias_slope;
                vkCmdSetDepthBias2EXT(cmd, &info);
            } else {
                vkCmdSetDepthBias(cmd, v.bias_constant, v.bias_clamp, v.bias_slope);
            }
        }
        if (changed(v.blend_constants, o.blend_constants)) vkCmdSetBlendConstants(cmd, v.blend_constants);
        const auto stencil_faces = [&](const auto& values, const auto& previous, const auto& set) {
            const bool front = all || differs(values[0], previous[0]);
            const bool back = all || differs(values[1], previous[1]);
            if (front && back && !differs(values[0], values[1])) {
                set(VK_STENCIL_FACE_FRONT_AND_BACK, values[0]);
                ++n;
                if (stencil_merges) ++*stencil_merges;
                return;
            }
            if (front) set(VK_STENCIL_FACE_FRONT_BIT, values[0]), ++n;
            if (back) set(VK_STENCIL_FACE_BACK_BIT, values[1]), ++n;
        };
        stencil_faces(v.compare_mask, o.compare_mask, [&](auto face, uint32_t value) { vkCmdSetStencilCompareMask(cmd, face, value); });
        stencil_faces(v.write_mask, o.write_mask, [&](auto face, uint32_t value) { vkCmdSetStencilWriteMask(cmd, face, value); });
        stencil_faces(v.reference, o.reference, [&](auto face, uint32_t value) { vkCmdSetStencilReference(cmd, face, value); });
        if (changed(v.cull, o.cull)) vkCmdSetCullMode(cmd, VkCullModeFlags(v.cull));
        if (changed(v.front_face, o.front_face)) vkCmdSetFrontFace(cmd, VkFrontFace(v.front_face));
        if (changed(v.topology, o.topology)) vkCmdSetPrimitiveTopology(cmd, VkPrimitiveTopology(v.topology));
        if (changed(v.depth_test, o.depth_test)) vkCmdSetDepthTestEnable(cmd, v.depth_test);
        if (changed(v.depth_write, o.depth_write)) vkCmdSetDepthWriteEnable(cmd, v.depth_write);
        if (changed(v.depth_compare, o.depth_compare)) vkCmdSetDepthCompareOp(cmd, VkCompareOp(v.depth_compare));
        if (changed(v.bounds_test, o.bounds_test)) vkCmdSetDepthBoundsTestEnable(cmd, v.bounds_test);
        if (changed(v.stencil_test, o.stencil_test)) vkCmdSetStencilTestEnable(cmd, v.stencil_test);
        stencil_faces(v.stencil_op, o.stencil_op, [&](auto face, const auto& op) {
            vkCmdSetStencilOp(cmd, face, VkStencilOp(op[0]), VkStencilOp(op[1]), VkStencilOp(op[2]), VkCompareOp(op[3]));
        });
        if (changed(v.bias_enable, o.bias_enable)) vkCmdSetDepthBiasEnable(cmd, v.bias_enable);
        if (changed(v.discard, o.discard)) vkCmdSetRasterizerDiscardEnable(cmd, v.discard);
        if (changed(v.restart, o.restart)) vkCmdSetPrimitiveRestartEnable(cmd, v.restart);
        copy_words<0, kKeyPart>(last_, v);
    }

    // The device's further dynamic states: what the pipeline's key holds, the same for most draws in a row.
    const bool same_key = key && key == last_key_;
    last_key_ = key;
    if (!all && same_key) return n;
    if (caps_.blend) n += apply_blend(cmd, v, last_, all, blend_slots_skipped);
    if (pipeline_state_ && (all || !same_words<kScalarPart, kVertexPart>(v, o))) {
        if (caps_.logic) {
            if (changed(v.logic_enable, o.logic_enable)) vkCmdSetLogicOpEnableEXT(cmd, v.logic_enable);
            if (changed(v.logic_op, o.logic_op)) vkCmdSetLogicOpEXT(cmd, VkLogicOp(v.logic_op));
        }
        if (caps_.polygon && changed(v.polygon_mode, o.polygon_mode))
            vkCmdSetPolygonModeEXT(cmd, VkPolygonMode(v.polygon_mode));
        if (caps_.alpha_to_coverage && changed(v.alpha_to_coverage, o.alpha_to_coverage))
            vkCmdSetAlphaToCoverageEnableEXT(cmd, v.alpha_to_coverage);
        if (caps_.clip && changed(v.negative_one_to_one, o.negative_one_to_one))
            vkCmdSetDepthClipNegativeOneToOneEXT(cmd, v.negative_one_to_one);
        copy_words<kScalarPart, kVertexPart>(last_, v);
    }
    if (!caps_.vertex_input) {
        valid_ = true;
        return n;
    }
    if (!all) {
        if (vertex_slots_skipped) *vertex_slots_skipped += 32 + 17 - std::popcount(v.attrib_slots) - std::popcount(v.bindings);
        if (same_vertex_input(v, o)) return n;
    }
    std::array<VkVertexInputBindingDescription2EXT, 17> bindings;
    std::array<VkVertexInputAttributeDescription2EXT, 32> attribs;
    uint32_t nb = 0, na = 0;
    for (uint32_t remaining = v.bindings; remaining; remaining &= remaining - 1) {
        const uint32_t b = std::countr_zero(remaining);
        const VkVertexInputRate rate = (v.instanced >> b & 1) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        bindings[nb++] = {VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, nullptr, b, v.strides[b], rate, 1};
        last_.strides[b] = v.strides[b];
    }
    for (uint32_t remaining = v.attrib_slots; remaining; remaining &= remaining - 1) {
        const auto l = static_cast<uint32_t>(std::countr_zero(remaining));
        const DynamicValues::Attrib& a = v.attribs[l];
        attribs[na++] = {VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, nullptr, l, a.binding, VkFormat(a.format), a.offset};
        last_.attribs[l] = a;
    }
    vkCmdSetVertexInputEXT(cmd, nb, bindings.data(), na, attribs.data());
    // The masks make cached values in inactive slots immaterial. A newly active slot
    // changes a mask and is always written before it is compared again.
    last_.attrib_slots = v.attrib_slots;
    last_.bindings = v.bindings;
    last_.instanced = v.instanced;
    valid_ = true;
    return n + 1;
}

}  // namespace nx::render::detail
