// Programs as Vulkan shader modules and layouts, graphics and compute pipelines, samplers, the views textures are
// sampled through, and the renderer's own objects (stand-ins for unbound resources, the masked clear's pipeline).
//
// A program's layout follows the translated SPIR-V's (runtime/gpu/README.md): set 0 uniform buffers, 1 storage
// buffers, 2 textures, 3 images; each stage has its own binding range, and set 0 binding 0 (outside them all) is the
// support buffer every stage shares.
#include <algorithm>
#include <cstring>

#include "replayer.hpp"

namespace nx::render::detail {

using qilin::host::Buffer;
using qilin::host::check;

namespace {

#include "builtin_spv.inc"

VkShaderStageFlagBits stage_bit(Stage s) {
    switch (s) {
        case Stage::vertex: return VK_SHADER_STAGE_VERTEX_BIT;
        case Stage::tess_control: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
        case Stage::tess_eval: return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
        case Stage::geometry: return VK_SHADER_STAGE_GEOMETRY_BIT;
        case Stage::fragment: return VK_SHADER_STAGE_FRAGMENT_BIT;
        default: return VK_SHADER_STAGE_COMPUTE_BIT;
    }
}

VkShaderModule module(const qilin::host::Gpu& gpu, std::span<const uint32_t> words) {
    auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = words.size() * 4;
    ci.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(gpu.device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

void add(std::vector<SetBinding>& set, uint32_t binding, VkDescriptorType type, uint32_t count, VkShaderStageFlags st) {
    for (SetBinding& b : set)
        if (b.binding == binding) {
            b.stages |= st;
            return;
        }
    set.push_back({binding, type, std::max(count, 1u), st});
}

// The gpu library's depth remap (nx::gpu::kDepthRemapSpecId): a bool specialization constant in every stage that
// writes gl_Position; true makes the stage end with z = (z + w) / 2, NVN's -1..1 clip depth as Vulkan's 0..1.
constexpr uint32_t kDepthRemapSpecId = 1;

bool is_buffer_texture(uint32_t sampler_type) {
    return (sampler_type & nx::gpu::kSamplerDimMask) == nx::gpu::kSamplerBuffer;
}

// ---- NVN enums ----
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

VkSamplerAddressMode wrap(uint32_t w) {
    switch (w) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 2:
        case 3:
        case 4:
        case 6: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;  // (mirror-clamp needs a feature the device lacks)
        case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

VkComponentSwizzle nvn_swizzle(uint8_t s, VkComponentSwizzle identity, const uint8_t format[4]) {
    // The format's own swizzle for that channel first (RGBX: alpha reads one).
    auto through = [&](int c, VkComponentSwizzle id) {
        const auto f = VkComponentSwizzle(format[c]);
        return f == VK_COMPONENT_SWIZZLE_IDENTITY ? id : f;
    };
    switch (s) {
        case 0: return VK_COMPONENT_SWIZZLE_ZERO;
        case 1: return VK_COMPONENT_SWIZZLE_ONE;
        case 2: return through(0, VK_COMPONENT_SWIZZLE_R);
        case 3: return through(1, VK_COMPONENT_SWIZZLE_G);
        case 4: return through(2, VK_COMPONENT_SWIZZLE_B);
        case 5: return through(3, VK_COMPONENT_SWIZZLE_A);
        default: return identity;
    }
}

bool has_depth(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT ||
           f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
bool has_stencil(VkFormat f) {
    return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

uint64_t hash_bytes(const void* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t k = 0; k < n; ++k) h = (h ^ b[k]) * 0x100000001b3ull;
    return h;
}

}  // namespace

const nx::gpu::ShaderInfo* Program::stage(Stage s) const {
    for (const ShaderStage& st : stages)
        if (st.info && st.info->stage == s) return st.info;
    return nullptr;
}

// ---- programs ---------------------------------------------------------------------------------------------------

Program* Replayer::program(ProgramId id) {
    auto it = programs_.find(id);
    if (it == programs_.end()) return nullptr;
    Program& p = it->second;
    if (!p.made) make_program(p);
    return &p;
}

void Replayer::make_program(Program& p) {
    static int missing = 0;
    p.made = true;
    p.valid = !p.stages.empty();
    for (const ShaderStage& st : p.stages) p.valid = p.valid && st.info;
    if (!p.valid) {
        note(missing, 20, "a program with a stage the shader pack doesn't have: its draws are skipped");
        return;
    }
    for (const ShaderStage& st : p.stages) {
        const nx::gpu::ShaderInfo& info = *st.info;
        const auto k = size_t(info.stage);
        p.compute = p.compute || info.stage == Stage::compute;
        p.modules[k] = module(gpu_, info.spirv);
        if (!p.modules[k]) {
            note(missing, 20, "a translated program the device refused (vkCreateShaderModule)");
            p.valid = false;
        }
        const VkShaderStageFlags bit = stage_bit(info.stage);
        add(p.sets[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bit);  // the support buffer: one for every stage
        for (const auto& u : info.uniform_buffers)
            if (u.set < 4) add(p.sets[u.set], u.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bit);
        for (const auto& b : info.storage_buffers)
            if (b.set < 4) add(p.sets[b.set], b.binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, bit);
        for (const auto& t : info.textures)
            if (t.set < 4)
                add(p.sets[t.set], t.binding,
                    is_buffer_texture(t.sampler_type) ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                                                      : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    t.array_length, bit);
        for (const auto& t : info.images)
            if (t.set < 4)
                add(p.sets[t.set], t.binding,
                    is_buffer_texture(t.sampler_type) ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
                                                      : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    t.array_length, bit);
    }
    for (size_t s = 0; s < 4; ++s) {
        std::vector<VkDescriptorSetLayoutBinding> b;
        for (const SetBinding& sb : p.sets[s]) b.push_back({sb.binding, sb.type, sb.count, sb.stages, nullptr});
        auto ci = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        ci.bindingCount = uint32_t(b.size());
        ci.pBindings = b.data();
        check(vkCreateDescriptorSetLayout(gpu_.device, &ci, nullptr, &p.set_layouts[s]), "vkCreateDescriptorSetLayout");
    }
    auto li = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    li.setLayoutCount = 4;
    li.pSetLayouts = p.set_layouts.data();
    check(vkCreatePipelineLayout(gpu_.device, &li, nullptr, &p.layout), "vkCreatePipelineLayout");
}

void Replayer::destroy_program_objects(Program& p) {
    for (VkShaderModule& m : p.modules)
        if (m) vkDestroyShaderModule(gpu_.device, m, nullptr), m = VK_NULL_HANDLE;
    for (VkDescriptorSetLayout& l : p.set_layouts)
        if (l) vkDestroyDescriptorSetLayout(gpu_.device, l, nullptr), l = VK_NULL_HANDLE;
    if (p.layout) vkDestroyPipelineLayout(gpu_.device, p.layout, nullptr), p.layout = VK_NULL_HANDLE;
    p.made = false;
}

// ---- pipelines --------------------------------------------------------------------------------------------------

VkPipeline Replayer::graphics_pipeline(Program& p, const PipelineKey& key) {
    const uint64_t hash = hash_bytes(&key, sizeof key);
    auto& list = pipelines_[hash];
    for (const auto& [k, pl] : list)
        if (std::memcmp(&k, &key, sizeof key) == 0) return pl;

    // The depth remap goes in the last stage before the rasterizer only.
    size_t last = size_t(Stage::vertex);
    for (Stage s : {Stage::tess_eval, Stage::geometry})
        if (p.modules[size_t(s)]) last = size_t(s);
    const VkBool32 remap = VK_TRUE;
    const VkSpecializationMapEntry entry{kDepthRemapSpecId, 0, sizeof remap};
    const VkSpecializationInfo spec{1, &entry, sizeof remap, &remap};
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    for (size_t s = 0; s < 5; ++s)
        if (p.modules[s]) {
            auto st = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            st.stage = stage_bit(Stage(s));
            st.module = p.modules[s];
            st.pName = "main";
            if (key.depth_remap && s == last) st.pSpecializationInfo = &spec;
            stages.push_back(st);
        }

    std::vector<VkVertexInputAttributeDescription> attribs;
    std::vector<VkVertexInputBindingDescription> bindings;
    uint32_t bound = 0;
    for (uint32_t l = 0; l < 32; ++l) {
        const PipelineKey::Attrib& a = key.attribs[l];
        if (!a.format) continue;
        attribs.push_back({l, a.binding, VkFormat(a.format), a.offset});
        if (!(bound >> a.binding & 1)) {
            bound |= 1u << a.binding;
            bindings.push_back({a.binding, 0,
                                (key.binding_rates >> a.binding & 1) ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                                      : VK_VERTEX_INPUT_RATE_VERTEX});
        }
    }
    auto vi = vk<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    vi.vertexBindingDescriptionCount = uint32_t(bindings.size());
    vi.pVertexBindingDescriptions = bindings.data();
    vi.vertexAttributeDescriptionCount = uint32_t(attribs.size());
    vi.pVertexAttributeDescriptions = attribs.data();

    auto ia = vk<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    ia.topology = VkPrimitiveTopology(key.topology_class);

    auto vp = vk<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    vp.viewportCount = vp.scissorCount = 1;
    auto clip = vk<VkPipelineViewportDepthClipControlCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT);
    clip.negativeOneToOne = VK_TRUE;
    if (key.negative_one_to_one) vp.pNext = &clip;

    auto rs = vk<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    rs.polygonMode = VkPolygonMode(key.polygon_mode);
    rs.lineWidth = 1;

    auto ms = vk<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    ms.rasterizationSamples = VkSampleCountFlagBits(key.samples);
    ms.alphaToCoverageEnable = key.alpha_to_coverage;

    auto ds = vk<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);

    uint32_t color_count = 0;
    for (uint32_t k = 0; k < 8; ++k)
        if (key.color_formats[k]) color_count = k + 1;
    std::array<VkPipelineColorBlendAttachmentState, 8> blends{};
    std::array<VkFormat, 8> formats{};
    for (uint32_t k = 0; k < color_count; ++k) {
        const PipelineKey::Blend& b = key.blend[k];
        formats[k] = VkFormat(key.color_formats[k]);
        blends[k].blendEnable = b.enable;
        blends[k].srcColorBlendFactor = blend_factor(b.src_rgb);
        blends[k].dstColorBlendFactor = blend_factor(b.dst_rgb);
        blends[k].colorBlendOp = blend_op(b.eq_rgb);
        blends[k].srcAlphaBlendFactor = blend_factor(b.src_a);
        blends[k].dstAlphaBlendFactor = blend_factor(b.dst_a);
        blends[k].alphaBlendOp = blend_op(b.eq_a);
        blends[k].colorWriteMask = b.mask;
    }
    auto cb = vk<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.logicOpEnable = key.logic_op_enable;
    cb.logicOp = VkLogicOp(key.logic_op);
    cb.attachmentCount = color_count;
    cb.pAttachments = blends.data();

    static constexpr VkDynamicState kDynamic[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE};
    auto dyn = vk<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dyn.dynamicStateCount = uint32_t(std::size(kDynamic));
    dyn.pDynamicStates = kDynamic;

    auto ri = vk<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = color_count;
    ri.pColorAttachmentFormats = formats.data();
    const auto depth = VkFormat(key.depth_format);
    ri.depthAttachmentFormat = has_depth(depth) ? depth : VK_FORMAT_UNDEFINED;
    ri.stencilAttachmentFormat = has_stencil(depth) ? depth : VK_FORMAT_UNDEFINED;

    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &ri;
    gi.stageCount = uint32_t(stages.size());
    gi.pStages = stages.data();
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dyn;
    gi.layout = p.layout;
    VkPipeline pl = VK_NULL_HANDLE;
    const VkResult r = vkCreateGraphicsPipelines(gpu_.device, cache_, 1, &gi, nullptr, &pl);
    if (r != VK_SUCCESS) {
        static int failed = 0;
        note(failed, 10, "a graphics pipeline failed: %s", qilin::host::result_name(r));
        pl = VK_NULL_HANDLE;
    }
    list.emplace_back(key, pl);  // (a failure is kept too: not tried again)
    return pl;
}

VkPipeline Replayer::compute_pipeline(Program& p) {
    auto it = compute_pipelines_.find(p.generation);
    if (it != compute_pipelines_.end()) return it->second;
    auto st = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    st.module = p.modules[size_t(Stage::compute)];
    st.pName = "main";
    auto ci = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    ci.stage = st;
    ci.layout = p.layout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(gpu_.device, cache_, 1, &ci, nullptr, &pl) != VK_SUCCESS) {
        static int failed = 0;
        note(failed, 10, "a compute pipeline failed");
        pl = VK_NULL_HANDLE;
    }
    compute_pipelines_[p.generation] = pl;
    return pl;
}

// ---- samplers and views -----------------------------------------------------------------------------------------

VkSampler Replayer::sampler(const SamplerDesc& d) {
    // The anisotropy override is part of the key: a change makes new samplers, the old ones stay until detach.
    const float forced = inbox().anisotropy.load(std::memory_order_relaxed);
    std::vector<uint8_t> key(sizeof d + sizeof forced);
    std::memcpy(key.data(), &d, sizeof d);
    std::memcpy(key.data() + sizeof d, &forced, sizeof forced);
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    auto ci = vk<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    const uint32_t m = d.min_filter;
    ci.magFilter = d.mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = (m == 1 || m == 3 || m == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = (m == 4 || m == 5) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = wrap(d.wrap_s), ci.addressModeV = wrap(d.wrap_t), ci.addressModeW = wrap(d.wrap_r);
    const float max_bias = gpu_.properties.limits.maxSamplerLodBias;
    ci.mipLodBias = std::clamp(d.lod_bias, -max_bias, max_bias);
    // The override raises mipmapped samplers' anisotropy (not depth-compare ones: shadow maps keep their own).
    const bool mipmapped = m >= 2;
    const float aniso = mipmapped && d.compare_mode != 1 ? std::max(d.max_anisotropy, forced) : d.max_anisotropy;
    if (aniso > 1 && gpu_.max_anisotropy > 1) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = std::min(aniso, gpu_.max_anisotropy);
    }
    ci.compareEnable = d.compare_mode == 1;
    ci.compareOp = d.compare_func >= 1 && d.compare_func <= 8 ? VkCompareOp(d.compare_func - 1) : VK_COMPARE_OP_ALWAYS;
    ci.minLod = std::max(d.min_lod, 0.0f);
    ci.maxLod = m <= 1 ? 0.25f : std::max(ci.minLod, d.max_lod);  // no mipmapping: level 0 only
    const bool black = d.border[0] == 0 && d.border[1] == 0 && d.border[2] == 0;
    ci.borderColor = black ? (d.border[3] == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK)
                           : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    VkSampler s = VK_NULL_HANDLE;
    check(vkCreateSampler(gpu_.device, &ci, nullptr, &s), "vkCreateSampler");
    samplers_[key] = s;
    return s;
}

namespace {

// The view type a shader's sampler type asks for.
VkImageViewType view_type(uint32_t sampler_type) {
    const bool array = sampler_type & nx::gpu::kSamplerArray;
    switch (sampler_type & nx::gpu::kSamplerDimMask) {
        case nx::gpu::kSampler1D: return array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
        case nx::gpu::kSampler3D: return VK_IMAGE_VIEW_TYPE_3D;
        case nx::gpu::kSamplerCube: return array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
        default: return array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    }
}

}  // namespace

VkImageView Replayer::sample_view(Texture& t, const TextureView& view, uint32_t sampler_type, bool storage) {
    GpuImage& img = t.gpu;
    if (!img) return VK_NULL_HANDLE;
    const VkImageViewType type = view_type(sampler_type);
    const bool ms = sampler_type & nx::gpu::kSamplerMultisample;
    if (ms != (img.samples != VK_SAMPLE_COUNT_1_BIT)) return VK_NULL_HANDLE;
    switch (type) {
        case VK_IMAGE_VIEW_TYPE_1D:
        case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
            if (img.type != VK_IMAGE_TYPE_1D) return VK_NULL_HANDLE;
            break;
        case VK_IMAGE_VIEW_TYPE_3D:
            if (img.type != VK_IMAGE_TYPE_3D) return VK_NULL_HANDLE;
            break;
        case VK_IMAGE_VIEW_TYPE_CUBE:
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            if (!(img.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) return VK_NULL_HANDLE;
            break;
        default:
            if (img.type != VK_IMAGE_TYPE_2D) return VK_NULL_HANDLE;
            break;
    }
    if (storage && !(img.usage & VK_IMAGE_USAGE_STORAGE_BIT)) return VK_NULL_HANDLE;
    if (!storage && !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return VK_NULL_HANDLE;

    // Format: the view's when the image can show it (same element size, mutable), else the image's own.
    VkFormat format = img.format;
    HostFormat vf = t.format;
    if (view.nvn_format && view.nvn_format != t.desc.nvn_format && img.format == t.format.vk &&
        (img.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        const HostFormat f = host_format(view.nvn_format);
        if (f.bytes == t.format.bytes && f.block_width == t.format.block_width &&
            f.block_height == t.format.block_height && f.aspect == t.format.aspect && f.upload == t.format.upload) {
            format = f.vk;
            vf = f;
        }
    }
    VkImageAspectFlags aspect = img.aspect;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) aspect = VK_IMAGE_ASPECT_DEPTH_BIT;

    uint32_t base_level = std::min(view.base_level, img.levels - 1);
    uint32_t levels = view.levels ? std::min(view.levels, img.levels - base_level) : img.levels - base_level;
    if (storage) levels = 1;
    uint32_t base_layer = std::min(view.base_layer, img.layers - 1);
    uint32_t layers = view.layers ? std::min(view.layers, img.layers - base_layer) : img.layers - base_layer;
    switch (type) {
        case VK_IMAGE_VIEW_TYPE_1D:
        case VK_IMAGE_VIEW_TYPE_2D:
        case VK_IMAGE_VIEW_TYPE_3D: layers = 1; break;
        case VK_IMAGE_VIEW_TYPE_CUBE:
            if (img.layers - base_layer < 6) return VK_NULL_HANDLE;
            layers = 6;
            break;
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            layers -= layers % 6;
            if (!layers) return VK_NULL_HANDLE;
            break;
        default: break;
    }
    VkComponentMapping comps{};
    if (!storage) {
        comps = {nvn_swizzle(view.swizzle[0], VK_COMPONENT_SWIZZLE_R, vf.swizzle),
                 nvn_swizzle(view.swizzle[1], VK_COMPONENT_SWIZZLE_G, vf.swizzle),
                 nvn_swizzle(view.swizzle[2], VK_COMPONENT_SWIZZLE_B, vf.swizzle),
                 nvn_swizzle(view.swizzle[3], VK_COMPONENT_SWIZZLE_A, vf.swizzle)};
        if (format != vf.vk) comps = {};  // (a stand-in format: its own channels)
    }
    struct Key {
        uint32_t type, format, aspect, base_level, levels, base_layer, layers, r, g, b, a, storage;
    } k{uint32_t(type), uint32_t(format), aspect, base_level, levels, base_layer, layers, uint32_t(comps.r),
        uint32_t(comps.g), uint32_t(comps.b), uint32_t(comps.a), storage};
    const uint64_t key = hash_bytes(&k, sizeof k);
    if (auto it = img.views.find(key); it != img.views.end()) return it->second;
    auto ci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    auto usage = vk<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    usage.usage = storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.pNext = &usage;
    ci.image = img.image;
    ci.viewType = type;
    ci.format = format;
    ci.components = comps;
    ci.subresourceRange = {aspect, base_level, levels, base_layer, layers};
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(gpu_.device, &ci, nullptr, &v) != VK_SUCCESS) v = VK_NULL_HANDLE;
    img.views[key] = v;
    return v;
}

VkImageView Replayer::dummy_view(uint32_t sampler_type, bool storage) {
    const VkImageViewType type = view_type(sampler_type);
    const uint32_t key = uint32_t(type) * 2 + (storage ? 1 : 0);
    if (auto it = dummy_views_.find(key); it != dummy_views_.end()) return it->second;
    GpuImage& img = type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? dummy_1d_
                    : type == VK_IMAGE_VIEW_TYPE_3D                                      ? dummy_3d_
                                                                                         : dummy_2d_;
    auto ci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    ci.image = img.image;
    ci.viewType = type;
    ci.format = img.format;
    const uint32_t layers = type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? 6 : 1;
    ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VkImageView v = VK_NULL_HANDLE;
    check(vkCreateImageView(gpu_.device, &ci, nullptr, &v), "vkCreateImageView");
    dummy_views_[key] = v;
    return v;
}

// ---- the renderer's own objects ---------------------------------------------------------------------------------

void Replayer::make_builtins() {
    builtins_made_ = true;
    // Stand-ins for what a draw binds but the game didn't: zero texels and zero bytes.
    dummy_1d_ = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D1, 1, 1, 1, 1, 1, false);
    dummy_2d_ = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::Cube, 1, 1, 6, 1, 1, false);
    dummy_3d_ = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D3, 1, 1, 1, 1, 1, false);
    const VkClearColorValue zero{};
    for (GpuImage* img : {&dummy_1d_, &dummy_2d_, &dummy_3d_}) {
        barrier(*img, VK_IMAGE_LAYOUT_GENERAL);
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, img->layers};
        vkCmdClearColorImage(cur_->cmd, img->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        barrier(*img, VK_IMAGE_LAYOUT_GENERAL);
    }
    dummy_sampler_ = sampler(SamplerDesc{});
    dummy_buffer_ = Buffer::host_visible(gpu_, 0x10000,
                                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                                             VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT);
    std::memset(dummy_buffer_.mapped, 0, 0x10000);
    auto bv = vk<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
    bv.buffer = dummy_buffer_.buffer;
    bv.format = VK_FORMAT_R8G8B8A8_UNORM;
    bv.range = 256;
    check(vkCreateBufferView(gpu_.device, &bv, nullptr, &dummy_texel_), "vkCreateBufferView");
    bv.format = VK_FORMAT_R32_UINT;
    check(vkCreateBufferView(gpu_.device, &bv, nullptr, &dummy_storage_texel_), "vkCreateBufferView");

