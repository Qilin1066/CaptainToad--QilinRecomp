// SMAA and FSR 1 before the picture is shown (post.hpp).
//
// One present is in flight at a time and prepare() runs between two, so the
// descriptor sets are rewritten and the images remade in place.
#include "post.hpp"

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include "fsr_constants.hpp"
#include "post_shaders.inc"

namespace qilin::host {

namespace {
// SMAA's area and search tables (iryoku/smaa, MIT), fetched when the build is configured.
namespace tables {
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#include "smaa/AreaTex.h"
#include "smaa/SearchTex.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
}  // namespace tables

constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;
// SMAA's edges are two channels (its second pass reads .rg alone); the weights and the result four.
constexpr VkFormat kEdgesFormat = VK_FORMAT_R8G8_UNORM;
constexpr uint32_t kAreaW = 160, kAreaH = 560, kSearchW = 64, kSearchH = 16;

VkShaderModule module(const Gpu& gpu, std::span<const uint32_t> code) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = code.size_bytes();
    ci.pCode = code.data();
    VkShaderModule m;
    check(vkCreateShaderModule(gpu.device, &ci, nullptr, &m), "vkCreateShaderModule");
    return m;
}

// Up to nine SMAA bindings and four FSR bindings on a resize with both enabled.
struct ImageWrites {
    VkDescriptorImageInfo images[13];
    VkWriteDescriptorSet writes[13];
    uint32_t count = 0;

    void add(VkDescriptorSet set, uint32_t binding, VkSampler sampler, VkImageView view) {
        const bool sampled = sampler != VK_NULL_HANDLE;
        images[count] = {sampler, view, sampled ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = binding;
        write.descriptorCount = 1;
        write.descriptorType = sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &images[count];
        writes[count++] = write;
    }
};
}  // namespace

void Post::create(const Gpu& gpu) {
    gpu_ = &gpu;
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &n, families.data());
    compute_ = gpu.family < n && (families[gpu.family].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
}

void Post::destroy() {
    if (!gpu_ || !gpu_->device) return;
    const VkDevice dev = gpu_->device;
    for (Image& im : smaa_images_) im.destroy(*gpu_);
    for (Image& im : fsr_images_) im.destroy(*gpu_);
    area_.destroy(*gpu_), search_.destroy(*gpu_), tables_.destroy(*gpu_);
    for (VkPipeline p : smaa_pipelines_)
        if (p) vkDestroyPipeline(dev, p, nullptr);
    for (VkPipeline p : fsr_pipelines_)
        if (p) vkDestroyPipeline(dev, p, nullptr);
    if (smaa_layout_) vkDestroyPipelineLayout(dev, smaa_layout_, nullptr);
    if (fsr_layout_) vkDestroyPipelineLayout(dev, fsr_layout_, nullptr);
    if (smaa_set_layout_) vkDestroyDescriptorSetLayout(dev, smaa_set_layout_, nullptr);
    if (fsr_set_layout_) vkDestroyDescriptorSetLayout(dev, fsr_set_layout_, nullptr);
    if (pool_) vkDestroyDescriptorPool(dev, pool_, nullptr);
    if (linear_) vkDestroySampler(dev, linear_, nullptr);
    if (nearest_) vkDestroySampler(dev, nearest_, nullptr);
    *this = Post{};
}

// The pool and the samplers, for both.
void Post::make_shared() {
    const Gpu& gpu = *gpu_;
    if (!pool_) {
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * 3 + 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 5;
        dpi.poolSizeCount = 2;
        dpi.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &pool_), "vkCreateDescriptorPool");
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &linear_), "vkCreateSampler");
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &nearest_), "vkCreateSampler");
    }
}

