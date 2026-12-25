// The passes between the renderer and the window (post.hpp): full-screen triangles drawn with dynamic rendering into
// images of post's own, each pass reading the one before through a combined image sampler.
#include "nx/post/post.hpp"

#include <algorithm>
#include <iterator>

namespace nx::post {

namespace {

#include "post_spv.inc"

using qilin::host::check;
using qilin::host::transition;

// A Vulkan structure with its type set and the rest zero.
template <class T>
T vk(VkStructureType type) {
    T v{};
    v.sType = type;
    return v;
}

struct Push {
    float a[2];    // FXAA: 1 / the size; the area filter: source pixels per output pixel
    int32_t b[2];  // the area filter: the source's size
    uint32_t whole;  // each output pixel covers a whole number of source texels
};

VkShaderModule make_module(VkDevice device, const uint32_t* words, size_t bytes) {
    auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = bytes;
    ci.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    check(vkCreateShaderModule(device, &ci, nullptr, &m), "vkCreateShaderModule");
    return m;
}

Frame frame_of(const qilin::host::Image& i) { return {i.image, i.view, i.width, i.height, i.format}; }

bool valid_frame(const Frame& frame) {
    return frame.image && frame.view && frame.width && frame.height && frame.format != VK_FORMAT_UNDEFINED;
}

constexpr uint32_t kSetsPerPool = 64;
constexpr VkImageUsageFlags kOutputUsage =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

}  // namespace

FxaaAt fxaa_at(const Options& o, bool marked) {
    if (o.anti_aliasing != AntiAliasing::fxaa) return FxaaAt::none;
    return o.aa_ui || !marked ? FxaaAt::present : FxaaAt::marker;
}

float anisotropy_of(const Options& o) {
    if (o.anisotropic_filtering < 2) return 1.0f;
    return float(std::min(o.anisotropic_filtering, 16u));
}

Size area_size(Size src, Size shown) {
    const auto one = [](uint32_t s, uint32_t d) -> uint32_t {
        if (d == 0 || d >= s) return s;
        return std::max(d, s / kMaxFootprint + uint32_t(s % kMaxFootprint != 0));
    };
    return {one(src.width, shown.width), one(src.height, shown.height)};
}

Post::Post(const qilin::host::Gpu& gpu) : gpu_(gpu) {
    const VkDevice dev = gpu_.device;
    auto sci = vk<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.25f;
    check(vkCreateSampler(dev, &sci, nullptr, &linear_), "vkCreateSampler");

    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    auto lci = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    lci.bindingCount = 1;
    lci.pBindings = &b;
    check(vkCreateDescriptorSetLayout(dev, &lci, nullptr, &set_layout_), "vkCreateDescriptorSetLayout");

    VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    auto pci = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &set_layout_;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pr;
    check(vkCreatePipelineLayout(dev, &pci, nullptr, &layout_), "vkCreatePipelineLayout");
}

Post::~Post() {
    const VkDevice dev = gpu_.device;
    vkDeviceWaitIdle(dev);
    for (Slot& s : slots_) destroy_target(s.fxaa), destroy_target(s.area);
    destroy_target(scratch_);
    for (auto& [k, p] : pipelines_) vkDestroyPipeline(dev, p, nullptr);
    vkDestroyShaderModule(dev, vert_, nullptr);
    for (VkShaderModule m : frag_) vkDestroyShaderModule(dev, m, nullptr);
    for (const Pool& pool : pools_) vkDestroyDescriptorPool(dev, pool.handle, nullptr);
    vkDestroyPipelineLayout(dev, layout_, nullptr);
    vkDestroyDescriptorSetLayout(dev, set_layout_, nullptr);
    vkDestroySampler(dev, linear_, nullptr);
}

VkDescriptorPool Post::make_pool() {
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSetsPerPool};
    auto ci = vk<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    ci.maxSets = kSetsPerPool;
    ci.poolSizeCount = 1;
    ci.pPoolSizes = &ps;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    check(vkCreateDescriptorPool(gpu_.device, &ci, nullptr, &pool), "vkCreateDescriptorPool");
    return pool;
}

