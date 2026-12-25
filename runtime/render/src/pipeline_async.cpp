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
#include <exception>
#include <type_traits>

#include "pipeline_store.hpp"
#include "qilin/host/short_memory.hpp"
#include "spirv_patch.hpp"

namespace nx::render::detail {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t ns_since(Clock::time_point t) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
}

// The attached renderer's store. pipeline_stats(), pipeline_prebuild() and wait_pipelines() call into it holding
// the lock, and shutdown() detaches it under the lock before anything is torn down: a caller on another thread never
// reaches a store being destroyed.
std::mutex g_attached_lock;
PipelineStore* g_attached = nullptr;  // under g_attached_lock

void detach_store(PipelineStore* store) {
    std::lock_guard lock(g_attached_lock);
    if (g_attached == store) g_attached = nullptr;
}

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
using nx::gpu::kDepthRemapSpecId;

bool has_depth(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT ||
           f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
bool has_stencil(VkFormat f) {
    return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// The dynamic states of every draw pipeline, by the library part they belong to (vertex input, pre-rasterization,
// fragment shader, fragment output); a whole pipeline takes them all. Vulkan 1.3's, then the device's (DynamicCaps).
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
    std::array<VkPipelineShaderStageCreateInfo, size_t(Stage::compute)> stages;
    uint32_t stage_count = 0, raster_stage_count = 0;  // the stages before the rasterizer first, then the fragment one
    static_assert(size_t(Stage::fragment) + 1 == size_t(Stage::compute), "the fragment stage is the last of a draw's");
    std::array<VkVertexInputAttributeDescription, std::extent_v<decltype(PipelineKey::attribs)>> attribs;
    std::array<VkVertexInputBindingDescription, 32> bindings;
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
    VkPipelineDynamicStateCreateInfo dyn = vk<VkPipelineDynamicStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);

    GraphicsBuild(const GraphicsBuild&) = delete;
    GraphicsBuild& operator=(const GraphicsBuild&) = delete;
    GraphicsBuild(const ProgramTemplate& p, const PipelineKey& key, VkShaderModule vertex) {
        // The depth remap goes in the last stage before the rasterizer only.
        size_t last = size_t(Stage::vertex);
        for (Stage s : {Stage::tess_eval, Stage::geometry})
            if (p.modules[size_t(s)]) last = size_t(s);
        for (size_t s = 0; s < stages.size(); ++s)
            if (p.modules[s]) {
                auto st = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                st.stage = stage_bit(Stage(s));
                st.module = s == size_t(Stage::vertex) ? vertex : p.modules[s];
                st.pName = "main";
                if (key.depth_remap && s == last) st.pSpecializationInfo = &spec;
                stages[stage_count++] = st;
                if (s != size_t(Stage::fragment)) ++raster_stage_count;
            }

        uint32_t bound = 0;
        for (uint32_t l = 0; l < attribs.size(); ++l) {
            const PipelineKey::Attrib& a = key.attribs[l];
            if (!a.format) continue;
            attribs[vi.vertexAttributeDescriptionCount++] = {l, a.binding, VkFormat(a.format), a.offset};
            if (!(bound >> a.binding & 1)) {
                bound |= 1u << a.binding;
                const auto rate = (key.binding_rates >> a.binding & 1) ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                                      : VK_VERTEX_INPUT_RATE_VERTEX;
                bindings[vi.vertexBindingDescriptionCount++] = {a.binding, 0, rate};
            }
        }
        vi.pVertexBindingDescriptions = bindings.data();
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

    // The store's own lists (dynamic_, whole_dynamic_): made before its threads start and never changed.
    void dynamic_states(std::span<const VkDynamicState> s) {
        dyn.dynamicStateCount = uint32_t(s.size());
        dyn.pDynamicStates = s.data();
    }
};

}  // namespace

// ---- the worker queue -------------------------------------------------------------------------------------------

CompileQueue::CompileQueue(unsigned threads) {
    threads = std::clamp(threads, 1u, 64u);
    for (unsigned k = 0; k < threads; ++k) {
        try {
            const auto run = [this] { work(); };
            if (k == 0) threads_.push_back(qilin::host::needed_thread(run));  // (one there must be: waited for)
            else threads_.emplace_back(run);
        } catch (const std::exception& e) {
            if (threads_.empty()) throw;
            std::fprintf(stderr, "render: using %u pipeline workers: %s\n", k, e.what());
            break;
        }
    }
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
    caps_ = dynamic_caps(gpu, options_.dynamic_state);
    dynamic_lists();
    recording_ = !options_.manifest_out.empty();
    unsigned threads = options_.threads;
    if (!threads) threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u);
    queue_ = std::make_unique<CompileQueue>(threads);
    // Workers wait for jobs, which only arrive after initialization. Start the queue before acquiring Vulkan
    // resources or starting the disk saver, so a failed worker launch unwinds cleanly.
    open_files();
}

