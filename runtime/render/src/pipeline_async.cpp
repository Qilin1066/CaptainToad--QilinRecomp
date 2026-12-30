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
#include <new>
#include <type_traits>

#include "pipeline_store.hpp"
#include "qilin/host/short_memory.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/game_priority.hpp"
#include "qilin/rt/long_frame.hpp"
#include "spirv_patch.hpp"

namespace nx::render::detail {

namespace {

using Clock = std::chrono::steady_clock;

// Why the last module or pipeline this thread asked for wasn't made (build() reads it).
thread_local VkResult t_refused = VK_SUCCESS;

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
    GraphicsBuild(const ProgramTemplate& p, const PipelineKey& key, VkShaderModule vertex, VkShaderModule fragment) {
        // The depth remap goes in the last stage before the rasterizer only.
        size_t last = size_t(Stage::vertex);
        for (Stage s : {Stage::tess_eval, Stage::geometry})
            if (p.modules[size_t(s)]) last = size_t(s);
        for (size_t s = 0; s < stages.size(); ++s)
            if (p.modules[s]) {
                auto st = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                st.stage = stage_bit(Stage(s));
                st.module = s == size_t(Stage::vertex) ? vertex : s == size_t(Stage::fragment) ? fragment : p.modules[s];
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
    const auto run = [this] { work(); };
    // The first worker must have an owner before it starts. Destroying an
    // unclaimed, joinable std::thread on a vector allocation failure terminates.
    threads_.emplace_back();
    threads_.back() = qilin::host::needed_thread(run);
    for (unsigned k = 1; k < threads; ++k) {
        try {
            threads_.emplace_back(run);
        } catch (const std::exception& e) {
            try {
                qilin::host::note("render: using %u pipeline workers: %s", k, e.what());
            } catch (const std::exception&) {
                std::fprintf(stderr, "render: using %u pipeline workers: %s\n", k, e.what());
            }
            break;
        }
    }
}

CompileQueue::~CompileQueue() { stop(); }

bool CompileQueue::enqueue(std::function<void()> job, Priority priority) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return false;
        (priority == Priority::now ? now_ : later_).push_back(std::move(job));
    }
    wake_.notify_one();
    return true;
}

void CompileQueue::work() {
    bool raised = false;
    qilin::rt::lower_game_thread();  // (Linux gives a thread the priority of the one that begins it)
    for (;;) {
        std::function<void()> job;
        bool urgent;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || !now_.empty() || !later_.empty(); });
            if (stopping_) return;
            urgent = !now_.empty();
            auto& q = urgent ? now_ : later_;
            job = std::move(q.front());
            q.pop_front();
            ++running_;
        }
        if (urgent != raised) {  // (a draw waits for it: not behind the computer's other work)
            if (urgent) qilin::rt::raise_game_thread();
            else qilin::rt::lower_game_thread();
            raised = urgent;
        }
        try {
            job();
        } catch (const std::exception& e) {  // (no memory for it: that job isn't done, the game goes on)
            try {
                qilin::host::note("render: a pipeline worker's job stopped: %s", e.what());
            } catch (const std::exception&) {
                std::fprintf(stderr, "render: a pipeline worker's job stopped: %s\n", e.what());
            }
        }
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

void PipelineStore::shutdown(bool save) {
    if (shut_) return;
    detach_store(this);  // first: no other thread comes in from now on (and none is still in)
    shut_ = true;
    if (prebuild_.joinable()) prebuild_.join();  // (it stops between jobs)
    if (quiet_.joinable()) quiet_.join();        // (it too)
    queue_->stop();  // (builds running finish; the queued ones are dropped)
    if (recording_) write_manifest();
    {
        const PipelineStats s = stats();
        qilin::host::note("render: pipelines: %llu frames; waits: %llu while loading, %llu in play (%llu frames, worst %.2f "
                     "ms); worst frame in play %.1f ms (frame %llu); skipped %llu draws, stood in %llu, linked at the draw %llu, "
                     "looked ahead for %llu; built %llu; programs created %llu (%llu new, %llu built as they loaded, %llu undrawn ones made ready); built ahead %llu of %llu in %.2f "
                     "s; dynamic states %#x",
                     static_cast<unsigned long long>(s.frames),
                     static_cast<unsigned long long>(s.waited - s.gameplay_waits),
                     static_cast<unsigned long long>(s.gameplay_waits),
                     static_cast<unsigned long long>(s.gameplay_waited_frames), s.worst_gameplay_stall_ms,
                     s.worst_gameplay_frame_ms, static_cast<unsigned long long>(s.worst_gameplay_frame), static_cast<unsigned long long>(s.skipped),
                     static_cast<unsigned long long>(s.substituted), static_cast<unsigned long long>(s.inline_links),
                     static_cast<unsigned long long>(s.looked_ahead), static_cast<unsigned long long>(s.graphics), static_cast<unsigned long long>(s.programs_created),
                     static_cast<unsigned long long>(s.programs_new), static_cast<unsigned long long>(s.built_at_load),
                     static_cast<unsigned long long>(s.undrawn_built),
                     static_cast<unsigned long long>(s.prebuild_done), static_cast<unsigned long long>(s.prebuild_jobs),
                     s.prebuild_ms / 1000.0, s.dynamic_caps);
    }
    {
        std::lock_guard lock(mutex_);
        save_stop_ = true;
    }
    save_wake_.notify_all();
    if (saver_.joinable()) saver_.join();
    if (save) write_files(true);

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
    for (const auto& [sets, l] : layouts_) vkDestroyPipelineLayout(dev, l, nullptr);
    layouts_.clear();
    for (const auto& [bindings, l] : set_layouts_) vkDestroyDescriptorSetLayout(dev, l, nullptr);
    set_layouts_.clear();
    templates_.clear();
    for (const auto& [h, m] : modules_)
        if (m.handle) vkDestroyShaderModule(dev, m.handle, nullptr);
    modules_.clear();
    if (cache_) vkDestroyPipelineCache(dev, cache_, nullptr);
    cache_ = VK_NULL_HANDLE;
}