// SMAA's layout, pipelines, sets and tables.
void Post::make_smaa() {
    const Gpu& gpu = *gpu_;
    if (smaa_layout_) return;
    VkDescriptorSetLayoutBinding b[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 3;
    sl.pBindings = b;
    check(vkCreateDescriptorSetLayout(gpu.device, &sl, nullptr, &smaa_set_layout_), "vkCreateDescriptorSetLayout");
    const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &smaa_set_layout_;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(gpu.device, &pl, nullptr, &smaa_layout_), "vkCreatePipelineLayout");
    const std::span<const uint32_t> code[3][2] = {{kSmaa1Vert, kSmaa1Frag}, {kSmaa2Vert, kSmaa2Frag}, {kSmaa3Vert, kSmaa3Frag}};
    for (uint32_t pass = 0; pass < 3; ++pass) {
        VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        for (int i = 0; i < 2; ++i) {
            stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            stages[i].module = module(gpu, code[pass][i]);
            stages[i].pName = "main";
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &att;
        const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dyn.dynamicStateCount = 2;
        dyn.pDynamicStates = dynamic;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = pass == 0 ? &kEdgesFormat : &kFormat;
        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        info.stageCount = 2;
        info.pStages = stages;
        info.pVertexInputState = &vi;
        info.pInputAssemblyState = &ia;
        info.pViewportState = &vp;
        info.pRasterizationState = &rs;
        info.pMultisampleState = &ms;
        info.pColorBlendState = &cb;
        info.pDynamicState = &dyn;
        info.layout = smaa_layout_;
        check(vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &info, nullptr, &smaa_pipelines_[pass]), "vkCreateGraphicsPipelines");
        for (const auto& s : stages) vkDestroyShaderModule(gpu.device, s.module, nullptr);
    }
    const VkDescriptorSetLayout layouts[3] = {smaa_set_layout_, smaa_set_layout_, smaa_set_layout_};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool_;
    ai.descriptorSetCount = 3;
    ai.pSetLayouts = layouts;
    check(vkAllocateDescriptorSets(gpu.device, &ai, smaa_sets_), "vkAllocateDescriptorSets");
    // The tables: the area texture (two channels) and the search texture (one), uploaded by the first record().
    area_ = Image::create(gpu, kAreaW, kAreaH, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    search_ = Image::create(gpu, kSearchW, kSearchH, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    static_assert(sizeof tables::areaTexBytes == size_t{kAreaW} * kAreaH * 2 && sizeof tables::searchTexBytes == size_t{kSearchW} * kSearchH);
    tables_ = Buffer::host_visible(gpu, sizeof tables::areaTexBytes + sizeof tables::searchTexBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(tables_.mapped, tables::areaTexBytes, sizeof tables::areaTexBytes);
    std::memcpy(static_cast<uint8_t*>(tables_.mapped) + sizeof tables::areaTexBytes, tables::searchTexBytes, sizeof tables::searchTexBytes);
    tables_uploaded_ = false;
}

void Post::make_fsr() {
    const Gpu& gpu = *gpu_;
    if (fsr_layout_) return;
    VkDescriptorSetLayoutBinding b[2]{};
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[1].binding = 1;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    for (auto& x : b) x.descriptorCount = 1, x.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 2;
    sl.pBindings = b;
    check(vkCreateDescriptorSetLayout(gpu.device, &sl, nullptr, &fsr_set_layout_), "vkCreateDescriptorSetLayout");
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 80};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &fsr_set_layout_;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(gpu.device, &pl, nullptr, &fsr_layout_), "vkCreatePipelineLayout");
    const std::span<const uint32_t> code[2] = {kFsrEasu, kFsrRcas};
    for (int i = 0; i < 2; ++i) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module(gpu, code[i]);
        ci.stage.pName = "main";
        ci.layout = fsr_layout_;
        check(vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &ci, nullptr, &fsr_pipelines_[i]), "vkCreateComputePipelines");
        vkDestroyShaderModule(gpu.device, ci.stage.module, nullptr);
    }
    const VkDescriptorSetLayout layouts[2] = {fsr_set_layout_, fsr_set_layout_};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool_;
    ai.descriptorSetCount = 2;
    ai.pSetLayouts = layouts;
    check(vkAllocateDescriptorSets(gpu.device, &ai, fsr_sets_), "vkAllocateDescriptorSets");
}

bool Post::fsr_upscales(uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h) const {
    return compute_ && w && h && out_w >= w && out_h >= h && (out_w > w || out_h > h) &&
           out_w <= gpu_->properties.limits.maxImageDimension2D && out_h <= gpu_->properties.limits.maxImageDimension2D;
}

bool Post::make_images(std::span<Image> images, uint32_t w, uint32_t h, VkImageUsageFlags usage, const char* pass, VkFormat first) {
    if (images[0].image && images[0].width == w && images[0].height == h) return true;
    for (Image& im : images) im.destroy(*gpu_), im = {};
    const uint64_t pixels = uint64_t(w) * h;
    if (pixels >= too_big_ && --until_retry_) return false;
    const bool again = pixels >= too_big_;
    for (Image& im : images) {
        im = Image::try_create(*gpu_, w, h, &im == images.data() ? first : kFormat, usage);
        if (im.image) continue;
        for (Image& made : images) made.destroy(*gpu_), made = {};
        if (pixels < too_big_) note("not enough graphics memory for %ux%u images: %s is left out at this size", w, h, pass);
        too_big_ = std::min(too_big_, pixels);
        until_retry_ = kRetryPresents;
        return false;
    }
    if (again) too_big_ = ~uint64_t{0}, note("the graphics memory is there again: %s is back", pass);
    return true;
}

// The images of a pass that is off now go back to the driver: at 4K they are 83 MB of anti-aliasing and 66 MB of
// upscaling, which a card with little memory swaps the game's own textures for.
void Post::drop_images(std::span<Image> images) {
    if (!images[0].image) return;
    for (Image& im : images) im.destroy(*gpu_), im = {};
}