void PipelineStore::dynamic_lists() {
    dynamic_[0].assign(std::begin(kVertexInputDynamic), std::end(kVertexInputDynamic));
    dynamic_[1].assign(std::begin(kPreRasterDynamic), std::end(kPreRasterDynamic));
    dynamic_[2].assign(std::begin(kFragmentDynamic), std::end(kFragmentDynamic));
    dynamic_[3].assign(std::begin(kOutputDynamic), std::end(kOutputDynamic));
    if (caps_.vertex_input) dynamic_[0].push_back(VK_DYNAMIC_STATE_VERTEX_INPUT_EXT);
    if (caps_.polygon) dynamic_[1].push_back(VK_DYNAMIC_STATE_POLYGON_MODE_EXT);
    if (caps_.clip) dynamic_[1].push_back(VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT);
    // The multisample state is in both the fragment shader's part and the output's: dynamic in both, so they match.
    if (caps_.alpha_to_coverage) {
        dynamic_[2].push_back(VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT);
        dynamic_[3].push_back(VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT);
    }
    if (caps_.blend)
        dynamic_[3].insert(dynamic_[3].end(), {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
                                               VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
                                               VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT});
    if (caps_.logic)
        dynamic_[3].insert(dynamic_[3].end(), {VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT, VK_DYNAMIC_STATE_LOGIC_OP_EXT});
    for (const auto& part : dynamic_)
        for (const VkDynamicState state : part)
            if (std::ranges::find(whole_dynamic_, state) == whole_dynamic_.end()) whole_dynamic_.push_back(state);
}

PipelineStore::~PipelineStore() { shutdown(); }

