// Building the pipelines (pipeline_store.hpp): the worker queue, programs' modules and layouts, graphics pipelines
// whole or linked from stage libraries, compute pipelines, and building ahead from the record and the shader pack.
//
// A program's layout follows the translated SPIR-V's (runtime/gpu/README.md): set 0 uniform buffers, 1 storage
// buffers, 2 textures, 3 images; each stage has its own binding range, and set 0 binding 0 (outside them all) is the
// support buffer every stage shares.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "pipeline_store.hpp"

namespace nx::render::detail {

using qilin::host::check;

namespace {

using Clock = std::chrono::steady_clock;

uint64_t ns_since(Clock::time_point t) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
}

PipelineStore* g_attached = nullptr;  // the attached renderer's (main thread)

// The device's VK_EXT_graphics_pipeline_library with fast linking, as the host enabled it (where its Gpu says so).
template <class G>
bool device_has_library(const G& g) {
    if constexpr (requires { g.graphics_pipeline_library; g.gpl_fast_linking; })
        return g.graphics_pipeline_library && g.gpl_fast_linking;
    else
        return false;
}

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

void add(std::vector<SetBinding>& set, uint32_t binding, VkDescriptorType type, uint32_t count, VkShaderStageFlags st) {
    for (SetBinding& b : set)
        if (b.binding == binding) {
            b.stages |= st;
            return;
        }
    set.push_back({binding, type, std::max(count, 1u), st});
}

bool is_buffer_texture(uint32_t sampler_type) {
    return (sampler_type & nx::gpu::kSamplerDimMask) == nx::gpu::kSamplerBuffer;
}

// The gpu library's depth remap (nx::gpu::kDepthRemapSpecId): a bool specialization constant in every stage that
// writes gl_Position; true makes the stage end with z = (z + w) / 2, NVN's -1..1 clip depth as Vulkan's 0..1.
constexpr uint32_t kDepthRemapSpecId = 1;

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

bool has_depth(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT ||
           f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
bool has_stencil(VkFormat f) {
    return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// The dynamic states of every draw pipeline, by the library part they belong to (vertex input, pre-rasterization,
// fragment shader, fragment output). A whole pipeline takes them all.
constexpr VkDynamicState kVertexInputDynamic[] = {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                                                  VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
                                                  VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
constexpr VkDynamicState kPreRasterDynamic[] = {
    VK_DYNAMIC_STATE_VIEWPORT,  VK_DYNAMIC_STATE_SCISSOR,    VK_DYNAMIC_STATE_LINE_WIDTH,
    VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
    VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE};
constexpr VkDynamicState kFragmentDynamic[] = {
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,       VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,  VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,    VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,  VK_DYNAMIC_STATE_STENCIL_REFERENCE};
constexpr VkDynamicState kOutputDynamic[] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS};

// Everything vkCreateGraphicsPipelines reads for one key, filled once; the create info points into it (never
// copied or moved).
struct GraphicsBuild {
    VkBool32 remap = VK_TRUE;
    VkSpecializationMapEntry entry{kDepthRemapSpecId, 0, sizeof(VkBool32)};
    VkSpecializationInfo spec{1, &entry, sizeof(VkBool32), &remap};
    std::vector<VkPipelineShaderStageCreateInfo> pre_raster, fragment;
    std::vector<VkVertexInputAttributeDescription> attribs;
    std::vector<VkVertexInputBindingDescription> bindings;
    VkPipelineVertexInputStateCreateInfo vi = vk<VkPipelineVertexInputStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    VkPipelineInputAssemblyStateCreateInfo ia = vk<VkPipelineInputAssemblyStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    VkPipelineViewportStateCreateInfo vp = vk<VkPipelineViewportStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    VkPipelineViewportDepthClipControlCreateInfoEXT clip = vk<VkPipelineViewportDepthClipControlCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT);
    VkPipelineRasterizationStateCreateInfo rs = vk<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    VkPipelineMultisampleStateCreateInfo ms = vk<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    VkPipelineDepthStencilStateCreateInfo ds = vk<VkPipelineDepthStencilStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    std::array<VkPipelineColorBlendAttachmentState, 8> blends{};
    std::array<VkFormat, 8> formats{};
    VkPipelineColorBlendStateCreateInfo cb = vk<VkPipelineColorBlendStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    VkPipelineRenderingCreateInfo ri = vk<VkPipelineRenderingCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    std::vector<VkDynamicState> dynamic;
    VkPipelineDynamicStateCreateInfo dyn = vk<VkPipelineDynamicStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);

    GraphicsBuild(const ProgramTemplate& p, const PipelineKey& key) {
        // The depth remap goes in the last stage before the rasterizer only.
        size_t last = size_t(Stage::vertex);
        for (Stage s : {Stage::tess_eval, Stage::geometry})
            if (p.modules[size_t(s)]) last = size_t(s);
        for (size_t s = 0; s < 5; ++s)
            if (p.modules[s]) {
                auto st = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                st.stage = stage_bit(Stage(s));
                st.module = p.modules[s];
                st.pName = "main";
                if (key.depth_remap && s == last) st.pSpecializationInfo = &spec;
                (s == size_t(Stage::fragment) ? fragment : pre_raster).push_back(st);
            }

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
        vi.vertexBindingDescriptionCount = uint32_t(bindings.size());
        vi.pVertexBindingDescriptions = bindings.data();
        vi.vertexAttributeDescriptionCount = uint32_t(attribs.size());
        vi.pVertexAttributeDescriptions = attribs.data();
        ia.topology = VkPrimitiveTopology(key.topology_class);

        vp.viewportCount = vp.scissorCount = 1;
        clip.negativeOneToOne = VK_TRUE;
        if (key.negative_one_to_one) vp.pNext = &clip;
        rs.polygonMode = VkPolygonMode(key.polygon_mode);
        rs.depthClampEnable = key.depth_clamp ? VK_TRUE : VK_FALSE;
        rs.lineWidth = 1;
        ms.rasterizationSamples = VkSampleCountFlagBits(key.samples);
        ms.alphaToCoverageEnable = key.alpha_to_coverage;

        uint32_t color_count = 0;
        for (uint32_t k = 0; k < 8; ++k)
            if (key.color_formats[k]) color_count = k + 1;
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
        cb.logicOpEnable = key.logic_op_enable;
        cb.logicOp = VkLogicOp(key.logic_op);
        cb.attachmentCount = color_count;
        cb.pAttachments = blends.data();
        ri.colorAttachmentCount = color_count;
        ri.pColorAttachmentFormats = formats.data();
        const auto depth = VkFormat(key.depth_format);
        ri.depthAttachmentFormat = has_depth(depth) ? depth : VK_FORMAT_UNDEFINED;
        ri.stencilAttachmentFormat = has_stencil(depth) ? depth : VK_FORMAT_UNDEFINED;
    }

    void dynamic_states(std::span<const VkDynamicState> s) {
        dynamic.insert(dynamic.end(), s.begin(), s.end());
        dyn.dynamicStateCount = uint32_t(dynamic.size());
        dyn.pDynamicStates = dynamic.data();
    }
};

}  // namespace