void PipelineStore::wait_idle() {
    if (prebuild_.joinable()) prebuild_.join();
    queue_->wait_idle();
}

// ---- modules and programs ---------------------------------------------------------------------------------------

std::vector<UniformReach> PipelineStore::reach(const nx::gpu::ShaderInfo& info, const Hash128& stage_hash) {
    {
        std::lock_guard lock(mutex_);
        if (auto it = reaches_.find(stage_hash); it != reaches_.end()) return it->second;
    }
    const nx::gpu::ShaderCode code = info.code();
    if (code.words.empty()) return {};  // (couldn't be read just now: not kept)
    auto found = uniform_reach(code.words);
    std::lock_guard lock(mutex_);
    return reaches_.try_emplace(stage_hash, std::move(found)).first->second;
}

VkShaderModule PipelineStore::module(const nx::gpu::ShaderInfo& info, const Hash128& stage_hash, uint32_t uint_inputs,
                                     uint32_t sint_inputs, uint32_t float_inputs, uint32_t unwritten_inputs, bool late_tests,
                                     uint8_t* taken) {
    // A variant goes in by its stage hash mixed with its masks (none: the stage hash itself).
    Hash128 hash = stage_hash;
    if (uint_inputs | sint_inputs) {
        uint64_t x = (uint64_t(sint_inputs) << 32 | uint_inputs) + 0x9e3779b97f4a7c15ull;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
        hash.lo ^= x ^ (x >> 31), hash.hi ^= 0x5bd1e9955bd1e995ull;
        if (float_inputs) hash.hi ^= (uint64_t(float_inputs) * 0x9e3779b97f4a7c15ull) | 1;
    }
    if (unwritten_inputs) {
        uint64_t x = unwritten_inputs * 0xd6e8feb86659fd93ull;
        x = (x ^ (x >> 32)) * 0xd6e8feb86659fd93ull;
        hash.lo ^= x ^ (x >> 32), hash.hi ^= 0xa0761d6478bd642full;
    }
    if (late_tests) hash.hi ^= 0x8ebc6af09c88c6e3ull;
    {
        std::lock_guard lock(mutex_);
        if (auto it = modules_.find(hash); it != modules_.end()) {
            if (taken) *taken = it->second.taken;
            return it->second.handle;
        }
    }
    VkShaderModule m = VK_NULL_HANDLE;
    uint8_t out = 0;
    if (!make_module(info, uint_inputs, sint_inputs, float_inputs, unwritten_inputs, late_tests, m, out)) return VK_NULL_HANDLE;
    CachedModule stored{};
    try {
        std::lock_guard lock(mutex_);
        const auto [it, fresh] = modules_.try_emplace(hash, CachedModule{m, out});
        stored = it->second;
        if (fresh) m = VK_NULL_HANDLE;  // ownership transferred to the cache
    } catch (const std::bad_alloc&) {
        if (m) vkDestroyShaderModule(gpu_.device, m, nullptr);
        t_refused = VK_ERROR_OUT_OF_HOST_MEMORY;
        return VK_NULL_HANDLE;
    }
    if (m) vkDestroyShaderModule(gpu_.device, m, nullptr);  // another thread won the insertion
    if (taken) *taken = stored.taken;
    return stored.handle;
}

// The module alone (null: the code is damaged or the driver refuses it for good). False: worth asking for again.
bool PipelineStore::make_module(const nx::gpu::ShaderInfo& info, uint32_t uint_inputs, uint32_t sint_inputs, uint32_t float_inputs,
                                uint32_t unwritten_inputs, bool late_tests, VkShaderModule& m, uint8_t& taken) {
    m = VK_NULL_HANDLE;
    if (device_lost_.load(std::memory_order_relaxed)) {
        t_refused = VK_ERROR_DEVICE_LOST;
        return false;
    }
    const CheckedCode given = checked_code(info);
    if (given.state == CheckedCode::State::unreadable) {
        t_refused = VK_ERROR_OUT_OF_HOST_MEMORY;  // (as without memory: not kept, the next that needs it tries again)
        return false;
    }
    if (given.state == CheckedCode::State::damaged) return true;  // never the driver's: what it draws is left out
    const std::span<const uint32_t> words = given.code.words;
    // The pack's code made valid for this device (spirv_patch.hpp).
    const VkPhysicalDeviceLimits& l = gpu_.properties.limits;
    const SpirvPatch fixed =
        patch_spirv(words, info.stage == Stage::vertex,
                    {l.maxClipDistances, l.maxCullDistances, l.maxCombinedClipAndCullDistances}, uint_inputs, sint_inputs,
                    float_inputs, unwritten_inputs, info.stage == Stage::fragment && !late_tests);
    taken = uint8_t(int(fixed.no_alpha_test) | int(fixed.own_depth) << 1);
    const std::span<const uint32_t> code = fixed.words.empty() ? words : std::span<const uint32_t>(fixed.words);
    if (info.stage == Stage::fragment && leaves_samples_out(code)) taken |= 4;
    if (info.stage == Stage::fragment && samples_only(code)) taken |= 8;
    auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = code.size() * 4;
    ci.pCode = code.data();
    if (const VkResult made = vkCreateShaderModule(gpu_.device, &ci, nullptr, &m); made != VK_SUCCESS) {
        t_refused = report_creation(made, "vkCreateShaderModule");
        m = VK_NULL_HANDLE;
        if (qilin::host::out_of_memory(made) || made == VK_ERROR_DEVICE_LOST) return false;
    }
    return true;
}