void PipelineStore::shutdown() {
    if (shut_) return;
    detach_store(this);  // first: no other thread comes in from now on (and none is still in)
    shut_ = true;
    if (prebuild_.joinable()) prebuild_.join();  // (it stops between jobs)
    queue_->stop();  // (builds running finish; the queued ones are dropped)
    if (recording_) write_manifest();
    {
        const PipelineStats s = stats();
        std::fprintf(stderr,
                     "render: pipelines: %llu frames; waits: %llu while loading, %llu in play (%llu frames, worst %.2f "
                     "ms); worst frame in play %.1f ms; skipped %llu draws, stood in %llu, linked at the draw %llu; "
                     "built %llu; programs created %llu (%llu new, %llu built as they loaded); built ahead %llu of %llu in %.2f "
                     "s; dynamic states %#x\n",
                     static_cast<unsigned long long>(s.frames),
                     static_cast<unsigned long long>(s.waited - s.gameplay_waits),
                     static_cast<unsigned long long>(s.gameplay_waits),
                     static_cast<unsigned long long>(s.gameplay_waited_frames), s.worst_gameplay_stall_ms,
                     s.worst_gameplay_frame_ms, static_cast<unsigned long long>(s.skipped),
                     static_cast<unsigned long long>(s.substituted), static_cast<unsigned long long>(s.inline_links),
                     static_cast<unsigned long long>(s.graphics), static_cast<unsigned long long>(s.programs_created),
                     static_cast<unsigned long long>(s.programs_new), static_cast<unsigned long long>(s.built_at_load),
                     static_cast<unsigned long long>(s.prebuild_done), static_cast<unsigned long long>(s.prebuild_jobs),
                     s.prebuild_ms / 1000.0, s.dynamic_caps);
    }
    {
        std::lock_guard lock(mutex_);
        save_stop_ = true;
    }
    save_wake_.notify_all();
    if (saver_.joinable()) saver_.join();
    write_files(true);

    const VkDevice dev = gpu_.device;
    for (auto& [k, e] : graphics_) {
        if (e->pipeline) vkDestroyPipeline(dev, e->pipeline, nullptr);
        if (VkPipeline o = e->optimized.load()) vkDestroyPipeline(dev, o, nullptr);
    }
    graphics_.clear();
    by_program_.clear();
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

void PipelineStore::wait_idle() {
    if (prebuild_.joinable()) prebuild_.join();
    queue_->wait_idle();
}

// ---- modules and programs ---------------------------------------------------------------------------------------

VkShaderModule PipelineStore::module(const nx::gpu::ShaderInfo& info, const Hash128& stage_hash, uint32_t uint_inputs,
                                     uint32_t sint_inputs, uint32_t float_inputs) {
    // A variant goes in by its stage hash mixed with its masks (none: the stage hash itself).
    Hash128 hash = stage_hash;
    if (uint_inputs | sint_inputs) {
        uint64_t x = (uint64_t(sint_inputs) << 32 | uint_inputs) + 0x9e3779b97f4a7c15ull;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
        hash.lo ^= x ^ (x >> 31), hash.hi ^= 0x5bd1e9955bd1e995ull;
        if (float_inputs) hash.hi ^= (uint64_t(float_inputs) * 0x9e3779b97f4a7c15ull) | 1;
    }
    {
        std::lock_guard lock(mutex_);
        if (auto it = modules_.find(hash); it != modules_.end()) return it->second;
    }
    // The pack's code made valid for this device (spirv_patch.hpp).
    const VkPhysicalDeviceLimits& l = gpu_.properties.limits;
    const SpirvPatch fixed =
        patch_spirv(info.spirv, info.stage == Stage::vertex,
                    {l.maxClipDistances, l.maxCullDistances, l.maxCombinedClipAndCullDistances}, uint_inputs, sint_inputs,
                    float_inputs);
    const std::span<const uint32_t> code = fixed.words.empty() ? info.spirv : std::span<const uint32_t>(fixed.words);
    auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = code.size() * 4;
    ci.pCode = code.data();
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
    // A layout the driver refuses (out of memory, say) fails this program only, on whichever thread made it (often a
    // worker building ahead): its draws are skipped, as a failed pipeline's are, and it is not kept, so the next
    // program() for the same code tries again.
    VkResult made = VK_SUCCESS;
    for (size_t s = 0; s < 4 && made == VK_SUCCESS; ++s) {
        std::vector<VkDescriptorSetLayoutBinding> b;
        for (const SetBinding& sb : t->sets[s]) b.push_back({sb.binding, sb.type, sb.count, sb.stages, nullptr});
        auto ci = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        ci.bindingCount = uint32_t(b.size());
        ci.pBindings = b.data();
        made = injected_failure() ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                  : vkCreateDescriptorSetLayout(gpu_.device, &ci, nullptr, &t->set_layouts[s]);
        if (made != VK_SUCCESS) t->set_layouts[s] = VK_NULL_HANDLE;
    }
    if (made == VK_SUCCESS) {
        auto li = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        li.setLayoutCount = 4;
        li.pSetLayouts = t->set_layouts.data();
        made = injected_failure() ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                  : vkCreatePipelineLayout(gpu_.device, &li, nullptr, &t->layout);
        if (made != VK_SUCCESS) t->layout = VK_NULL_HANDLE;
    }
    if (made != VK_SUCCESS) {
        for (VkDescriptorSetLayout l : t->set_layouts)
            if (l) vkDestroyDescriptorSetLayout(gpu_.device, l, nullptr);
        failed_.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 10) std::fprintf(stderr, "render: a program's layout failed (%d)\n", int(made));
        static const ProgramTemplate invalid;
        return &invalid;
    }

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
    if (shut_) return;
    programs_created_.fetch_add(1, std::memory_order_relaxed);
    // The game makes all of its programs as it boots (some 9,300, many of them the same stages again): only one whose
    // content wasn't made before is new, and only one this machine recorded states of has anything to build now. (Its
    // other states are built at their first draw, behind a loading screen: loading().)
    KeyRecord r;
    for (const ShaderStage& st : stages)
        if (st.info && size_t(st.info->stage) < 6) {
            r.stage_mask |= 1u << size_t(st.info->stage);
            r.stages[size_t(st.info->stage)] = stage_hash(*st.info);
        }
    const Hash128 content = program_hash(r);
    if (!seen_programs_.insert(content).second) return;
    programs_new_.fetch_add(1, std::memory_order_relaxed);
    last_created_frame_ = frames_, created_any_ = true;
    if (!options_.prewarm) return;
    {
        std::lock_guard lock(mutex_);
        if (!recorded_.contains(content)) return;
    }
    // Built at once on a worker while the game loads (its draws come after the load, which waits for them: loading()).
    std::vector<ShaderStage> owned(stages.begin(), stages.end());
    load_pending_.fetch_add(1, std::memory_order_acq_rel);
    const bool queued = queue_->push(
        [this, copy = std::move(owned)] {
            struct Done {
                std::atomic<int64_t>& n;
                ~Done() { n.fetch_sub(1, std::memory_order_acq_rel); }
            } done{load_pending_};
            const ProgramTemplate* t = program(copy);
            if (t->valid) build_for_load(*t);
        },
        CompileQueue::Priority::now);
    if (!queued) load_pending_.fetch_sub(1, std::memory_order_acq_rel);
}