// ---- the worker queue -------------------------------------------------------------------------------------------

CompileQueue::CompileQueue(unsigned threads) {
    for (unsigned k = 0; k < std::max(threads, 1u); ++k) threads_.emplace_back([this] { work(); });
}

CompileQueue::~CompileQueue() { stop(); }

bool CompileQueue::push(std::function<void()> job, Priority priority) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return false;
        (priority == Priority::now ? now_ : later_).push_back(std::move(job));
    }
    wake_.notify_one();
    return true;
}

void CompileQueue::work() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || !now_.empty() || !later_.empty(); });
            if (stopping_) return;
            auto& q = now_.empty() ? later_ : now_;
            job = std::move(q.front());
            q.pop_front();
            ++running_;
        }
        job();
        done_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(mutex_);
        if (--running_ == 0 && now_.empty() && later_.empty()) idle_.notify_all();
    }
}

void CompileQueue::wait_idle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return stopping_ || (running_ == 0 && now_.empty() && later_.empty()); });
}

size_t CompileQueue::queued() const {
    std::lock_guard lock(mutex_);
    return now_.size() + later_.size();
}

void CompileQueue::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        now_.clear();
        later_.clear();
    }
    wake_.notify_all();
    idle_.notify_all();
    for (std::thread& t : threads_)
        if (t.joinable()) t.join();
    threads_.clear();
}

