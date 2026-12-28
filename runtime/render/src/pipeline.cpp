// Programs (their Vulkan objects come from the pipeline store, pipeline_store.hpp), graphics and compute pipelines (the
// store builds them), samplers, the views textures are sampled through, and the renderer's own objects (stand-ins for
// unbound resources, the masked clear's pipeline).
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "cover.hpp"
#include "pipeline_store.hpp"
#include "replayer.hpp"

namespace nx::render::detail {

using qilin::host::check;

namespace {

#include "builtin_spv.inc"

VkShaderModule module(const qilin::host::Gpu& gpu, std::span<const uint32_t> words) {
    auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = words.size() * 4;
    ci.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(gpu.device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

VkSamplerAddressMode wrap(uint32_t w, bool mirror_clamp) {
    switch (w) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 2:  // MIRROR_CLAMP, MIRROR_CLAMP_TO_EDGE, MIRROR_CLAMP_TO_BORDER: mirrored once, then clamped (the
        case 3:  // border kinds to the edge: Vulkan has no mirror-to-border); repeated mirrors where the device can't
        case 4:
            return mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 6: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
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

uint64_t hash_bytes(const void* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t k = 0; k < n; ++k) h = (h ^ b[k]) * 0x100000001b3ull;
    return h;
}

}  // namespace

void Program::set_stages(std::vector<ShaderStage> bindings) {
    stages = std::move(bindings);
    stage_indexes.fill(0);
    for (size_t i = 0; i < stages.size(); ++i) {
        if (!stages[i].info) continue;
        const size_t stage = size_t(stages[i].info->stage);
        if (stage < stage_indexes.size() && !stage_indexes[stage]) stage_indexes[stage] = i + 1;
    }
}

// ---- programs ---------------------------------------------------------------------------------------------------

Program* Replayer::program(ProgramId id) {
    Program* p = last_program_;
    if (p && id == last_program_id_) {
        if (stats_on_) ++stats_[kProgramLookupsReused];
    } else {
        const auto it = programs_.find(id);
        if (it == programs_.end()) return nullptr;
        last_program_id_ = id;
        p = last_program_ = &it->second;
    }
    if (!p->made && presents_seen_ >= p->retry_at) make_program(*p);
    return p;
}

void Replayer::make_program(Program& p) {
    const CostScope cost(*this, kCostProgram);
    static int missing = 0;
    p.made = true;
    const ProgramTemplate* t = store_->program(p.stages);
    p.shared = t;
    p.valid = t->valid;
    if (t->again) {  // memory was short: tried again in a few seconds
        note(missing, 20, "no memory for a program just now: tried again in a moment");
        p.made = false;
        p.retry_at = presents_seen_ + 180;
        return;
    }
    if (!t->stage_mask) {
        note(missing, 20, "a program with a stage the shader pack doesn't have: its draws are skipped");
        return;
    }
    if (!t->valid) note(missing, 20, "a translated program the device refused (vkCreateShaderModule)");
    p.compute = t->compute;
    p.modules = t->modules;
    p.set_layouts = t->set_layouts;
    p.set_kinds = t->set_kinds;
    p.used_sets = 0;
    for (size_t s = 0; s < t->sets.size(); ++s)
        if (!t->sets[s].empty()) p.used_sets |= 1u << s;
    p.layout = t->layout;
    p.buffer_places.clear();
    p.texture_uses.clear();
    p.sampled_images = false;
    p.only_bound_handles = true;
    for (auto& places : p.uniform_places) places.clear();
    p.uniform_inputs = {};
    if (p.set_kinds[0] == SetKind::offsets) p.uniform_places[0].push_back({0, 0, Program::kSupport});
    const auto reach_of = [&](Stage stage, const nx::gpu::UniformBuffer& u) {
        const auto& all = t->reach[std::min<size_t>(size_t(stage), 5)];
        const auto it = std::ranges::find_if(all, [&](const UniformReach& r) { return r.set == u.set && r.binding == u.binding; });
        return it == all.end() ? UINT32_MAX : it->bytes;
    };
    for (size_t k = 0; k < p.stages.size(); ++k) {
        const auto& info = *p.stages[k].info;
        for (const auto& u : info.uniform_buffers) {
            if (u.set >= t->sets.size()) continue;
            const uint32_t reach = reach_of(info.stage, u);
            if (p.set_kinds[u.set] == SetKind::offsets) {
                p.uniform_places[u.set].push_back({u.binding, u.slot, k, reach});
                // The generated storage and texture banks follow bindings. Constants only
                // follow guest copies. An application uniform depends on both.
                auto& inputs = p.uniform_inputs[u.set];
                if (u.slot < Program::kUniformSlots && u.slot != 1)
                    inputs.slots.push_back(uint8_t(Program::uniform_input(std::min<size_t>(size_t(info.stage), 5), u.slot)));
                inputs.guest_copies |= u.slot == 1 || (u.slot >= 3 && u.slot < Program::kUniformSlots);
            } else {
                // A shared descriptor may be used farther into the buffer by another stage.
                const auto& set = t->sets[u.set];
                const auto b = std::ranges::find(set, u.binding, &SetBinding::binding);
                const uint32_t extent = b != set.end() && std::has_single_bit(b->stages) ? reach : UINT32_MAX;
                p.buffer_places.push_back({k, u.set, u.binding, u.slot, extent, std::nullopt});
            }
        }
        for (const auto& b : info.storage_buffers)
            if (b.set < t->sets.size())
                p.buffer_places.push_back({k, b.set, b.binding, 0, 0, Program::StorageLocation::decode(info.stage, p.compute, b)});
        const bool vertex = info.stage != Stage::fragment && info.stage != Stage::compute;
        const auto add_texture = [&](const nx::gpu::TextureBinding& binding, bool storage) {
            const bool buffer = is_buffer_texture(binding.sampler_type);
            const auto handle = Program::HandleLocation::decode(info.stage, binding.handle_bank, binding.handle_word);
            p.texture_uses.push_back({&binding, handle, std::max(binding.array_length, 1u), storage, buffer, vertex,
                                      uint8_t(texture_descriptor_type(binding, storage))});
            p.sampled_images |= !storage && !buffer;
            p.only_bound_handles &= handle.kind == Program::HandleLocation::bound;
        };
        for (const auto& binding : info.textures) add_texture(binding, false);
        for (const auto& binding : info.images) add_texture(binding, true);
    }
    for (auto& places : p.uniform_places)
        std::ranges::stable_sort(places, {}, &Program::UniformPlace::binding);
}

// The objects are the store's (shared by every program with the same code): only forgotten here.
void Replayer::destroy_program_objects(Program& p) {
    p.modules = {};
    p.set_layouts = {};
    p.layout = VK_NULL_HANDLE;
    p.shared = nullptr;
    p.in_place.reset();
    p.made = false;
}

// ---- pipelines --------------------------------------------------------------------------------------------------

// The store's (built, or a stand-in while a worker builds it, or none: MissingPipeline; `must`: built, waited for).
// An optimized pipeline that replaces a fast-linked one retires that one with the frame.
VkPipeline Replayer::graphics_pipeline(Program& p, DrawKeyResult& state, bool& waiting, bool must) {
    const CostScope cost(*this, kCostPipeline);
    waiting = false;
    if (!p.shared) return VK_NULL_HANDLE;
    VkPipeline retired = VK_NULL_HANDLE;
    const VkPipeline pl = store_->graphics(*p.shared, state.key, waiting, retired, must, &state.entry);
    if (retired) cur_->retired_pipelines.push_back(retired);
    return pl;
}

VkPipeline Replayer::compute_pipeline(Program& p) {
    const CostScope cost(*this, kCostPipeline);
    return p.shared ? store_->compute(*p.shared, true) : VK_NULL_HANDLE;
}

// While pipelines are built ahead: a bar along the bottom of the picture, white for what's done over dark grey (a
// copy of pixels into the image, so no pipeline of its own). 8-bit RGBA and BGRA pictures only.
void Replayer::draw_progress(GpuImage& img) {
    if (!store_->options().progress_bar) return;
    const PipelinePrebuild p = store_->prebuild_progress();
    if (!p.running || !p.total) return;
    if (img.format != VK_FORMAT_R8G8B8A8_UNORM && img.format != VK_FORMAT_B8G8R8A8_UNORM &&
        img.format != VK_FORMAT_R8G8B8A8_SRGB && img.format != VK_FORMAT_B8G8R8A8_SRGB) return;
    const uint32_t h = std::clamp(img.height / 90, 2u, 12u), w = img.width;
    if (img.height <= h) return;
    const uint32_t lit = uint32_t(uint64_t(w) * std::min(p.done, p.total) / p.total);
    const Slice sl = upload_memory(VkDeviceSize(w) * h * 4, 16);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t px = x < lit ? 0xFFFFFFFFu : 0xFF404040u;
            std::memcpy(sl.data + (VkDeviceSize(y) * w + x) * 4, &px, 4);
        }
    VkBufferImageCopy r{};
    r.bufferOffset = sl.offset;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageOffset = {0, int32_t(img.height - h), 0};
    r.imageExtent = {w, h, 1};
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);  // after the picture's copy into it (a write after a write)
    vkCmdCopyBufferToImage(cur_->cmd, sl.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    img.changed_levels |= 1u;
}

// ---- samplers and views -----------------------------------------------------------------------------------------

void Replayer::destroy_sampler(VkSampler s) {
    custom_border_samplers_.erase(s);
    vkDestroySampler(gpu_.device, s, nullptr);
    set_cache_.forget(s, VK_OBJECT_TYPE_SAMPLER);
}

VkSampler Replayer::sampler(const SamplerDesc& d, float forced) {
    auto ci = vk<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    const uint32_t m = d.min_filter;
    ci.magFilter = d.mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = (m == 1 || m == 3 || m == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = (m == 4 || m == 5) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    const bool mirror_clamp = gpu_.mirror_clamp_to_edge;
    ci.addressModeU = wrap(d.wrap_s, mirror_clamp), ci.addressModeV = wrap(d.wrap_t, mirror_clamp),
    ci.addressModeW = wrap(d.wrap_r, mirror_clamp);
    const float max_bias = gpu_.properties.limits.maxSamplerLodBias;
    ci.mipLodBias = std::isnan(d.lod_bias) ? 0.0f : std::clamp(d.lod_bias, -max_bias, max_bias);
    // The override raises mipmapped samplers' anisotropy (not depth-compare ones: shadow maps keep their own; nor
    // point-sampled ones: which texels an anisotropic nearest filter mixes is the driver's choice, and some blur them).
    const bool raised = SamplerEntry::honors_override(d);
    const float anisotropy = std::isnan(d.max_anisotropy) ? 1.0f : d.max_anisotropy;
    const float aniso = raised ? std::max(anisotropy, forced) : anisotropy;
    if (aniso > 1 && gpu_.max_anisotropy > 1) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = std::min(aniso, gpu_.max_anisotropy);
    }
    ci.compareEnable = d.compare_mode == 1;
    ci.compareOp = d.compare_func >= 1 && d.compare_func <= 8 ? VkCompareOp(d.compare_func - 1) : VK_COMPARE_OP_ALWAYS;
    ci.minLod = std::isfinite(d.min_lod) ? std::max(d.min_lod, 0.0f) : 0.0f;
    // No mipmapping: level 0 only, whatever the minimum LOD (NVN, as GL, samples the base level with a non-mipmap
    // filter; the minimum still makes the LOD positive, so the minifying filter is chosen). A minimum of 0.5 or more
    // was kept, and Vulkan's level selection then read level 1 or smaller. Never maxLod under minLod
    // (VUID-VkSamplerCreateInfo-maxLod-01973).
    if (m <= 1) ci.minLod = std::min(ci.minLod, 0.25f);
    const float maximum_lod = std::isfinite(d.max_lod) ? d.max_lod : VK_LOD_CLAMP_NONE;
    ci.maxLod = std::max(ci.minLod, m <= 1 ? 0.25f : maximum_lod);
    // The border colour: any the game sets where the device has custom border colours (and room for another such
    // sampler), else the nearest of Vulkan's three (border_color). Only for a sampler that reads its border.
    const bool reads_border = ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                              ci.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                              ci.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    ci.borderColor = reads_border ? border_color(d.border, gpu_.custom_border_color)
                                   : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    // NVN's MIN and MAX reductions (min-max depth pyramids, for one): the texels' minimum or maximum, not their
    // weighted average, which every sampler used to give.
    auto reduction = vk<VkSamplerReductionModeCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO);
    reduction.reductionMode = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
    if (gpu_.sampler_minmax && (d.reduction == 1 || d.reduction == 2) && !ci.compareEnable) {
        reduction.reductionMode = d.reduction == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX;
        ci.pNext = &reduction;
    }
    bool is_custom = ci.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    auto key = SamplerCache::key(ci, uint32_t(reduction.reductionMode), is_custom ? d.border : nullptr);
    if (const VkSampler found = samplers_.find(key)) return found;
    // Only new custom samplers consume another slot. Reuse a cached custom colour even at the device's limit.
    if (is_custom && custom_border_samplers_.size() >= gpu_.max_custom_border_samplers) {
        is_custom = false;
        ci.borderColor = border_color(d.border, false);
        key = SamplerCache::key(ci, uint32_t(reduction.reductionMode));
        if (const VkSampler found = samplers_.find(key)) return found;
    }
    auto custom = vk<VkSamplerCustomBorderColorCreateInfoEXT>(VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT);
    if (is_custom) {
        for (int k = 0; k < 4; ++k) custom.customBorderColor.float32[k] = d.border[k];
        custom.format = VK_FORMAT_UNDEFINED;  // (customBorderColorWithoutFormat)
        custom.pNext = ci.pNext;
        ci.pNext = &custom;
    }
    // What the cache evicts may be in this frame's descriptor sets (and those of frames before it): destroyed with
    // the frame. Grow the retirement list before the cache can drop ownership of that handle.
    if (cur_ && samplers_.size() == SamplerCache::kLimit) {
        cur_->retired_samplers.emplace_back();
        cur_->retired_samplers.pop_back();
    }
    VkSampler s = VK_NULL_HANDLE;
    with_room([&] { return vkCreateSampler(gpu_.device, &ci, nullptr, &s); }, "vkCreateSampler");
    VkSampler evicted;
    try {
        if (is_custom) custom_border_samplers_.insert(s);
        evicted = samplers_.add(key, s, dummy_sampler_);
    } catch (...) {
        destroy_sampler(s);
        throw;
    }
    if (evicted) {
        ++sampler_stamp_;
        if (cur_) cur_->retired_samplers.push_back(evicted);
        else destroy_sampler(evicted);
    }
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

VkImageView Replayer::sample_view(Texture& t, const TexUse& u) {
    if (!u.entry || !t.gpu) return sample_view(t, u.view, u.sampler_type, u.storage);
    PoolEntry& e = *u.entry;
    auto& cached = e.image_views[u.storage];
    if (!cached.matches(t.gpu.serial, u.sampler_type))
        cached = {t.gpu.serial, sample_view(t, e.view, u.sampler_type, u.storage), u.sampler_type & PoolEntry::ImageView::kShapeBits};
    return cached.made;
}

VkFormat Replayer::view_format(const Texture& t, const TextureView& view, bool storage, HostFormat& host) {
    const GpuImage& img = t.gpu;
    host = t.format;
    if (!view.nvn_format || view.nvn_format == t.desc.nvn_format || img.format != t.format.vk ||
        img.aspect != VK_IMAGE_ASPECT_COLOR_BIT)
        return img.format;
    const HostFormat f = host_format(view.nvn_format);
    const VkFormatFeatureFlags need = storage ? VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT : VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (f.bytes != t.format.bytes || f.block_width != t.format.block_width || f.block_height != t.format.block_height ||
        f.aspect != t.format.aspect || f.upload != t.format.upload || !(optimal_features(gpu_, f.vk) & need))
        return img.format;
    host = f;
    return f.vk;
}

void Replayer::fit_view(Texture& t, const TexUse& u) {
    HostFormat host;
    const VkFormat format = view_format(t, u.view, u.storage, host);
    if (u.storage || (format != t.gpu.format && format != srgb_twin(t.gpu.format))) open_image(t);
}

std::pair<uint32_t, uint32_t> Replayer::texture_view_layers(const GpuImage& img, const TextureView& view,
                                                               uint32_t sampler_type) {
    const VkImageViewType type = view_type(sampler_type);
    uint32_t base_layer = std::min(view.base_layer, img.layers - 1);
    uint32_t layers = view.layers ? std::min(view.layers, img.layers - base_layer) : img.layers - base_layer;
    switch (type) {
        case VK_IMAGE_VIEW_TYPE_1D:
        case VK_IMAGE_VIEW_TYPE_2D:
        case VK_IMAGE_VIEW_TYPE_3D: layers = 1; break;
        case VK_IMAGE_VIEW_TYPE_CUBE:
            if (img.layers - base_layer < 6) return {0, 0};
            layers = 6;
            break;
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            layers -= layers % 6;
            if (!layers) return {0, 0};
            break;
        default: break;
    }
    return {base_layer, layers};
}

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