bool PipelineStore::loading() const {
    if (boot_.load(std::memory_order_acquire) || load_pending_.load(std::memory_order_acquire) > 0) return true;
    return created_any_ && frames_ - last_created_frame_ < options_.load_frames;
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
        by_program_[t.content].push_back(e.get());
    }
    return e.get();
}

VkPipeline PipelineStore::graphics(const ProgramTemplate& t, const PipelineKey& key, bool& waiting,
                                   VkPipeline& retired, bool must) {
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
        optimize_later(*e);
        return e->pipeline;
    }
    const bool in_play = !loading();
    if (options_.missing != MissingPipeline::wait && !must) {
        // With the library and the program's shader stages built, a link costs no compile: made here and now.
        if (library_ && e->state.load(std::memory_order_acquire) == 0 && shader_parts_built(t, key)) {
            const auto t0 = Clock::now();
            if (claim_and_build(*e)) {
                inline_links_.add(ns_since(t0));
                optimize_later(*e);
                return e->pipeline;
            }
        }
        // While the game loads, the draw waits (behind its loading screen) for the pipeline below. In play it's
        // built first in line, and meanwhile the closest one built stands in, or (skip) the draw is skipped.
        if (options_.missing == MissingPipeline::skip || in_play) {
            if (!e->queued) {
                e->queued = true;
                queue_build(*e, CompileQueue::Priority::now);
            }
            if (e->state.load(std::memory_order_acquire) == 2) {  // a worker built it meanwhile: its own after all
                optimize_later(*e);
                return e->pipeline;
            }
            if (options_.missing == MissingPipeline::closest)
                if (VkPipeline c = closest(t, key, e)) {
                    substituted_.fetch_add(1, std::memory_order_relaxed);
                    return c;
                }
            if (options_.missing == MissingPipeline::skip) {
                skipped_.fetch_add(1, std::memory_order_relaxed);
                waiting = true;
                return VK_NULL_HANDLE;
            }
            // Nothing to stand in: drawn after all, waiting for it (the record has it built ahead next time).
        }
    }
    const auto t0 = Clock::now();
    if (!claim_and_build(*e)) {  // a worker has it: wait for it
        std::unique_lock lock(mutex_);
        built_.wait(lock, [&] { return e->state.load(std::memory_order_acquire) == 2; });
    }
    const uint64_t ns = ns_since(t0);
    waited_.add(ns);
    if (in_play) gameplay_waited_.add(ns);
    optimize_later(*e);
    return e->pipeline;
}