static std::optional<std::array<const nx::gpu::ShaderInfo*, 6>> program_infos(std::span<const ShaderStage> stages) {
    if (stages.empty()) return std::nullopt;
    std::array<const nx::gpu::ShaderInfo*, 6> infos{};
    for (const ShaderStage& st : stages) {
        if (!st.info || size_t(st.info->stage) >= infos.size()) return std::nullopt;
        infos[size_t(st.info->stage)] = st.info;
    }
    return infos;
}

const ProgramTemplate* PipelineStore::program(std::span<const ShaderStage> stages) {
    if (const auto infos = program_infos(stages)) return program_from(*infos);
    static const ProgramTemplate invalid;
    return &invalid;
}

PipelineStore::ProgramIdentity PipelineStore::identify(const std::array<const nx::gpu::ShaderInfo*, 6>& infos) {
    KeyRecord r;
    bool retry = false;
    for (size_t s = 0; s < infos.size(); ++s)
        if (infos[s]) {
            r.stage_mask |= 1u << s;
            auto& h = r.stages[s];
            if (!infos[s]->kept_hash.get(h.lo, h.hi)) {
                h = stage_hash(*infos[s]);
                // A lazy stage whose code was unavailable may read successfully on a worker.
                if (infos[s]->late && !infos[s]->kept_hash.get(h.lo, h.hi)) retry = true;
            }
        }
    return {program_hash(r), r.stage_mask, r.stages, retry};
}

const ProgramTemplate* PipelineStore::program_from(const std::array<const nx::gpu::ShaderInfo*, 6>& infos,
                                                   std::unique_ptr<ProgramTemplate>* passing) {
    return program_from(infos, identify(infos), passing);
}