    HostFormat vf;
    const VkFormat format = view_format(t, view, storage, vf);
    VkImageAspectFlags aspect = img.aspect;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) aspect = VK_IMAGE_ASPECT_DEPTH_BIT;

    uint32_t base_level = std::min(view.base_level, img.levels - 1);
    uint32_t levels = view.levels ? std::min(view.levels, img.levels - base_level) : img.levels - base_level;
    if (storage) levels = 1;
    const auto [base_layer, layers] = texture_view_layers(img, view, sampler_type);
    if (!layers) return VK_NULL_HANDLE;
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
    const uint64_t key = hash_bytes(&k, sizeof k) & (UINT64_MAX >> 1);
    const auto hint = img.views.lower_bound(key);
    if (hint != img.views.end() && hint->first == key) return hint->second;
    auto ci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    auto usage = vk<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    usage.usage = storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.pNext = &usage;
    ci.image = img.image;
    ci.viewType = type;
    ci.format = format;
    ci.components = comps;
    ci.subresourceRange = {aspect, base_level, levels, base_layer, layers};
    return create_cached_view(img.views, hint, key, ci);
}

VkImageView Replayer::dummy_view(uint32_t sampler_type, bool storage) {
    const VkImageViewType type = view_type(sampler_type);
    const uint64_t key = uint64_t(type) * 2 + (storage ? 1 : 0);
    const auto hint = dummy_views_.lower_bound(key);
    if (hint != dummy_views_.end() && hint->first == key) return hint->second;
    GpuImage& img = type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? dummy_1d_
                    : type == VK_IMAGE_VIEW_TYPE_3D                                      ? dummy_3d_
                                                                                         : dummy_2d_;
    auto ci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    ci.image = img.image;
    ci.viewType = type;
    ci.format = img.format;
    const uint32_t layers = type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? 6 : 1;
    ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    return create_cached_view(dummy_views_, hint, key, ci);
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
    dummy_buffer_ = host_buffer(0x10000, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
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

bool Replayer::init_camera_motion() {
    camera_motion_checked_ = true;
    if (!gpu_.fsr3_storage_images ||
        !(optimal_features(gpu_, VK_FORMAT_R16G16_SFLOAT) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return false;

    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu_.physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu_.physical, &count, families.data());
    if (gpu_.family >= count || !(families[gpu_.family].queueFlags & VK_QUEUE_COMPUTE_BIT)) return false;

    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    auto set = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    set.bindingCount = uint32_t(std::size(bindings));
    set.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(gpu_.device, &set, nullptr, &camera_motion_set_) != VK_SUCCESS) return false;
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 20 * sizeof(float)};
    auto layout = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout.setLayoutCount = layout.pushConstantRangeCount = 1;
    layout.pSetLayouts = &camera_motion_set_;
    layout.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(gpu_.device, &layout, nullptr, &camera_motion_layout_) != VK_SUCCESS) return false;
    const VkShaderModule shader = module(gpu_, kSceneMotionComp);
    if (!shader) return false;
    auto pipeline = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    pipeline.stage = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = shader;
    pipeline.stage.pName = "main";
    pipeline.layout = camera_motion_layout_;
    const VkResult made = vkCreateComputePipelines(gpu_.device, store_->cache(), 1, &pipeline, nullptr,
                                                   &camera_motion_pipeline_);
    vkDestroyShaderModule(gpu_.device, shader, nullptr);
    return made == VK_SUCCESS;
}