Post::Descriptor Post::allocate_set(VkImageView view) {
    Descriptor descriptor;
    auto ai = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &set_layout_;
    for (; descriptor.pool < pools_.size(); ++descriptor.pool) {
        const Pool& pool = pools_[descriptor.pool];
        if (pool.used >= kSetsPerPool) continue;
        ai.descriptorPool = pool.handle;
        const VkResult result = vkAllocateDescriptorSets(gpu_.device, &ai, &descriptor.set);
        if (result == VK_ERROR_OUT_OF_POOL_MEMORY || result == VK_ERROR_FRAGMENTED_POOL) {
            descriptor.set = VK_NULL_HANDLE;
            continue;
        }
        check(result, "vkAllocateDescriptorSets");
        break;
    }
    if (!descriptor.set) {
        pools_.push_back({make_pool(), 0});
        ai.descriptorPool = pools_.back().handle;
        check(vkAllocateDescriptorSets(gpu_.device, &ai, &descriptor.set), "vkAllocateDescriptorSets");
    }
    ++pools_[descriptor.pool].used;
    VkDescriptorImageInfo ii{linear_, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    auto w = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    w.dstSet = descriptor.set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(gpu_.device, 1, &w, 0, nullptr);
    return descriptor;
}

VkDescriptorSet Post::source_set(VkImageView view) {
    const auto [it, inserted] = sources_.try_emplace(view);
    if (inserted) it->second = allocate_set(view);
    return it->second.set;
}

void Post::free_set(Descriptor& descriptor) {
    if (!descriptor.set) return;
    Pool& pool = pools_[descriptor.pool];
    check(vkFreeDescriptorSets(gpu_.device, pool.handle, 1, &descriptor.set), "vkFreeDescriptorSets");
    --pool.used;
    descriptor = {};
}

VkDescriptorSet Post::target_set(Target& target) {
    if (!target.descriptor.set) target.descriptor = allocate_set(target.image.view);
    return target.descriptor.set;
}

void Post::forget(VkImageView view) {
    if (auto it = sources_.find(view); it != sources_.end()) {
        free_set(it->second);
        sources_.erase(it);
    }
}

// The source's own format where post can draw into it, sample it and copy from it; else RGBA8.
VkFormat Post::output_format(VkFormat source) {
    if (auto it = outputs_.find(source); it != outputs_.end()) return it->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(gpu_.physical, source, &fp);
    constexpr VkFormatFeatureFlags want = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const VkFormat f = (fp.optimalTilingFeatures & want) == want ? source : VK_FORMAT_R8G8B8A8_UNORM;
    return outputs_[source] = f;
}

bool Post::needs_target(const Target& t, Size size, VkFormat format) {
    return !t.image.image || t.image.width != size.width || t.image.height != size.height || t.image.format != format;
}

bool Post::make_target(Target& t, Size size, VkFormat format, VkImageUsageFlags usage) {
    destroy_target(t);
    const uint64_t pixels = uint64_t(size.width) * size.height;
    if (pixels >= too_big_) return false;
    t.image = qilin::host::Image::try_create(gpu_, size.width, size.height, format, usage);
    if (t.image.image) return true;
    too_big_ = pixels;
    qilin::host::note("not enough graphics memory for a %ux%u image: anti-aliasing (FXAA) or the smooth downscale is left out at this size",
                      size.width, size.height);
    return false;
}

void Post::destroy_target(Target& t) {
    free_set(t.descriptor);
    if (t.image.image) t.image.destroy(gpu_);
    t.image = {};
}

VkPipeline Post::pipeline(Pass pass, VkFormat format) {
    const auto key = std::make_pair(uint32_t(pass), format);
    if (auto it = pipelines_.find(key); it != pipelines_.end()) return it->second;
    if (!vert_) vert_ = make_module(gpu_.device, kFullscreenVert, sizeof kFullscreenVert);
    if (!frag_[pass]) {
        if (pass == kFxaa) frag_[pass] = make_module(gpu_.device, kFxaaFrag, sizeof kFxaaFrag);
        else frag_[pass] = make_module(gpu_.device, kAreaFrag, sizeof kAreaFrag);
    }
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert_;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag_[pass];
    stages[1].pName = "main";
    auto vi = vk<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    auto ia = vk<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto vp = vk<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    vp.viewportCount = vp.scissorCount = 1;
    auto rs = vk<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    auto ms = vk<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState att{};
    att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                         VK_COLOR_COMPONENT_A_BIT;
    auto cb = vk<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.attachmentCount = 1;
    cb.pAttachments = &att;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto ds = vk<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    ds.dynamicStateCount = uint32_t(std::size(dyn));
    ds.pDynamicStates = dyn;
    auto ri = vk<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    auto ci = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    ci.pNext = &ri;
    ci.stageCount = 2;
    ci.pStages = stages;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &ds;
    ci.layout = layout_;
    VkPipeline p = VK_NULL_HANDLE;
    check(vkCreateGraphicsPipelines(gpu_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &p), "vkCreateGraphicsPipelines");
    return pipelines_[key] = p;
}

// One pass: `source` (sampled, SHADER_READ_ONLY_OPTIMAL) drawn into `out` (COLOR_ATTACHMENT_OPTIMAL), all of it.
void Post::draw(VkCommandBuffer cmd, Pass pass, VkDescriptorSet source, Size source_size, const Frame& out) {
    auto colour = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    colour.imageView = out.view;
    colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colour.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto ri = vk<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = {{0, 0}, {out.width, out.height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &colour;
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline(pass, out.format));
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &source, 0, nullptr);
    const VkViewport vp{0, 0, float(out.width), float(out.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &ri.renderArea);
    Push p{};
    if (pass == kFxaa) {
        p.a[0] = 1.0f / float(source_size.width), p.a[1] = 1.0f / float(source_size.height);
    } else {
        p.a[0] = float(source_size.width) / float(out.width), p.a[1] = float(source_size.height) / float(out.height);
        p.b[0] = int32_t(source_size.width), p.b[1] = int32_t(source_size.height);
        p.whole = source_size.width % out.width == 0 && source_size.height % out.height == 0;
    }
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

Frame Post::process(VkCommandBuffer cmd, const Frame& src, Size shown, bool fxaa, bool downscale) {
    if (!valid_frame(src)) return src;
    const Size size{src.width, src.height};
    const Size area = downscale ? area_size(size, shown) : size;
    const bool shrink = area.width != size.width || area.height != size.height;
    if (!fxaa && !shrink) return src;
    Slot& slot = slots_[next_];
    next_ ^= 1;
    const VkFormat format = output_format(src.format);
    const bool replace_fxaa = fxaa && needs_target(slot.fxaa, size, format);
    const bool replace_area = shrink && needs_target(slot.area, area, format);
    if ((replace_fxaa && slot.fxaa.image.image) || (replace_area && slot.area.image.image))
        check(vkDeviceWaitIdle(gpu_.device), "vkDeviceWaitIdle");
    if (replace_fxaa && !make_target(slot.fxaa, size, format, kOutputUsage)) fxaa = false;
    const bool shrinks = shrink && (!replace_area || make_target(slot.area, area, format, kOutputUsage));
    if (!fxaa && !shrinks) return src;

    transition(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkDescriptorSet in = source_set(src.view);
    Frame out = src;
    if (fxaa) {
        const Frame f = frame_of(slot.fxaa.image);
        transition(cmd, f.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        draw(cmd, kFxaa, in, size, f);
        transition(cmd, f.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   shrinks ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (shrinks) in = target_set(slot.fxaa);
        out = f;
    }
    if (shrinks) {
        const Frame f = frame_of(slot.area.image);
        transition(cmd, f.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        draw(cmd, kArea, in, size, f);
        transition(cmd, f.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        out = f;
    }
    transition(cmd, src.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    return out;
}

void Post::fxaa_in_place(VkCommandBuffer cmd, const Frame& target, VkImageLayout layout) {
    if (!valid_frame(target)) return;
    const Size size{target.width, target.height};
    if (needs_target(scratch_, size, target.format)) {
        if (scratch_.image.image) check(vkDeviceWaitIdle(gpu_.device), "vkDeviceWaitIdle");
        if (!make_target(scratch_, size, target.format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return;
    }
    const VkImage copy = scratch_.image.image;
    transition(cmd, target.image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(cmd, copy, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy r{};
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {target.width, target.height, 1};
    vkCmdCopyImage(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &r);
    transition(cmd, copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    transition(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    draw(cmd, kFxaa, target_set(scratch_), size, target);
    transition(cmd, target.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, layout);
}

}  // namespace nx::post