const ProgramTemplate* PipelineStore::program_from(const std::array<const nx::gpu::ShaderInfo*, 6>& infos,
                                                   const ProgramIdentity& identity, std::unique_ptr<ProgramTemplate>* passing) {
    static const ProgramTemplate invalid;
    if (device_lost_.load(std::memory_order_relaxed)) return passing ? nullptr : &invalid;
    static const ProgramTemplate no_memory = [] {
        ProgramTemplate p;
        p.again = true;
        return p;
    }();
    // A failed code read leaves an identity hashed from an empty stage.
    // A later successful read must publish under the real stage hash.
    if (identity.retry) return passing ? nullptr : &no_memory;
    const Hash128 content = identity.content;
    {
        std::lock_guard lock(mutex_);
        if (auto it = templates_.find(content); it != templates_.end()) return passing ? nullptr : it->second.get();
    }
    auto t = std::make_unique<ProgramTemplate>();
    t->content = content;
    t->stage_mask = identity.stage_mask;
    t->stage_hashes = identity.stages;
    t->infos = infos;
    if (const auto* const last = infos[size_t(Stage::fragment)])
        t->in_place = std::ranges::any_of(last->textures, [](const auto& x) { return (x.flags & kReadInPlace) != 0; });
    t->valid = t->stage_mask != 0;
    t_refused = VK_SUCCESS;
    // What the fragment stage reads and the stage before it doesn't write.
    uint32_t& unwritten = t->unwritten_inputs;
    if (const auto* const last = infos[size_t(Stage::fragment)]) {
        for (const Stage s : {Stage::geometry, Stage::tess_eval, Stage::vertex})
            if (const auto* const before = infos[size_t(s)]) {
                unwritten = last->input_mask & ~before->output_mask;
                break;
            }
    }
    for (size_t s = 0; s < 6; ++s) {
        if (!infos[s]) continue;
        const nx::gpu::ShaderInfo& info = *infos[s];
        t->compute = t->compute || info.stage == Stage::compute;
        const uint32_t fixed = s == size_t(Stage::fragment) ? unwritten : 0;
        uint8_t taken = 0;
        if (passing) {  // (its modules go with it)
            make_module(info, 0, 0, 0, fixed, false, t->modules[s], taken);
        } else {
            t->reach[s] = reach(info, t->stage_hashes[s]);
            t->modules[s] = module(info, t->stage_hashes[s], 0, 0, 0, fixed, false, &taken);
        }
        if (t_refused == VK_ERROR_DEVICE_LOST) {
            if (!passing) return &invalid;
            t->valid = false;
            return (*passing = std::move(t)).get();  // the caller destroys the modules made so far
        }
        if (s == size_t(Stage::fragment)) t->alpha_tested = taken & 1, t->own_depth = taken & 2, t->discards = taken & 4, t->samples_only = taken & 8;
        if (!passing && !t->modules[s] && qilin::host::out_of_memory(t_refused)) return &no_memory;
        t->valid = t->valid && t->modules[s];
        const VkShaderStageFlags bit = stage_bit(info.stage);
        add(t->sets[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bit);  // the support buffer: one for every stage
        for (const auto& u : info.uniform_buffers)
            if (u.set < 4) add(t->sets[u.set], u.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, bit);
        const bool supports_stores = info.stage == Stage::compute ||
                                     (info.stage == Stage::fragment ? gpu_.fragment_stores : gpu_.vertex_stores);
        for (const auto& b : info.storage_buffers) {
            if (b.flags & 1) {
                t->unsupported_graphics_stores |= !supports_stores;
                t->compute_writes_buffer |= info.stage == Stage::compute;
            }
            if (b.set < 4) add(t->sets[b.set], b.binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, bit);
        }
        for (const auto& x : info.textures)
            if (x.set < 4)
                add(t->sets[x.set], x.binding, texture_descriptor_type(x, false), x.array_length, bit);
        for (const auto& x : info.images) {
            const bool buffer = is_buffer_texture(x.sampler_type);
            if (x.flags & nx::gpu::kImageStore) {
                t->unsupported_graphics_stores |= !supports_stores;
                t->compute_writes_buffer |= buffer && info.stage == Stage::compute;
            }
            if (x.set < 4)
                add(t->sets[x.set], x.binding, texture_descriptor_type(x, true), x.array_length, bit);
        }
    }
    // A layout the driver refuses (out of memory, say) fails this program only, on whichever thread made it (often a
    // worker building ahead): its draws are skipped, as a failed pipeline's are, and it is not kept, so the next
    // program() for the same code tries again.
    uint32_t dynamic_uniforms_left = gpu_.properties.limits.maxDescriptorSetUniformBuffersDynamic;
    for (size_t s = 0; s < 4; ++s) {
        std::ranges::sort(t->sets[s], {}, &SetBinding::binding);
        const auto all = [&](VkDescriptorType x, VkDescriptorType y) {
            return std::ranges::all_of(t->sets[s], [&](const SetBinding& b) { return b.type == x || b.type == y; });
        };
        if (all(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) ||
            all(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)) {
            t->set_kinds[s] = SetKind::kept;
        } else if (all(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)) {
            uint64_t count = 0;
            for (const SetBinding& b : t->sets[s]) count += b.count;
            if (count <= dynamic_uniforms_left) {
                dynamic_uniforms_left -= uint32_t(count);
                t->set_kinds[s] = SetKind::offsets;
                for (SetBinding& b : t->sets[s]) b.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            }
        }
    }
    if (const VkResult made = layouts_for(*t); made != VK_SUCCESS) {
        if (passing) {
            t->valid = false;
            return (*passing = std::move(t)).get();
        }
        failed_.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 10) qilin::host::note("render: a program's layout failed (%d)", int(made));
        return qilin::host::out_of_memory(made) ? &no_memory : &invalid;
    }

    if (passing) return (*passing = std::move(t)).get();
    std::lock_guard lock(mutex_);
    const auto it = templates_.try_emplace(content, std::move(t)).first;  // (or another thread's, made meanwhile)
    return it->second.get();
}