// ---- the store --------------------------------------------------------------------------------------------------

bool PipelineStore::KeyBytesEqual::operator()(const PipelineKey& a, const PipelineKey& b) const {
    return std::memcmp(&a, &b, sizeof a) == 0;
}

PipelineStore::PipelineStore(qilin::host::Gpu& gpu, const PipelineOptions& options, int force_library)
    : gpu_(gpu), options_(options) {
    library_ = options_.pipeline_library && (force_library >= 0 ? force_library == 1 : device_has_library(gpu));
    unsigned threads = options_.threads;
    if (!threads) threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u);
    queue_ = std::make_unique<CompileQueue>(threads);
    open_files();
}

PipelineStore::~PipelineStore() { shutdown(); }

void PipelineStore::shutdown() {
    if (shut_) return;
    shut_ = true;
    queue_->stop();  // (builds running finish; the queued ones are dropped)
    {
        std::lock_guard lock(mutex_);
        save_stop_ = true;
    }
    save_wake_.notify_all();
    if (saver_.joinable()) saver_.join();
    write_files(true);
    if (g_attached == this) g_attached = nullptr;

    const VkDevice dev = gpu_.device;
    for (auto& [k, e] : graphics_) {
        if (e->pipeline) vkDestroyPipeline(dev, e->pipeline, nullptr);
        if (VkPipeline o = e->optimized.load()) vkDestroyPipeline(dev, o, nullptr);
    }
    graphics_.clear();
    hot_.clear();
    for (auto& [k, e] : compute_)
        if (e->pipeline) vkDestroyPipeline(dev, e->pipeline, nullptr);
    compute_.clear();
    for (auto& [k, l] : libraries_)
        if (l) vkDestroyPipeline(dev, l, nullptr);
    libraries_.clear();
    for (auto& [h, t] : templates_) {
        for (VkDescriptorSetLayout l : t->set_layouts)
            if (l) vkDestroyDescriptorSetLayout(dev, l, nullptr);
        if (t->layout) vkDestroyPipelineLayout(dev, t->layout, nullptr);
    }
    templates_.clear();
    for (auto& [h, m] : modules_)
        if (m) vkDestroyShaderModule(dev, m, nullptr);
    modules_.clear();
    if (cache_) vkDestroyPipelineCache(dev, cache_, nullptr);
    cache_ = VK_NULL_HANDLE;
}

void PipelineStore::wait_idle() { queue_->wait_idle(); }

// ---- modules and programs ---------------------------------------------------------------------------------------