// A fast link's optimized replacement, asked for once a draw uses the state (main thread), not when it is built:
// states built ahead that no draw uses keep one pipeline, not two, all session.
void PipelineStore::optimize_later(GraphicsEntry& e) {
    if (!e.linked || e.optimize_queued || !options_.optimize_linked) return;
    e.optimize_queued = true;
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

// A built pipeline of the same program that draws the same way but for its blend factors and equations, logic op or
// alpha to coverage (whatever the device sets per draw is the same already: canonical keys); the one with fewest of
// those different. Null: none.
VkPipeline PipelineStore::closest(const ProgramTemplate& t, const PipelineKey& key, const GraphicsEntry* self) {
    std::lock_guard lock(mutex_);
    auto it = by_program_.find(t.content);
    if (it == by_program_.end()) return VK_NULL_HANDLE;
    VkPipeline best = VK_NULL_HANDLE;
    int best_score = 1 << 30;
    for (const GraphicsEntry* e : it->second) {
        if (e == self || e->state.load(std::memory_order_acquire) != 2 || !e->pipeline) continue;
        const PipelineKey& k = e->key;
        if (std::memcmp(k.color_formats, key.color_formats, sizeof k.color_formats) ||
            k.depth_format != key.depth_format || k.samples != key.samples ||
            k.topology_class != key.topology_class || k.polygon_mode != key.polygon_mode ||
            k.negative_one_to_one != key.negative_one_to_one || k.depth_remap != key.depth_remap ||
            k.depth_clamp != key.depth_clamp ||
            std::memcmp(k.attribs, key.attribs, sizeof k.attribs) || k.binding_rates != key.binding_rates)
            continue;
        int score = int(k.logic_op_enable != key.logic_op_enable || k.logic_op != key.logic_op) +
                    int(k.alpha_to_coverage != key.alpha_to_coverage);
        bool same_coverage = true;  // which targets blend and which channels are written: never stood in for
        for (int b = 0; b < 8; ++b) {
            const PipelineKey::Blend& x = k.blend[b];
            const PipelineKey::Blend& y = key.blend[b];
            same_coverage = same_coverage && x.enable == y.enable && x.mask == y.mask;
            score += int(std::memcmp(&x, &y, sizeof x) != 0);
        }
        if (same_coverage && score < best_score) best = e->pipeline, best_score = score;
    }
    return best;
}

bool PipelineStore::injected_failure() {
    int n = fail_at_.load(std::memory_order_relaxed);
    while (n > 0 && !fail_at_.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
    }
    return n == 1;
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
}

VkShaderModule PipelineStore::vertex_module(const ProgramTemplate& t, const PipelineKey& key) {
    const size_t v = size_t(Stage::vertex);
    if (!(key.vs_uint_inputs | key.vs_sint_inputs) || !t.infos[v]) return t.modules[v];
    return module(*t.infos[v], t.stage_hashes[v], key.vs_uint_inputs, key.vs_sint_inputs, key.vs_float_inputs);
}

VkPipeline PipelineStore::build_plain(const ProgramTemplate& t, const PipelineKey& key) {
    GraphicsBuild b(t, key, vertex_module(t, key));
    b.dynamic_states(whole_dynamic_);
    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &b.ri;
    gi.stageCount = b.stage_count;
    gi.pStages = b.stages.data();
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
std::string PipelineStore::library_id(int part, const ProgramTemplate& t, const PipelineKey& key) const {
    std::string id(1, char(part));
    auto take = [&](const auto& v) { id.append(reinterpret_cast<const char*>(&v), sizeof v); };
    switch (part) {
        case 0: take(key.attribs), take(key.binding_rates), take(key.topology_class); break;
        case 1:
            take(t.content), take(key.depth_remap), take(key.negative_one_to_one), take(key.polygon_mode);
            take(key.depth_clamp), take(key.vs_uint_inputs), take(key.vs_sint_inputs), take(key.vs_float_inputs);
            break;
        case 2: take(t.content), take(key.samples), take(key.alpha_to_coverage); break;
        default:
            take(key.color_formats), take(key.depth_format), take(key.samples), take(key.alpha_to_coverage);
            take(key.logic_op_enable), take(key.logic_op), take(key.blend);
            break;
    }
    return id;
}

// The parts with shaders in them (the ones that compile) are built for this key.
bool PipelineStore::shader_parts_built(const ProgramTemplate& t, const PipelineKey& key) {
    const std::string pre = library_id(1, t, key), frag = library_id(2, t, key);
    std::lock_guard lock(mutex_);
    auto a = libraries_.find(pre), b = libraries_.find(frag);
    return a != libraries_.end() && a->second && b != libraries_.end() && b->second;
}

VkPipeline PipelineStore::library_part(int part, const ProgramTemplate& t, const PipelineKey& key) {
    const std::string id = library_id(part, t, key);
    {
        std::lock_guard lock(mutex_);
        if (auto it = libraries_.find(id); it != libraries_.end()) return it->second;
    }
    const auto t0 = Clock::now();
    GraphicsBuild b(t, key, part == 1 ? vertex_module(t, key) : t.modules[size_t(Stage::vertex)]);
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
            b.dynamic_states(dynamic_[0]);
            gi.pVertexInputState = &b.vi;
            gi.pInputAssemblyState = &b.ia;
            break;
        case 1:
            b.dynamic_states(dynamic_[1]);
            gi.stageCount = b.raster_stage_count;
            gi.pStages = b.stages.data();
            gi.pViewportState = &b.vp;
            gi.pRasterizationState = &b.rs;
            gi.layout = t.layout;
            break;
        case 2:
            b.dynamic_states(dynamic_[2]);
            gi.stageCount = b.stage_count - b.raster_stage_count;
            gi.pStages = b.stages.data() + b.raster_stage_count;
            gi.pMultisampleState = &b.ms;
            gi.pDepthStencilState = &b.ds;
            gi.layout = t.layout;
            break;
        default:
            b.dynamic_states(dynamic_[3]);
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
    gi.flags = optimize ? VkPipelineCreateFlags(VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT) : 0u;
    gi.layout = t.layout;
    // A fast link (often on the draw thread) takes no pipeline cache: it gains nothing from one, and a driver may
    // hold the cache's lock through another thread's long compile with it.
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(gpu_.device, optimize ? cache_ : VK_NULL_HANDLE, 1, &gi, nullptr, &pl) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (!optimize) links_.add(ns_since(t0));
    return pl;
}

// ---- compute pipelines ------------------------------------------------------------------------------------------

VkPipeline PipelineStore::compute(const ProgramTemplate& t, bool draw) {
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
    // A dispatch can't be skipped or drawn with a stand-in: its pipeline is built (or waited for) here. Building ahead
    // does every compute program first, so this is only a dispatch in the first moments of a first start.
    const auto t_wait = Clock::now();
    struct Waited {
        PipelineStore& s;
        bool on, in_play;
        Clock::time_point t0;
        ~Waited() {
            if (!on) return;
            const uint64_t ns = ns_since(t0);
            s.waited_.add(ns);
            if (in_play) s.gameplay_waited_.add(ns);
        }
    } waited{*this, draw, draw && !loading(), t_wait};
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
    } else if (draw && options_.missing != MissingPipeline::wait) {
        // Another thread builds it (the build ahead, at start): the dispatch is skipped meanwhile, as a draw is,
        // rather than the main thread waiting out a whole compile.
        skipped_.fetch_add(1, std::memory_order_relaxed);
        return VK_NULL_HANDLE;
    } else {
        std::unique_lock lock(mutex_);
        built_.wait(lock, [&] { return e->state.load(std::memory_order_acquire) == 2; });
    }
    return e->pipeline;
}

// ---- building ahead ---------------------------------------------------------------------------------------------

// A program the game just created, on a worker: this machine's recorded states of it.
void PipelineStore::build_for_load(const ProgramTemplate& t) {
    std::vector<KeyRecord> records;
    {
        std::lock_guard lock(mutex_);
        if (auto it = recorded_.find(t.content); it != recorded_.end()) {
            records = std::move(it->second);
            recorded_.erase(it);
        }
    }
    for (const KeyRecord& r : records) {
        if (shut_) return;
        if (r.compute) {
            compute(t);
            prewarmed_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        bool created = false;
        GraphicsEntry* e = entry(t, r.key, created);
        if (claim_and_build(*e)) {
            prewarmed_.fetch_add(1, std::memory_order_relaxed);
            built_at_load_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

PipelineStore::ObjectCounts PipelineStore::object_counts() const {
    ObjectCounts c;
    {
        std::lock_guard lock(mutex_);
        c.modules = modules_.size(), c.layouts = templates_.size(), c.compute = compute_.size();
        c.libraries = libraries_.size();
        for (const auto& [key, e] : graphics_)
            c.graphics += (e->pipeline ? 1 : 0) + (e->optimized.load(std::memory_order_relaxed) ? 1 : 0);
    }
    c.queued = queue_ ? queue_->queued() : 0;
    return c;
}

void attach_store(PipelineStore* store) {
    std::lock_guard lock(g_attached_lock);
    g_attached = store;
}

}  // namespace nx::render::detail

namespace nx::render {

PipelineStats pipeline_stats() {
    std::lock_guard lock(detail::g_attached_lock);
    return detail::g_attached ? detail::g_attached->stats() : PipelineStats{};
}

void wait_pipelines() {
    std::lock_guard lock(detail::g_attached_lock);
    if (detail::g_attached) detail::g_attached->wait_idle();
}

void save_pipelines() {
    std::lock_guard lock(detail::g_attached_lock);
    if (detail::g_attached) detail::g_attached->save_now();  // (under its save lock: the saver thread's turn first)
}

PipelinePrebuild pipeline_prebuild() {
    std::lock_guard lock(detail::g_attached_lock);
    return detail::g_attached ? detail::g_attached->prebuild_progress() : PipelinePrebuild{};
}

}  // namespace nx::render