    // The masked clear: a triangle over the target, the colour in push constants.
    clear_vs_ = module(gpu_, kClearVert);
    clear_fs_[0] = module(gpu_, kClearFrag);
    clear_fs_[1] = module(gpu_, kClearUintFrag);
    clear_fs_[2] = module(gpu_, kClearSintFrag);
    const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    auto li = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(gpu_.device, &li, nullptr, &clear_layout_), "vkCreatePipelineLayout");
}

void Replayer::destroy_pipeline_objects() {
    const VkDevice dev = gpu_.device;
    for (auto& [id, p] : programs_) destroy_program_objects(p);
    programs_.clear();
    for (auto& [h, list] : pipelines_)
        for (auto& [k, pl] : list)
            if (pl) vkDestroyPipeline(dev, pl, nullptr);
    pipelines_.clear();
    for (auto& [g, pl] : compute_pipelines_)
        if (pl) vkDestroyPipeline(dev, pl, nullptr);
    compute_pipelines_.clear();
    for (auto& [k, pl] : clear_pipelines_)
        if (pl) vkDestroyPipeline(dev, pl, nullptr);
    clear_pipelines_.clear();
    for (auto& [k, s] : samplers_) vkDestroySampler(dev, s, nullptr);
    samplers_.clear();
    for (auto& [k, v] : dummy_views_) vkDestroyImageView(dev, v, nullptr);
    dummy_views_.clear();
    for (GpuImage* img : {&dummy_1d_, &dummy_2d_, &dummy_3d_}) destroy_image(*img);
    if (dummy_texel_) vkDestroyBufferView(dev, dummy_texel_, nullptr);
    if (dummy_storage_texel_) vkDestroyBufferView(dev, dummy_storage_texel_, nullptr);
    if (dummy_buffer_.buffer) dummy_buffer_.destroy(gpu_);
    if (clear_vs_) vkDestroyShaderModule(dev, clear_vs_, nullptr);
    for (VkShaderModule m : clear_fs_)
        if (m) vkDestroyShaderModule(dev, m, nullptr);
    if (clear_layout_) vkDestroyPipelineLayout(dev, clear_layout_, nullptr);
    if (cache_) vkDestroyPipelineCache(dev, cache_, nullptr);
    texture_pools_.clear();
    sampler_pools_.clear();
}

// A pipeline drawing the clear's triangle into one attachment of `format` with only `mask`'s channels written.
VkPipeline clear_pipeline_for(const qilin::host::Gpu& gpu, VkPipelineLayout layout, VkShaderModule vs,
                              VkShaderModule fs, VkFormat format, uint32_t mask, VkSampleCountFlagBits samples,
                              VkPipelineCache cache) {
    VkPipelineShaderStageCreateInfo st[2];
    for (int k = 0; k < 2; ++k) {
        st[k] = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        st[k].stage = k ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[k].module = k ? fs : vs;
        st[k].pName = "main";
    }
    auto vi = vk<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    auto ia = vk<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto vp = vk<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    vp.viewportCount = vp.scissorCount = 1;
    auto rs = vk<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    auto ms = vk<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    ms.rasterizationSamples = samples;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = mask;
    auto cb = vk<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    static constexpr VkDynamicState kDynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto dyn = vk<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = kDynamic;
    auto ri = vk<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &ri;
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dyn;
    gi.layout = layout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(gpu.device, cache, 1, &gi, nullptr, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pl;
}

}  // namespace nx::render::detail