VkResult PipelineStore::layouts_for(ProgramTemplate& t) {
    std::lock_guard lock(mutex_);
    if (device_lost_.load(std::memory_order_relaxed)) return VK_ERROR_DEVICE_LOST;
    for (size_t s = 0; s < 4; ++s) {
        const auto known = std::ranges::find(set_layouts_, t.sets[s], [](const auto& l) -> const auto& { return l.first; });
        if (known != set_layouts_.end()) {
            t.set_layouts[s] = known->second;
            continue;
        }
        std::vector<VkDescriptorSetLayoutBinding> b;
        try {
            b.reserve(t.sets[s].size());
            // Copy the key and reserve ownership before asking the driver.
            set_layouts_.emplace_back(t.sets[s], VK_NULL_HANDLE);
        } catch (const std::bad_alloc&) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        for (const SetBinding& sb : t.sets[s]) b.push_back({sb.binding, sb.type, sb.count, sb.stages, nullptr});
        auto ci = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        ci.bindingCount = uint32_t(b.size());
        ci.pBindings = b.data();
        VkDescriptorSetLayout made = VK_NULL_HANDLE;
        const VkResult r = injected_failure() ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                              : vkCreateDescriptorSetLayout(gpu_.device, &ci, nullptr, &made);
        if (r != VK_SUCCESS) {
            set_layouts_.pop_back();
            return report_creation(r, "vkCreateDescriptorSetLayout");
        }
        set_layouts_.back().second = t.set_layouts[s] = made;
    }
    const auto known = std::ranges::find(layouts_, t.set_layouts, [](const auto& l) -> const auto& { return l.first; });
    if (known != layouts_.end()) {
        t.layout = known->second;
        return VK_SUCCESS;
    }
    auto li = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    li.setLayoutCount = 4;
    li.pSetLayouts = t.set_layouts.data();
    try {
        layouts_.emplace_back(t.set_layouts, VK_NULL_HANDLE);
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkPipelineLayout made = VK_NULL_HANDLE;
    const VkResult r = injected_failure() ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                          : vkCreatePipelineLayout(gpu_.device, &li, nullptr, &made);
    if (r != VK_SUCCESS) {
        layouts_.pop_back();
        return report_creation(r, "vkCreatePipelineLayout");
    }
    layouts_.back().second = t.layout = made;
    return VK_SUCCESS;
}

void PipelineStore::announce(std::span<const ShaderStage> stages) {
    if (shut_) return;
    programs_created_.fetch_add(1, std::memory_order_relaxed);
    const auto infos = program_infos(stages);
    if (!infos) return;
    // The game makes all of its programs as it boots (some 9,300, many of them the same stages again): only one whose
    // content wasn't made before is new, and only one this machine recorded states of has anything to build now. (Its
    // other states are built at their first draw, behind a loading screen: loading().)
    const ProgramIdentity identity = identify(*infos);
    const Hash128 content = identity.content;
    if (!seen_programs_.insert(content).second) return;
    programs_new_.fetch_add(1, std::memory_order_relaxed);
    if (created_any_ && frames_ - last_created_frame_ >= kCourseFrames) course_ = true, course_asked_ = 0;
    last_created_frame_ = frames_, created_any_ = true;
    if (!options_.prewarm) return;
    bool recorded, made;
    {
        std::lock_guard lock(mutex_);
        recorded = recorded_.contains(content);
        made = by_program_.contains(content);
    }
    if (!recorded) {
        // A course's program that nothing built ahead: its shaders now, behind the loading screen.
        if (made || !course_ || !library_ || !options_.undrawn || course_asked_ >= kMostOfCourse) return;
        const bool queued = queue_->push(
            [this, bindings = *infos, identity] {
                const ProgramTemplate* const t = identity.retry ? program_from(bindings) : program_from(bindings, identity);
                if (t->valid && drawable(*t) && build_parts(*t)) parts_ahead_.fetch_add(1, std::memory_order_relaxed);
            },
            CompileQueue::Priority::later);
        if (queued) ++course_asked_;
        return;
    }
    // Built at once on a worker while the game loads (its draws come after the load, which waits for them: loading()).
    load_pending_.fetch_add(1, std::memory_order_acq_rel);
    const bool queued = queue_->push(
        [this, bindings = *infos, identity] {
            struct Done {
                std::atomic<int64_t>& n;
                ~Done() { n.fetch_sub(1, std::memory_order_acq_rel); }
            } done{load_pending_};
            const ProgramTemplate* t = identity.retry ? program_from(bindings) : program_from(bindings, identity);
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
    created = false;
    if (const auto known = graphics_.find(key); known != graphics_.end()) return known->second.get();
    auto e = std::make_unique<GraphicsEntry>();
    e->key = key;
    e->program = &t;
    const auto slot = graphics_.emplace(key, std::move(e)).first;
    try {
        by_program_[t.content].push_back(slot->second.get());
    } catch (...) {
        const auto program = by_program_.find(t.content);
        if (program != by_program_.end() && program->second.empty()) by_program_.erase(program);
        graphics_.erase(slot);
        throw;
    }
    created = true;
    return slot->second.get();
}

bool PipelineStore::ready(const ProgramTemplate& t, const PipelineKey& key) {
    if (const auto it = hot_.find(key); it != hot_.end()) return it->second->state.load(std::memory_order_acquire) == 2 && it->second->pipeline;
    bool created = false;
    GraphicsEntry* const e = entry(t, key, created);
    const int state = e->state.load(std::memory_order_acquire);
    if (state == 2) return e->pipeline != VK_NULL_HANDLE;
    if (state == 0) queue_build(*e);
    return false;
}

const PipelineStore::InPlace* PipelineStore::in_place(const nx::gpu::ShaderInfo& fragment, uint32_t attachment, bool& retry) {
    retry = false;
    const auto [it, fresh] = in_place_.try_emplace({&fragment, attachment});
    if (!fresh) return it->second.get();
    if (fragment.textures.size() != 1 || !fragment.images.empty() || !fragment.storage_buffers.empty()) return nullptr;
    const nx::gpu::TextureBinding& t = fragment.textures[0];
    if (t.array_length != 1 || t.sampler_type != nx::gpu::kSampler2D) return nullptr;
    try {
        const CheckedCode given = checked_code(fragment);
        if (given.state == CheckedCode::State::unreadable) {
            in_place_.erase(it);
            retry = true;
            return nullptr;
        }
        if (given.state == CheckedCode::State::damaged) return nullptr;
        auto made = std::make_unique<InPlace>();
        made->read = read_in_place(given.code.words, t.set, t.binding, attachment);
        if (made->read.words.empty()) return nullptr;
        made->textures = {t};
        made->textures[0].flags |= kReadInPlace;
        made->info = fragment;
        made->info.late = nullptr, made->info.spirv = made->read.words, made->info.textures = made->textures;
        return (it->second = std::move(made)).get();
    } catch (...) {
        in_place_.erase(it);
        throw;
    }
}

void PipelineStore::expect(const ProgramTemplate& t, const PipelineKey& key) {
    if (options_.missing == MissingPipeline::skip || hot_.contains(key)) return;
    bool created = false;
    GraphicsEntry* e = entry(t, key, created);
    if (queue_build(*e)) ++expected_;
}

VkPipeline PipelineStore::graphics(const ProgramTemplate& t, const PipelineKey& key, bool& waiting,
                                   VkPipeline& retired, bool must, GraphicsEntry** known) {
    waiting = false;
    retired = VK_NULL_HANDLE;
    GraphicsEntry* e = nullptr;
    if (known && *known) {
        e = *known;
    } else if (auto it = hot_.find(key); it != hot_.end()) {
        e = it->second;
    } else {
        bool created = false;
        e = entry(t, key, created);
        record(t, &key);
        hot_.emplace(key, e);
    }
    if (known) *known = e;
    bool ready = e->state.load(std::memory_order_acquire) == 2;
    if (ready && !e->pipeline && due_again(*e)) {
        e->retrying = true;
        e->state.store(0, std::memory_order_release);
        e->queued = false;
        ready = false;
    }
    // A published result stays ready unless this thread requeues it. Only poll again if a worker can still finish it.
    if (!ready) ready = e->state.load(std::memory_order_acquire) == 2;
    if (e->retrying && !must) {
        if (!ready) {
            queue_build(*e);  // try admission again if the queue previously ran out of memory
            ready = e->state.load(std::memory_order_acquire) == 2;
        }
        if (!ready) {  // (its draws were skipped until now: a moment longer)
            waiting = true;
            return VK_NULL_HANDLE;
        }
        e->retrying = false;
    }
    if (ready) {
        if (e->optimized.load(std::memory_order_relaxed)) [[unlikely]]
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
            queue_build(*e);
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
    // Its fragment shader by a worker while the rest is compiled here: one after the other they add up in the frame.
    if (library_ && !t.in_place && e->state.load(std::memory_order_acquire) == 0 && fragment_part_needed(t, key))
        queue_->push([this, &program = *e->program, &k = e->key] { library_part(2, program, k); }, CompileQueue::Priority::now);
    if (on_missing_) on_missing_();  // (others the frame will want are built beside it)
    const auto t0 = Clock::now();
    const qilin::rt::Waiting held_up(qilin::rt::WaitFor::pipeline);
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
// states built ahead that no draw uses keep one pipeline, not two, all session. Built whole, not linked once more with
// link-time optimization: such a pipeline costs NVIDIA's driver more at every bind.
void PipelineStore::optimize_later(GraphicsEntry& e) {
    if (!e.linked || e.optimize_queued || !options_.optimize_linked) return;
    e.optimize_queued = queue_->push(
        [this, &e] {
            const auto t1 = Clock::now();
            if (VkPipeline o = build_plain(*e.program, e.key)) {
                optimized_.add(ns_since(t1));
                e.optimized.store(o, std::memory_order_release);
                cache_dirty_.store(true, std::memory_order_relaxed);
            }
        },
        CompileQueue::Priority::later);
}

// Use only pipelines with compatible shader inputs and raster state. Prefer the fewest differing blend attachments.
VkPipeline PipelineStore::closest(const ProgramTemplate& t, const PipelineKey& key, const GraphicsEntry* self) {
    std::lock_guard lock(mutex_);
    auto it = by_program_.find(t.content);
    if (it == by_program_.end()) return VK_NULL_HANDLE;
    VkPipeline best = VK_NULL_HANDLE;
    uint32_t best_score = UINT32_MAX;
    for (const GraphicsEntry* e : it->second) {
        if (e == self || e->state.load(std::memory_order_acquire) != 2 || !e->pipeline) continue;
        const auto score = substitution_distance(e->key, key);
        if (score && *score < best_score) best = e->pipeline, best_score = *score;
    }
    return best;
}

bool PipelineStore::injected_failure() {
    int n = fail_at_.load(std::memory_order_relaxed);
    while (n > 0 && !fail_at_.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
    }
    return n == 1;
}

VkResult PipelineStore::report_creation(VkResult result, const char* call) {
    if (result == VK_ERROR_DEVICE_LOST) {
        const char* unset = nullptr;
        device_lost_.compare_exchange_strong(unset, call, std::memory_order_relaxed);
    }
    return result;
}

void PipelineStore::check_device() const {
    if (const char* call = device_lost_.load(std::memory_order_relaxed))
        qilin::host::check(VK_ERROR_DEVICE_LOST, call);
}

bool PipelineStore::claim_and_build(GraphicsEntry& e) {
    int free = 0;
    if (!e.state.compare_exchange_strong(free, 1)) return false;
    build(e);
    return true;
}

bool PipelineStore::queue_build(GraphicsEntry& e) {
    // Loading and prebuild workers can claim this entry independently of the draw thread's queue.
    if (e.queued || e.state.load(std::memory_order_acquire) != 0) return false;
    e.queued = queue_->push([this, &e] { claim_and_build(e); }, CompileQueue::Priority::now);
    return e.queued;
}

void PipelineStore::build(GraphicsEntry& e) {
    const auto t0 = Clock::now();
    VkPipeline p = VK_NULL_HANDLE;
    t_refused = VK_SUCCESS;
    try {  // (an exception here left the pipeline "being built", and a draw waiting for it for good)
        if (injected_failure()) {
            t_refused = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        } else if (library_ && !e.program->in_place) {  // (a shader part alone doesn't know the targets it reads)
            p = build_linked(*e.program, e.key);
            e.linked = p != VK_NULL_HANDLE;
        } else {
            p = build_plain(*e.program, e.key);
        }
    } catch (const std::exception&) {
        t_refused = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    e.no_memory = !p && qilin::host::out_of_memory(t_refused);
    const uint64_t ns = ns_since(t0);
    if (p) {
        graphics_built_.add(ns);
        uint64_t slowest = slowest_ns_.load(std::memory_order_relaxed);
        while (ns > slowest && !slowest_ns_.compare_exchange_weak(slowest, ns)) {
        }
    } else {
        failed_.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 10) {
            try {
                qilin::host::note("render: a graphics pipeline failed");
            } catch (const std::exception&) {
                std::fputs("render: a graphics pipeline failed\n", stderr);
            }
        }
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

VkShaderModule PipelineStore::fragment_module(const ProgramTemplate& t, const PipelineKey& key) {
    const size_t f = size_t(Stage::fragment);
    if (!key.late_tests || !t.infos[f]) return t.modules[f];
    return module(*t.infos[f], t.stage_hashes[f], 0, 0, 0, t.unwritten_inputs, true);
}

VkPipeline PipelineStore::build_plain(const ProgramTemplate& t, const PipelineKey& key) {
    if (device_lost_.load(std::memory_order_relaxed)) return VK_NULL_HANDLE;
    const VkShaderModule vertex = vertex_module(t, key), fragment = fragment_module(t, key);
    if (!vertex || (t.infos[size_t(Stage::fragment)] && !fragment)) return VK_NULL_HANDLE;
    GraphicsBuild b(t, key, vertex, fragment);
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
    t_refused = report_creation(vkCreateGraphicsPipelines(gpu_.device, cache_, 1, &gi, nullptr, &pl), "vkCreateGraphicsPipelines");
    if (t_refused != VK_SUCCESS) return VK_NULL_HANDLE;
    return pl;
}

// One of a pipeline's four library parts: 0 vertex input, 1 pre-rasterization shaders, 2 fragment shader, 3 fragment
// output. Each is made once for what it depends on (the shader parts: the program and little else).
std::string_view PipelineStore::library_id(LibraryIdBuffer& bytes, int part, const ProgramTemplate& t, const PipelineKey& key) {
    // A part uses a subset of the key's fields, with the content hash in place of the two program words.
    static_assert(sizeof t.content == sizeof key.program + sizeof key.program_hi);
    bytes[0] = char(part);
    size_t size = 1;
    const auto take = [&](const auto& v) {
        std::memcpy(bytes.data() + size, &v, sizeof v);
        size += sizeof v;
    };
    switch (part) {
        case 0: take(key.attribs), take(key.binding_rates), take(key.topology_class); break;
        case 1:
            take(t.content), take(key.depth_remap), take(key.negative_one_to_one), take(key.polygon_mode);
            take(key.depth_clamp), take(key.vs_uint_inputs), take(key.vs_sint_inputs), take(key.vs_float_inputs);
            break;
        case 2: take(t.content), take(key.samples), take(key.alpha_to_coverage), take(key.late_tests); break;
        default:
            take(key.color_formats), take(key.depth_format), take(key.samples), take(key.alpha_to_coverage);
            take(key.logic_op_enable), take(key.logic_op), take(key.blend);
            break;
    }
    return {bytes.data(), size};
}

// The parts with shaders in them (the ones that compile) are built for this key.
bool PipelineStore::shader_parts_built(const ProgramTemplate& t, const PipelineKey& key) {
    LibraryIdBuffer bytes;
    const auto pre = library_id(bytes, 1, t, key);
    std::lock_guard lock(mutex_);
    const auto a = libraries_.find(pre);
    if (a == libraries_.end()) return false;
    return libraries_.contains(library_id(bytes, 2, t, key));
}

bool PipelineStore::fragment_part_needed(const ProgramTemplate& t, const PipelineKey& key) {
    LibraryIdBuffer bytes;
    const auto id = library_id(bytes, 2, t, key);
    std::lock_guard lock(mutex_);
    return !libraries_.contains(id) && !making_.contains(id);
}

VkPipeline PipelineStore::library_part(int part, const ProgramTemplate& t, const PipelineKey& key) {
    LibraryIdBuffer bytes;
    const auto id = library_id(bytes, part, t, key);
    {
        // (One that another thread is at: waited for, not compiled twice. If it fails there, tried here.)
        std::unique_lock lock(mutex_);
        for (;;) {
            if (auto it = libraries_.find(id); it != libraries_.end()) return it->second;
            if (making_.insert(id).second) break;
            built_.wait(lock);
        }
    }
    struct Made {
        PipelineStore& s;
        std::string_view id;
        ~Made() {
            {
                std::lock_guard lock(s.mutex_);
                s.making_.erase(id);
            }
            s.built_.notify_all();
        }
    } made{*this, id};
    const auto t0 = Clock::now();
    const VkShaderModule vertex = part == 1 ? vertex_module(t, key) : t.modules[size_t(Stage::vertex)];
    const VkShaderModule fragment = part == 2 ? fragment_module(t, key) : t.modules[size_t(Stage::fragment)];
    const bool whole = vertex && (fragment || !t.infos[size_t(Stage::fragment)]);
    const VkPipeline pl = whole ? make_part(part, t, key, vertex, fragment) : VK_NULL_HANDLE;
    if (!pl) return VK_NULL_HANDLE;
    libraries_built_.add(ns_since(t0));
    VkPipeline cached = VK_NULL_HANDLE;
    try {
        std::lock_guard lock(mutex_);
        const auto [it, fresh] = libraries_.try_emplace(std::string(id), pl);
        if (fresh) return pl;
        cached = it->second;
    } catch (const std::bad_alloc&) {
        t_refused = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    vkDestroyPipeline(gpu_.device, pl, nullptr);
    return cached;
}

VkPipeline PipelineStore::make_part(int part, const ProgramTemplate& t, const PipelineKey& key, VkShaderModule vertex,
                                    VkShaderModule fragment) {
    if (device_lost_.load(std::memory_order_relaxed)) return VK_NULL_HANDLE;
    GraphicsBuild b(t, key, vertex, fragment);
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
    t_refused = report_creation(vkCreateGraphicsPipelines(gpu_.device, cache_, 1, &gi, nullptr, &pl), "vkCreateGraphicsPipelines");
    return t_refused == VK_SUCCESS ? pl : VK_NULL_HANDLE;
}

VkPipeline PipelineStore::build_linked(const ProgramTemplate& t, const PipelineKey& key) {
    std::array<VkPipeline, 4> parts{};
    for (int k = 0; k < 4; ++k)
        if (!(parts[size_t(k)] = library_part(k, t, key))) return VK_NULL_HANDLE;
    if (device_lost_.load(std::memory_order_relaxed)) return VK_NULL_HANDLE;
    const auto t0 = Clock::now();
    auto lib = vk<VkPipelineLibraryCreateInfoKHR>(VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
    lib.libraryCount = 4;
    lib.pLibraries = parts.data();
    auto gi = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &lib;
    gi.layout = t.layout;
    // A fast link (often on the draw thread) takes no pipeline cache: it gains nothing from one, and a driver may
    // hold the cache's lock through another thread's long compile with it.
    VkPipeline pl = VK_NULL_HANDLE;
    t_refused = report_creation(vkCreateGraphicsPipelines(gpu_.device, VK_NULL_HANDLE, 1, &gi, nullptr, &pl), "vkCreateGraphicsPipelines");
    if (t_refused != VK_SUCCESS) return VK_NULL_HANDLE;
    links_.add(ns_since(t0));
    return pl;
}

// ---- compute pipelines ------------------------------------------------------------------------------------------

VkPipeline PipelineStore::compute(const ProgramTemplate& t, bool draw) {
    if (device_lost_.load(std::memory_order_relaxed)) return VK_NULL_HANDLE;
    using State = ComputeEntry::State;
    std::unique_lock lock(mutex_);
    ComputeEntry* e = nullptr;
    const auto known = compute_.find(t.content);
    const bool created = known == compute_.end();
    if (created) e = compute_.emplace(t.content, std::make_unique<ComputeEntry>()).first->second.get();
    else e = known->second.get();
    if (e->state == State::done && (e->pipeline || !draw || !due_again(*e))) return e->pipeline;
    // A dispatch can't be skipped or drawn with a stand-in: its pipeline is built (or waited for) here. Building ahead
    // does every compute program first, so this is only a dispatch in the first moments of a first start.
    const auto t_wait = Clock::now();
    const qilin::rt::Waiting held_up(qilin::rt::WaitFor::pipeline);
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
    if (e->state == State::building) {
        built_.wait(lock, [&] { return e->state == State::done; });
        return e->pipeline;
    }
    e->state = State::building;
    lock.unlock();
    if (created) {
        try {
            record(t, nullptr);
        } catch (const std::exception&) {
            // A cache journal entry is optional. The dispatch still needs its pipeline.
        }
    }
    const auto t0 = Clock::now();
    auto ci = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    ci.stage = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = t.modules[size_t(Stage::compute)];
    ci.stage.pName = "main";
    ci.layout = t.layout;
    VkPipeline pl = VK_NULL_HANDLE;
    VkResult made = VK_ERROR_OUT_OF_HOST_MEMORY;
    try {
        made = report_creation(vkCreateComputePipelines(gpu_.device, cache_, 1, &ci, nullptr, &pl),
                               "vkCreateComputePipelines");
    } catch (const std::exception&) {
        // Publish failure so a dispatch waiting for this attempt can return.
    }
    if (made != VK_SUCCESS) {
        pl = VK_NULL_HANDLE;
        failed_.fetch_add(1, std::memory_order_relaxed);
    } else {
        compute_built_.add(ns_since(t0));
    }
    cache_dirty_.store(true, std::memory_order_relaxed);
    lock.lock();
    e->no_memory = qilin::host::out_of_memory(made);
    e->pipeline = pl;
    e->state = State::done;
    lock.unlock();
    built_.notify_all();
    return pl;
}

// ---- building ahead ---------------------------------------------------------------------------------------------

std::vector<KeyRecord> PipelineStore::take_recorded(Hash128 content) {
    std::lock_guard lock(mutex_);
    auto node = recorded_.extract(content);
    return node.empty() ? std::vector<KeyRecord>{} : std::move(node.mapped());
}

// A program the game just created, on a worker: this machine's recorded states of it.
void PipelineStore::build_for_load(const ProgramTemplate& t) {
    for (const KeyRecord& r : take_recorded(t.content)) {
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