bool Replayer::init_object_motion() {
    object_motion_checked_ = true;
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    auto set = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    set.bindingCount = uint32_t(std::size(bindings));
    set.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(gpu_.device, &set, nullptr, &object_motion_set_) != VK_SUCCESS) return false;
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(float)};
    auto layout = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout.setLayoutCount = layout.pushConstantRangeCount = 1;
    layout.pSetLayouts = &object_motion_set_;
    layout.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(gpu_.device, &layout, nullptr, &object_motion_layout_) != VK_SUCCESS) return false;
    const VkShaderModule shader = module(gpu_, kSceneObjectMotionComp);
    if (!shader) return false;
    auto pipeline = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    pipeline.stage = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = shader;
    pipeline.stage.pName = "main";
    pipeline.layout = object_motion_layout_;
    const VkResult made = vkCreateComputePipelines(gpu_.device, store_->cache(), 1, &pipeline, nullptr,
                                                   &object_motion_pipeline_);
    vkDestroyShaderModule(gpu_.device, shader, nullptr);
    return made == VK_SUCCESS;
}

void Replayer::destroy_pipeline_objects() {
    const VkDevice dev = gpu_.device;
    if (object_motion_pipeline_) vkDestroyPipeline(dev, object_motion_pipeline_, nullptr);
    if (object_motion_layout_) vkDestroyPipelineLayout(dev, object_motion_layout_, nullptr);
    if (object_motion_set_) vkDestroyDescriptorSetLayout(dev, object_motion_set_, nullptr);
    destroy_image(previous_scene_color_);
    if (camera_motion_pipeline_) vkDestroyPipeline(dev, camera_motion_pipeline_, nullptr);
    if (camera_motion_layout_) vkDestroyPipelineLayout(dev, camera_motion_layout_, nullptr);
    if (camera_motion_set_) vkDestroyDescriptorSetLayout(dev, camera_motion_set_, nullptr);
    destroy_image(camera_motion_);
    for (auto& [id, p] : programs_) destroy_program_objects(p);
    last_program_ = nullptr;
    programs_.clear();
    for (auto& [k, pl] : clear_pipelines_)
        if (pl) vkDestroyPipeline(dev, pl, nullptr);
    clear_pipelines_.clear();
    samplers_.each([&](VkSampler s) { vkDestroySampler(dev, s, nullptr); });
    samplers_.clear();
    custom_border_samplers_.clear();
    dummy_sampler_ = VK_NULL_HANDLE;
    for (auto& [k, v] : dummy_views_) vkDestroyImageView(dev, v, nullptr);
    dummy_views_.clear();
    for (GpuImage* img : {&dummy_1d_, &dummy_2d_, &dummy_3d_}) destroy_image(*img);
    if (dummy_texel_) vkDestroyBufferView(dev, dummy_texel_, nullptr);
    if (dummy_storage_texel_) vkDestroyBufferView(dev, dummy_storage_texel_, nullptr);
    memory_->destroy(dummy_buffer_);
    if (clear_vs_) vkDestroyShaderModule(dev, clear_vs_, nullptr);
    for (VkShaderModule m : clear_fs_)
        if (m) vkDestroyShaderModule(dev, m, nullptr);
    if (clear_layout_) vkDestroyPipelineLayout(dev, clear_layout_, nullptr);
    store_->shutdown(!lost_);  // its pipelines, modules, layouts and cache (saved first)
    texture_pools_.clear();
    sampler_pools_.clear();
    selected_texture_pool_ = {};
    selected_sampler_pool_ = {};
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
    blend.colorWriteMask = mask & 0xF;
    auto cb = vk<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    const bool stencil = mask == kStencilClear;
    auto ds = vk<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    ds.stencilTestEnable = VK_TRUE;
    ds.front = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0};
    ds.back = ds.front;
    static constexpr VkDynamicState kDynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                                  VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    auto dyn = vk<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dyn.dynamicStateCount = stencil ? 4 : 2;
    dyn.pDynamicStates = kDynamic;
    auto ri = vk<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    if (stencil) cb.attachmentCount = ri.colorAttachmentCount = 0, ri.stencilAttachmentFormat = format;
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
    if (stencil) gi.pDepthStencilState = &ds;
    gi.pDynamicState = &dyn;
    gi.layout = layout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(gpu.device, cache, 1, &gi, nullptr, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pl;
}

}  // namespace nx::render::detail
