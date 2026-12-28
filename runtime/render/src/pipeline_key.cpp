// Pipeline keys from draw state (pipeline_key.hpp).
#include "pipeline_key.hpp"

#include <bit>
#include <cstring>

namespace nx::render::detail {

namespace {
// A vertex format's numeric type as the shader reads it: 1 unsigned integer, 2 signed integer, 0 float (the
// normalized and scaled formats included).
int integer_class(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8G8B8_UINT:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_B8G8R8A8_UINT:
        case VK_FORMAT_A8B8G8R8_UINT_PACK32:
        case VK_FORMAT_A2R10G10B10_UINT_PACK32:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16G16_UINT:
        case VK_FORMAT_R16G16B16_UINT:
        case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32B32A32_UINT: return 1;
        case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8_SINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_B8G8R8A8_SINT:
        case VK_FORMAT_A8B8G8R8_SINT_PACK32:
        case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32A32_SINT: return 2;
        default: return 0;
    }
}

// NVN's integer-to-float vertex formats (R8_UI2F 0x51 .. RGBA32_I2F 0x68, RGB10A2_UI2F 0x6b and _I2F 0x6c): the
// fetch converts the integer to a float, as Vulkan's USCALED / SSCALED formats do.
bool i2f_format(uint32_t nvn) { return (nvn >= 0x51 && nvn <= 0x68) || nvn == 0x6b || nvn == 0x6c; }

constexpr uint32_t kDummyBinding = 16;  // vertex binding of the zero buffer: inputs no attribute feeds (draw.cpp)

}  // namespace