Post::Result Post::prepare(VkImageView source, uint32_t w, uint32_t h, bool smaa, bool fsr, uint32_t out_w, uint32_t out_h, float sharpness) {
    smaa_ = fsr_ = false;
    Result r{source, w, h};
    if (!source || !w || !h) return r;
    const Gpu& gpu = *gpu_;
    fsr = fsr && fsr_upscales(w, h, out_w, out_h);
    smaa_ = smaa, fsr_ = fsr;
    if (!smaa) drop_images(smaa_images_);
    if (!fsr) drop_images(fsr_images_);
    if (!smaa && !fsr) return r;
    make_shared();
    ImageWrites writes;
    if (smaa) {
        make_smaa();
        const bool resize = !smaa_images_[0].image || smaa_images_[0].width != w || smaa_images_[0].height != h;
        smaa_ = make_images(smaa_images_, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "anti-aliasing (SMAA)", kEdgesFormat);
        if (smaa_) {
            // Only the colour input comes from the caller and can change between presents at the same size.
            writes.add(smaa_sets_[0], 0, linear_, source);
            writes.add(smaa_sets_[2], 0, linear_, source);
            if (resize) {
                smaa_metrics_[0] = 1.0f / float(w);
                smaa_metrics_[1] = 1.0f / float(h);
                smaa_metrics_[2] = float(w);
                smaa_metrics_[3] = float(h);
                writes.add(smaa_sets_[1], 0, linear_, smaa_images_[0].view);
                writes.add(smaa_sets_[0], 1, linear_, area_.view);
                writes.add(smaa_sets_[1], 1, linear_, area_.view);
                writes.add(smaa_sets_[2], 1, linear_, smaa_images_[1].view);
                for (VkDescriptorSet set : smaa_sets_) writes.add(set, 2, nearest_, search_.view);
            }
            r.view = smaa_images_[2].view;
        }
    }
    if (fsr) {
        make_fsr();
        const bool resize = !fsr_images_[0].image || fsr_images_[0].width != out_w || fsr_images_[0].height != out_h;
        fsr_ = make_images(fsr_images_, out_w, out_h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "upscaling (FSR 1)", kFormat);
        if (fsr_) {
            if (resize || w != fsr_input_width_ || h != fsr_input_height_) {
                fsr::easu_constants(w, h, out_w, out_h, fsr_push_[0]);
                fsr_input_width_ = w;
                fsr_input_height_ = h;
            }
            if (resize || sharpness != fsr_sharpness_) {
                fsr::rcas_constants(sharpness, fsr_push_[1]);
                fsr_sharpness_ = sharpness;
            }
            writes.add(fsr_sets_[0], 0, linear_, r.view);
            if (resize) {
                for (auto& push : fsr_push_) {
                    push[16] = out_w;
                    push[17] = out_h;
                }
                writes.add(fsr_sets_[0], 1, VK_NULL_HANDLE, fsr_images_[0].view);
                writes.add(fsr_sets_[1], 0, linear_, fsr_images_[0].view);
                writes.add(fsr_sets_[1], 1, VK_NULL_HANDLE, fsr_images_[1].view);
            }
            r = {fsr_images_[1].view, out_w, out_h};
        }
    }
    vkUpdateDescriptorSets(gpu.device, writes.count, writes.writes, 0, nullptr);
    return r;
}

void Post::record(VkCommandBuffer cmd, Transitions& change) {
    constexpr VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (smaa_) {
        if (!tables_uploaded_) {
            const struct {
                Image* image;
                VkDeviceSize offset;
            } uploads[] = {{&area_, 0}, {&search_, sizeof tables::areaTexBytes}};
            for (const auto& u : uploads) change.add(u.image->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            change.record(cmd);
            for (const auto& u : uploads) {
                VkBufferImageCopy region{};
                region.bufferOffset = u.offset;
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.imageExtent = {u.image->width, u.image->height, 1};
                vkCmdCopyBufferToImage(cmd, tables_.buffer, u.image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                change.add(u.image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, read);
            }
            tables_uploaded_ = true;
        }
        const VkViewport viewport{0, 0, smaa_metrics_[2], smaa_metrics_[3], 0, 1};
        const VkRect2D scissor{{0, 0}, {smaa_images_[0].width, smaa_images_[0].height}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdPushConstants(cmd, smaa_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof smaa_metrics_, smaa_metrics_);
        for (uint32_t pass = 0; pass < 3; ++pass) {
            Image& out = smaa_images_[pass];
            change.add(out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            change.record(cmd);
            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = out.view;
            ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = pass == 2 ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;  // edge detection discards the rest
            ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {out.width, out.height}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &ca;
            vkCmdBeginRendering(cmd, &ri);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, smaa_pipelines_[pass]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, smaa_layout_, 0, 1, &smaa_sets_[pass], 0, nullptr);
            vkCmdDraw(cmd, 3, 1, 0, 0);
            vkCmdEndRendering(cmd);
            change.add(out.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, read);
        }
    }
    if (fsr_) {
        for (uint32_t pass = 0; pass < 2; ++pass) {
            Image& out = fsr_images_[pass];
            change.add(out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            change.record(cmd);
            const auto& push = fsr_push_[pass];
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fsr_pipelines_[pass]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fsr_layout_, 0, 1, &fsr_sets_[pass], 0, nullptr);
            vkCmdPushConstants(cmd, fsr_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
            vkCmdDispatch(cmd, (out.width + 15) / 16, (out.height + 15) / 16, 1);  // a 16x16 tile a group
            change.add(out.image, VK_IMAGE_LAYOUT_GENERAL, read);
        }
    }
}

}  // namespace qilin::host