VkShaderModule PipelineStore::module(const nx::gpu::ShaderInfo& info, const Hash128& hash) {
    {
        std::lock_guard lock(mutex_);
        if (auto it = modules_.find(hash); it != modules_.end()) return it->second;
    }
    auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = info.spirv.size() * 4;
    ci.pCode = info.spirv.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(gpu_.device, &ci, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    std::lock_guard lock(mutex_);
    const auto [it, fresh] = modules_.emplace(hash, m);
    if (!fresh && m) vkDestroyShaderModule(gpu_.device, m, nullptr);  // another thread made it meanwhile
    return it->second;
}

const ProgramTemplate* PipelineStore::program(std::span<const ShaderStage> stages) {
    std::array<const nx::gpu::ShaderInfo*, 6> infos{};
    bool complete = !stages.empty();
    for (const ShaderStage& st : stages) {
        if (!st.info || size_t(st.info->stage) >= 6) {
            complete = false;
            break;
        }
        infos[size_t(st.info->stage)] = st.info;
    }
    if (!complete) {
        static const ProgramTemplate invalid;
        return &invalid;
    }
    return program_from(infos);
}

const ProgramTemplate* PipelineStore::program_from(const std::array<const nx::gpu::ShaderInfo*, 6>& infos) {
    auto t = std::make_unique<ProgramTemplate>();
    KeyRecord r;
    for (size_t s = 0; s < 6; ++s)
        if (infos[s]) {
            r.stage_mask |= 1u << s;
            r.stages[s] = stage_hash(*infos[s]);
        }
    t->content = program_hash(r);
    t->stage_mask = r.stage_mask;
    t->stage_hashes = r.stages;
    t->infos = infos;
    {
        std::lock_guard lock(mutex_);
        if (auto it = templates_.find(t->content); it != templates_.end()) return it->second.get();
    }
    t->valid = t->stage_mask != 0;
    for (size_t s = 0; s < 6; ++s) {
        if (!infos[s]) continue;
        const nx::gpu::ShaderInfo& info = *infos[s];
        t->compute = t->compute || info.stage == Stage::compute;
        t->modules[s] = module(info, t->stage_hashes[s]);
        t->valid = t->valid && t->modules[s];
        const VkShaderStageFlags bit = stage_bit(info.stage);
        add(t->sets[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bit);  // the support buffer: one for every stage
        for (const auto& u : info.uniform_buffers)
            if (u.set < 4) add(t->sets[u.set], u.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bit);
        for (const auto& b : info.storage_buffers)
            if (b.set < 4) add(t->sets[b.set], b.binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, bit);
        for (const auto& x : info.textures)
            if (x.set < 4)
                add(t->sets[x.set], x.binding,
                    is_buffer_texture(x.sampler_type) ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                                                      : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    x.array_length, bit);
        for (const auto& x : info.images)
            if (x.set < 4)
                add(t->sets[x.set], x.binding,
                    is_buffer_texture(x.sampler_type) ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
                                                      : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    x.array_length, bit);
    }
    for (size_t s = 0; s < 4; ++s) {
        std::vector<VkDescriptorSetLayoutBinding> b;
        for (const SetBinding& sb : t->sets[s]) b.push_back({sb.binding, sb.type, sb.count, sb.stages, nullptr});
        auto ci = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        ci.bindingCount = uint32_t(b.size());
        ci.pBindings = b.data();
        check(vkCreateDescriptorSetLayout(gpu_.device, &ci, nullptr, &t->set_layouts[s]), "vkCreateDescriptorSetLayout");
    }
    auto li = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    li.setLayoutCount = 4;
    li.pSetLayouts = t->set_layouts.data();
    check(vkCreatePipelineLayout(gpu_.device, &li, nullptr, &t->layout), "vkCreatePipelineLayout");

    std::lock_guard lock(mutex_);
    const Hash128 content = t->content;
    const auto [it, fresh] = templates_.try_emplace(content, std::move(t));
    if (!fresh) {  // another thread made it meanwhile: ours goes
        for (VkDescriptorSetLayout l : t->set_layouts) vkDestroyDescriptorSetLayout(gpu_.device, l, nullptr);
        vkDestroyPipelineLayout(gpu_.device, t->layout, nullptr);
    }
    return it->second.get();
}

void PipelineStore::announce(std::span<const ShaderStage> stages) {
    if (!options_.prewarm || shut_) return;
    {
        std::lock_guard lock(mutex_);
        if (recorded_.empty()) return;
    }
    std::vector<ShaderStage> copy(stages.begin(), stages.end());
    queue_->push(
        [this, copy = std::move(copy)] {
            const ProgramTemplate* t = program(copy);
            if (t->valid) prewarm_records(*t);
        },
        CompileQueue::Priority::later);
}

// ---- graphics pipelines -----------------------------------------------------------------------------------------

PipelineStore::GraphicsEntry* PipelineStore::entry(const ProgramTemplate& t, const PipelineKey& key, bool& created) {
    std::lock_guard lock(mutex_);
    auto& e = graphics_[key];
    created = !e;
    if (!e) {
        e = std::make_unique<GraphicsEntry>();
        e->key = key;
        e->program = &t;
    }
    return e.get();
}

VkPipeline PipelineStore::graphics(const ProgramTemplate& t, const PipelineKey& key, bool& waiting,
                                   VkPipeline& retired) {
    waiting = false;
    retired = VK_NULL_HANDLE;
    GraphicsEntry* e = nullptr;
    if (auto it = hot_.find(key); it != hot_.end()) {
        e = it->second;
    } else {
        bool created = false;
        e = entry(t, key, created);
        hot_.emplace(key, e);
        record(t, &key);
    }
    if (e->state.load(std::memory_order_acquire) == 2) {
        if (VkPipeline o = e->optimized.exchange(VK_NULL_HANDLE)) retired = e->pipeline, e->pipeline = o;
        return e->pipeline;
    }
    if (options_.missing == MissingPipeline::skip) {
        if (!e->queued) {
            e->queued = true;
            queue_build(*e, CompileQueue::Priority::now);
        }
        skipped_.fetch_add(1, std::memory_order_relaxed);
        waiting = true;
        return VK_NULL_HANDLE;
    }
    const auto t0 = Clock::now();
    if (!claim_and_build(*e)) {  // a worker has it: wait for it
        std::unique_lock lock(mutex_);
        built_.wait(lock, [&] { return e->state.load(std::memory_order_acquire) == 2; });
    }
    waited_.add(ns_since(t0));
    return e->pipeline;
}

bool PipelineStore::claim_and_build(GraphicsEntry& e) {
    int free = 0;
    if (!e.state.compare_exchange_strong(free, 1)) return false;
    build(e);
    return true;
}

void PipelineStore::queue_build(GraphicsEntry& e, CompileQueue::Priority priority) {
    const bool ahead = priority == CompileQueue::Priority::later;
    queue_->push(
        [this, &e, ahead] {
            if (claim_and_build(e) && ahead) prewarmed_.fetch_add(1, std::memory_order_relaxed);
        },
        priority);
}

void PipelineStore::build(GraphicsEntry& e) {
    const auto t0 = Clock::now();
    VkPipeline p = VK_NULL_HANDLE;
    if (library_) {
        p = build_linked(*e.program, e.key, false);
        e.linked = p != VK_NULL_HANDLE;
    } else {
        p = build_plain(*e.program, e.key);
    }
    const uint64_t ns = ns_since(t0);
    if (p) {
        graphics_built_.add(ns);
        uint64_t slowest = slowest_ns_.load(std::memory_order_relaxed);
        while (ns > slowest && !slowest_ns_.compare_exchange_weak(slowest, ns)) {
        }
    } else {
        failed_.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 10) std::fprintf(stderr, "render: a graphics pipeline failed\n");
    }
    cache_dirty_.store(true, std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        e.pipeline = p;
        e.state.store(2, std::memory_order_release);
    }
    built_.notify_all();
    if (e.linked && options_.optimize_linked)
        queue_->push(
            [this, &e] {
                const auto t1 = Clock::now();
                if (VkPipeline o = build_linked(*e.program, e.key, true)) {
                    optimized_.add(ns_since(t1));
                    e.optimized.store(o, std::memory_order_release);
                    cache_dirty_.store(true, std::memory_order_relaxed);
                }
            },
            CompileQueue::Priority::later);
}

VkPipeline PipelineStore::build_plain(const ProgramTemplate& t, const PipelineKey& key) {
    GraphicsBuild b(t, key);
    b.dynamic_states(kVertexInputDynamic);
    b.dynamic_states(kPreRasterDynamic);
    b.dynamic_states(kFragmentDynamic);
    b.dynamic_states(kOutputDynamic);
    std::vector<VkPipelineShaderStageCreateInfo> stages = b.pre_raster;
    stages.insert(stages.end(), b.fragment.begin(), b.fragment.end());
    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &b.ri;
    gi.stageCount = uint32_t(stages.size());
    gi.pStages = stages.data();
    gi.pVertexInputState = &b.vi;
    gi.pInputAssemblyState = &b.ia;
    gi.pViewportState = &b.vp;
    gi.pRasterizationState = &b.rs;
    gi.pMultisampleState = &b.ms;
    gi.pDepthStencilState = &b.ds;
    gi.pColorBlendState = &b.cb;
    gi.pDynamicState = &b.dyn;
    gi.layout = t.layout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(gpu_.device, cache_, 1, &gi, nullptr, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pl;
}

// One of a pipeline's four library parts: 0 vertex input, 1 pre-rasterization shaders, 2 fragment shader, 3 fragment
// output. Each is made once for what it depends on (the shader parts: the program and little else).
VkPipeline PipelineStore::library_part(int part, const ProgramTemplate& t, const PipelineKey& key) {
    std::string id(1, char(part));
    auto take = [&](const auto& v) { id.append(reinterpret_cast<const char*>(&v), sizeof v); };
    switch (part) {
        case 0: take(key.attribs), take(key.binding_rates), take(key.topology_class); break;
        case 1:
            take(t.content), take(key.depth_remap), take(key.negative_one_to_one), take(key.polygon_mode);
            take(key.depth_clamp);
            break;
        case 2: take(t.content), take(key.samples), take(key.alpha_to_coverage); break;
        default:
            take(key.color_formats), take(key.depth_format), take(key.samples), take(key.alpha_to_coverage);
            take(key.logic_op_enable), take(key.logic_op), take(key.blend);
            break;
    }
    {
        std::lock_guard lock(mutex_);
        if (auto it = libraries_.find(id); it != libraries_.end()) return it->second;
    }
    const auto t0 = Clock::now();
    GraphicsBuild b(t, key);
    static constexpr VkGraphicsPipelineLibraryFlagsEXT kPart[4] = {
        VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    auto li = vk<VkGraphicsPipelineLibraryCreateInfoEXT>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
    li.flags = kPart[part];
    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &li;
    gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    if (options_.optimize_linked) gi.flags |= VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
    switch (part) {
        case 0:
            b.dynamic_states(kVertexInputDynamic);
            gi.pVertexInputState = &b.vi;
            gi.pInputAssemblyState = &b.ia;
            break;
        case 1:
            b.dynamic_states(kPreRasterDynamic);
            gi.stageCount = uint32_t(b.pre_raster.size());
            gi.pStages = b.pre_raster.data();
            gi.pViewportState = &b.vp;
            gi.pRasterizationState = &b.rs;
            gi.layout = t.layout;
            break;
        case 2:
            b.dynamic_states(kFragmentDynamic);
            gi.stageCount = uint32_t(b.fragment.size());
            gi.pStages = b.fragment.data();
            gi.pMultisampleState = &b.ms;
            gi.pDepthStencilState = &b.ds;
            gi.layout = t.layout;
            break;
        default:
            b.dynamic_states(kOutputDynamic);
            li.pNext = &b.ri;
            gi.pMultisampleState = &b.ms;
            gi.pColorBlendState = &b.cb;
            break;
    }
    gi.pDynamicState = &b.dyn;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(gpu_.device, cache_, 1, &gi, nullptr, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    libraries_built_.add(ns_since(t0));
    std::lock_guard lock(mutex_);
    const auto [it, fresh] = libraries_.emplace(id, pl);
    if (!fresh) vkDestroyPipeline(gpu_.device, pl, nullptr);  // another thread made it meanwhile
    return it->second;
}

VkPipeline PipelineStore::build_linked(const ProgramTemplate& t, const PipelineKey& key, bool optimize) {
    std::array<VkPipeline, 4> parts{};
    for (int k = 0; k < 4; ++k)
        if (!(parts[size_t(k)] = library_part(k, t, key))) return VK_NULL_HANDLE;
    const auto t0 = Clock::now();
    auto lib = vk<VkPipelineLibraryCreateInfoKHR>(VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
    lib.libraryCount = 4;
    lib.pLibraries = parts.data();
    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &lib;
    gi.flags = optimize ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0;
    gi.layout = t.layout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(gpu_.device, cache_, 1, &gi, nullptr, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (!optimize) links_.add(ns_since(t0));
    return pl;
}

// ---- compute pipelines ------------------------------------------------------------------------------------------

VkPipeline PipelineStore::compute(const ProgramTemplate& t) {
    ComputeEntry* e = nullptr;
    bool created = false;
    {
        std::lock_guard lock(mutex_);
        auto& slot = compute_[t.content];
        created = !slot;
        if (!slot) slot = std::make_unique<ComputeEntry>(), slot->program = &t;
        e = slot.get();
    }
    if (created) record(t, nullptr);
    if (e->state.load(std::memory_order_acquire) == 2) return e->pipeline;
    int free = 0;
    if (e->state.compare_exchange_strong(free, 1)) {
        const auto t0 = Clock::now();
        auto st = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        st.module = t.modules[size_t(Stage::compute)];
        st.pName = "main";
        auto ci = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        ci.stage = st;
        ci.layout = t.layout;
        VkPipeline pl = VK_NULL_HANDLE;
        if (vkCreateComputePipelines(gpu_.device, cache_, 1, &ci, nullptr, &pl) != VK_SUCCESS) {
            pl = VK_NULL_HANDLE;
            failed_.fetch_add(1, std::memory_order_relaxed);
        } else {
            compute_built_.add(ns_since(t0));
        }
        cache_dirty_.store(true, std::memory_order_relaxed);
        {
            std::lock_guard lock(mutex_);
            e->pipeline = pl;
            e->state.store(2, std::memory_order_release);
        }
        built_.notify_all();
    } else {
        std::unique_lock lock(mutex_);
        built_.wait(lock, [&] { return e->state.load(std::memory_order_acquire) == 2; });
    }
    return e->pipeline;
}

// ---- building ahead ---------------------------------------------------------------------------------------------

// The recorded states of this program, queued once (at the lowest priority).
void PipelineStore::prewarm_records(const ProgramTemplate& t) {
    std::vector<KeyRecord> records;
    {
        std::lock_guard lock(mutex_);
        auto it = recorded_.find(t.content);
        if (it == recorded_.end()) return;
        records = std::move(it->second);
        recorded_.erase(it);
    }
    for (const KeyRecord& r : records) {
        if (r.compute) {
            queue_->push(
                [this, &t] {
                    compute(t);
                    prewarmed_.fetch_add(1, std::memory_order_relaxed);
                },
                CompileQueue::Priority::later);
            continue;
        }
        bool created = false;
        GraphicsEntry* e = entry(t, r.key, created);
        if (created) queue_build(*e, CompileQueue::Priority::later);
    }
}

void PipelineStore::use_pack(const nx::gpu::ShaderPack* pack) {
    pack_started_ = true;
    if (!pack || (!options_.prewarm && !options_.prewarm_modules)) return;
    queue_->push(
        [this, pack] {
            // Every program of the pack by its stage hash (reading the pack's records).
            auto t0 = Clock::now();
            std::vector<std::pair<Hash128, const nx::gpu::ShaderInfo*>> found;
            for (const nx::gpu::ShaderKey& k : pack->keys())
                if (auto info = pack->find(k); info && *info) found.emplace_back(stage_hash(**info), *info);
            {
                std::lock_guard lock(mutex_);
                for (const auto& [h, info] : found) pack_index_.emplace(h, info);
            }
            pack_indexed_.n += found.size();
            pack_indexed_.ns += ns_since(t0);
            if (options_.prewarm_modules) {
                t0 = Clock::now();
                for (const auto& [h, info] : found) {
                    if (shut_) return;
                    module(*info, h);
                }
                modules_prewarmed_.n += found.size();
                modules_prewarmed_.ns += ns_since(t0);
            }
            if (!options_.prewarm) return;
            // The recorded states whose every stage the pack has.
            std::vector<std::array<const nx::gpu::ShaderInfo*, 6>> programs;
            {
                std::lock_guard lock(mutex_);
                for (const auto& [content, records] : recorded_) {
                    if (records.empty()) continue;
                    const KeyRecord& r = records.front();
                    std::array<const nx::gpu::ShaderInfo*, 6> infos{};
                    bool all = true;
                    for (uint32_t s = 0; s < 6 && all; ++s) {
                        if (!(r.stage_mask >> s & 1)) continue;
                        auto it = pack_index_.find(r.stages[s]);
                        all = it != pack_index_.end();
                        if (all) infos[s] = it->second;
                    }
                    if (all) programs.push_back(infos);
                }
            }
            for (const auto& infos : programs) {
                const ProgramTemplate* t = program_from(infos);
                if (t->valid) prewarm_records(*t);
            }
        },
        CompileQueue::Priority::later);
}

void attach_store(PipelineStore* store) { g_attached = store; }

}  // namespace nx::render::detail

namespace nx::render {

PipelineStats pipeline_stats() { return detail::g_attached ? detail::g_attached->stats() : PipelineStats{}; }

void wait_pipelines() {
    if (detail::g_attached) detail::g_attached->wait_idle();
}

}  // namespace nx::render