VkPrimitiveTopology topology_class(VkPrimitiveTopology t) {
    switch (t) {
        case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
        case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
        case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
        case 1: return VK_BLEND_FACTOR_ZERO;
        case 3: return VK_BLEND_FACTOR_SRC_COLOR;
        case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_DST_ALPHA;
        case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9: return VK_BLEND_FACTOR_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
        case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
        case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp blend_op(uint32_t e) {
    switch (e) {
        case 2: return VK_BLEND_OP_SUBTRACT;
        case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 4: return VK_BLEND_OP_MIN;
        case 5: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

TargetFormats predict_targets(const PipelineDesc& d, const qilin::host::Gpu& g) {
    // As Replayer::use() makes a texture (its format, else the fallback, else RGBA8 for colour) and begin_pass() takes
    // it (only with the attachment usage make_image() could give it).
    TargetFormats t;
    auto pick = [&](uint32_t nvn, bool depth_slot, size_t slot) {
        if (!nvn) return;
        const HostFormat hf = host_format(nvn);
        VkFormat f = hf.vk;
        auto features = optimal_features(g, f);
        if (!features) {
            const VkFormat fb = fallback_format(f);
            if (fb != VK_FORMAT_UNDEFINED) {
                features = optimal_features(g, fb);
                if (features) f = fb;
            }
            if (!features && hf.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                f = VK_FORMAT_R8G8B8A8_UNORM;
                features = optimal_features(g, f);
            }
        }
        const bool color = hf.aspect == VK_IMAGE_ASPECT_COLOR_BIT || f == VK_FORMAT_R8G8B8A8_UNORM;
        const VkFormatFeatureFlags need =
            color ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if (color == depth_slot || !(features & need)) return;
        t.formats[slot] = f;
        t.slots |= 1u << slot;
    };
    for (size_t k = 0; k < 8; ++k) pick(d.color_nvn[k], false, k);
    pick(d.depth_nvn, true, 8);
    t.samples = sample_bits(d.samples);
    return t;
}

uint32_t written_targets(uint32_t masks, uint32_t outputs) {
    const auto any_channel = [](uint32_t nibbles) {
        nibbles |= nibbles >> 2;
        return (nibbles | (nibbles >> 1)) & 0x11111111u;
    };
    // A mask and an output only have to share a target. Their channel bits can differ.
    uint32_t targets = any_channel(masks);
    if (outputs) targets &= any_channel(outputs);
    // Gather adjacent nibbles into pairs, then pairs into groups of four, then eight.
    targets = (targets | (targets >> 3)) & 0x03030303u;
    targets = (targets | (targets >> 6)) & 0x000F000Fu;
    return (targets | (targets >> 12)) & 0xFFu;
}

uint32_t attachment_writes(uint32_t masks, uint32_t outputs, uint32_t slots, bool independent_blend) {
    const uint32_t colors = slots & 0xFF;
    if (independent_blend) return written_targets(masks, outputs) & colors;
    // The pipeline copies the first occupied target's write mask to every slot.
    // An open mask can affect a target even when the shader doesn't declare that output.
    if (!colors) return 0;
    return (masks >> (4 * std::countr_zero(colors)) & 0xF) ? colors : 0;
}

KeyResult make_key(const PipelineDesc& d, const TargetFormats& t, uint64_t program_lo, uint64_t program_hi,
                   uint32_t vs_input_mask, uint32_t outputs, const qilin::host::Gpu& g) {
    KeyResult r;
    PipelineKey& key = r.key;
    std::memset(static_cast<void*>(&key), 0, sizeof key);
    key.program = program_lo, key.program_hi = program_hi;
    const uint32_t colors = t.slots & 0xFFu;
    const auto blend_at = [&](uint32_t k, uint32_t mask) -> PipelineKey::Blend {
        // A target that doesn't blend has no factors or equations in its key.
        if (!mask || !(d.blend_enable >> k & 1) ||
            !(optimal_features(g, t.formats[k]) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
            return {0, 0, 0, 0, 0, 0, 0, mask};
        const PipelineDesc::Blend& b = d.blend[k];
        return {1, b.src_rgb, b.dst_rgb, b.src_a, b.dst_a, b.eq_rgb, b.eq_a, mask};
    };
    for (uint32_t remaining = colors; remaining; remaining &= remaining - 1) {
        const auto k = static_cast<uint32_t>(std::countr_zero(remaining));
        key.color_formats[k] = uint32_t(t.formats[k]);
        if (g.independent_blend) {
            const uint32_t shift = 4 * k;
            const uint32_t mask = !outputs || (outputs >> shift & 0xF) ? d.masks >> shift & 0xF : 0;
            key.blend[k] = blend_at(k, mask);
        }
    }
    if (!g.independent_blend && colors) {
        // Vulkan requires the first occupied target's state in every slot, including holes.
        const auto first = static_cast<uint32_t>(std::countr_zero(colors));
        const auto shared = blend_at(first, d.masks >> (4 * first) & 0xF);
        for (auto& blend : key.blend) blend = shared;
    }
    key.depth_format = t.slots & (1u << 8) ? uint32_t(t.formats[8]) : 0;
    key.samples = uint32_t(t.samples);
    key.topology_class = uint32_t(topology_class(VkPrimitiveTopology(d.topology)));
    VkPolygonMode mode = d.polygon_mode == 0   ? VK_POLYGON_MODE_POINT
                         : d.polygon_mode == 1 ? VK_POLYGON_MODE_LINE
                                               : VK_POLYGON_MODE_FILL;
    const bool has_mode = mode == VK_POLYGON_MODE_POINT ? g.point_polygons : g.fill_mode_non_solid;
    if (mode != VK_POLYGON_MODE_FILL && !has_mode) r.filled = true, mode = VK_POLYGON_MODE_FILL;
    key.polygon_mode = uint32_t(mode);
    key.alpha_to_coverage = d.alpha_to_coverage;
    key.depth_clamp = d.depth_clamp && g.depth_clamp;
    key.negative_one_to_one = d.minus_w && g.depth_clip_control;
    key.depth_remap = d.minus_w && !g.depth_clip_control;
    if (g.logic_op && d.logic_op_enable) key.logic_op_enable = 1, key.logic_op = d.logic_op & 15;
    for (uint32_t inputs = vs_input_mask; inputs; inputs &= inputs - 1) {
        const auto l = static_cast<uint32_t>(std::countr_zero(inputs));
        const PipelineDesc::Attrib& a = d.attribs[l];
        if (a.nvn_format && a.stream < 16) {
            VkFormat f = vertex_format(a.nvn_format);
            const auto supports_vertex = [&](VkFormat format) {
                return format != VK_FORMAT_UNDEFINED &&
                       (format_properties(g.physical, format).bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
            };
            bool supported = supports_vertex(f);
            bool convert = false;  // an I2F fetched as an integer and converted in the shader (vs_float_inputs)
            if (f && i2f_format(a.nvn_format)) {
                if (integer_class(f)) {
                    convert = true;  // 32 bits: Vulkan has no R32_USCALED; the UINT / SINT format and a conversion
                } else if (!supported && integer_class(VkFormat(f + 2))) {
                    f = VkFormat(f + 2);  // a device without SCALED vertex formats (Metal's): xSCALED + 2 is xINT
                    supported = supports_vertex(f);
                    convert = true;
                }
            }
            if (supported) {
                key.attribs[l] = {uint32_t(f), a.stream, a.offset};
                // An integer format: the shader's variant with this input an integer (PipelineKey::vs_uint_inputs).
                if (const int c = integer_class(f)) (c == 1 ? key.vs_uint_inputs : key.vs_sint_inputs) |= 1u << l;
                if (convert) key.vs_float_inputs |= 1u << l;
                r.streams |= 1u << a.stream;
                if (d.instanced >> a.stream & 1) key.binding_rates |= 1u << a.stream;
                continue;
            }
            r.bad_format = a.nvn_format;
        }
        key.attribs[l] = {uint32_t(VK_FORMAT_R32G32B32A32_SFLOAT), kDummyBinding, 0};
        r.dummy = true;
    }
    return r;
}

PipelineKey canonical(const PipelineKey& full, const DynamicCaps& c) {
    PipelineKey k = full;
    if (c.blend)
        for (PipelineKey::Blend& b : k.blend) b = {};
    if (c.logic) k.logic_op_enable = 0, k.logic_op = 0;
    if (c.polygon) k.polygon_mode = uint32_t(VK_POLYGON_MODE_FILL);
    if (c.alpha_to_coverage) k.alpha_to_coverage = 0;
    if (c.clip) k.negative_one_to_one = 0;
    if (c.topology && k.topology_class != uint32_t(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST))
        k.topology_class = uint32_t(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    if (c.vertex_input) {
        for (PipelineKey::Attrib& a : k.attribs) a = {};
        k.binding_rates = 0;
    }
    return k;
}

std::optional<uint32_t> substitution_distance(const PipelineKey& built, const PipelineKey& wanted) {
    if (built.program != wanted.program || built.program_hi != wanted.program_hi ||
        std::memcmp(built.color_formats, wanted.color_formats, sizeof built.color_formats) ||
        built.depth_format != wanted.depth_format || built.samples != wanted.samples ||
        built.topology_class != wanted.topology_class || built.polygon_mode != wanted.polygon_mode ||
        built.negative_one_to_one != wanted.negative_one_to_one || built.depth_remap != wanted.depth_remap ||
        built.depth_clamp != wanted.depth_clamp || built.late_tests != wanted.late_tests ||
        built.vs_uint_inputs != wanted.vs_uint_inputs || built.vs_sint_inputs != wanted.vs_sint_inputs ||
        built.vs_float_inputs != wanted.vs_float_inputs ||
        std::memcmp(built.attribs, wanted.attribs, sizeof built.attribs) || built.binding_rates != wanted.binding_rates ||
        built.alpha_to_coverage != wanted.alpha_to_coverage || built.logic_op_enable != wanted.logic_op_enable ||
        (wanted.logic_op_enable && built.logic_op != wanted.logic_op))
        return std::nullopt;

    uint32_t score = 0;
    for (size_t b = 0; b < std::size(built.blend); ++b) {
        const auto& x = built.blend[b];
        const auto& y = wanted.blend[b];
        if (x.enable != y.enable || x.mask != y.mask) return std::nullopt;
        score += uint32_t(std::memcmp(&x, &y, sizeof x) != 0);
    }
    return score;
}

void dynamic_from_key(const PipelineKey& full, const DynamicCaps& caps, uint32_t color_slots, uint32_t vertex_inputs,
                      DynamicValues& v) {
    if (caps.blend) {
        v.color_count = std::bit_width(color_slots & 0xFFu);
        // The Vulkan array includes holes. A shared blend state can fill those slots too.
        for (uint32_t k = 0; k < v.color_count; ++k) {
            const PipelineKey::Blend& b = full.blend[k];
            v.blend[k] = {b.enable,
                          uint32_t(blend_factor(b.src_rgb)),
                          uint32_t(blend_factor(b.dst_rgb)),
                          uint32_t(blend_op(b.eq_rgb)),
                          uint32_t(blend_factor(b.src_a)),
                          uint32_t(blend_factor(b.dst_a)),
                          uint32_t(blend_op(b.eq_a)),
                          b.mask};
        }
    }
    if (caps.logic) v.logic_enable = full.logic_op_enable, v.logic_op = full.logic_op;
    if (caps.polygon) v.polygon_mode = full.polygon_mode;
    if (caps.alpha_to_coverage) v.alpha_to_coverage = full.alpha_to_coverage;
    if (caps.clip) v.negative_one_to_one = full.negative_one_to_one;
    if (!caps.vertex_input) return;
    v.attrib_slots = vertex_inputs;
    for (uint32_t remaining = vertex_inputs; remaining; remaining &= remaining - 1) {
        const auto l = static_cast<uint32_t>(std::countr_zero(remaining));
        const PipelineKey::Attrib& a = full.attribs[l];
        v.attribs[l] = {a.format, a.binding, a.offset};
        if (a.binding < 17) v.bindings |= 1u << a.binding;
    }
    v.instanced = full.binding_rates;
}

}  // namespace nx::render::detail
