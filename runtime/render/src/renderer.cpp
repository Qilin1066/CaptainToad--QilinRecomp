// The renderer (render.hpp). Game threads hand their work (texture lifetimes, submitted command lists, presents) to
// an inbox in order; the main thread's pump() takes it all and replays it into command buffers on the display's
// queue, one submission per present and one at the end of each pump. Every Vulkan call is made on the main thread.
//
// Textures get their Vulkan image on first use (a render target set, a copy, a present), not when the game creates
// them: most of a game's textures are never touched by the commands replayed so far. Their guest texels are
// uploaded then, and again after texture_written.
//
// Replay keeps the GPU state the game set (render targets, viewport, scissor) across command lists, as the
// hardware does. Clears are scissored and run inside a render pass on the current targets
// (vkCmdClearAttachments); the pass stays open across clears, which is where draws will go too. Copies are a
// vkCmdCopyImage when the formats and sizes match, else a blit (or a resolve from a multisampled texture); copies
// within one image are made in GENERAL layout, and overlapping ones are dropped.
//
// A present shows the window texture itself (its UNORM form: the display shows the stored values) where nothing else is
// needed: the game has two and more, and draws into the one shown only once the next is. A crop, several samples, the
// progress bar and frame generation take a copy. That goes into one of two images of the renderer's own (the UNORM form of an sRGB
// format: the display shows the stored values) and hands that to Display::present_image, which keeps it until the
// next present: the game may draw into its window texture again at once.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "nx/pacing/pacing.hpp"
#include "fsr3/fsr3_upscale.hpp"
#include "fsr3/fsr3_fg.hpp"
#include "nx/render/present.hpp"
#include "pipeline_store.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/long_frame.hpp"
#include "qilin/rt/options.hpp"
#include "render_internal.hpp"
#include "recording.hpp"
#include "replayer.hpp"
#include "scene_motion.hpp"
#include "texture_ahead.hpp"

namespace nx::render::detail {

using qilin::host::check;

namespace {
uint64_t steady_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace

void note(int& count, int limit, const char* format, ...) {
    if (count++ >= limit) return;
    va_list args;
    va_start(args, format);
    char text[1024];
    std::vsnprintf(text, sizeof text, format, args);
    qilin::host::note("render: %s", text);
    va_end(args);
}

// Never destroyed: game threads can still call in while statics are torn down.
Inbox& inbox() {
    static Inbox* in = new Inbox;
    return *in;
}

void Inbox::enqueue(Work&& item) {
    const size_t pending = pending_work();
    if (work_.size() == work_.capacity() && work_head_ >= pending) compact_work();
    work_.push_back(std::move(item));
    ++queued;
    if (!pending) work_ready.notify_one();
}

void Inbox::reserve_work(size_t count) {
    if (count <= work_.capacity() - work_.size()) return;
    compact_work();
    if (count <= work_.capacity() - work_.size()) return;
    if (count > work_.max_size() - work_.size()) throw std::bad_alloc{};
    work_.reserve(std::max(work_.size() + count, work_.capacity() + work_.capacity() / 2));
}

void Inbox::compact_work() {
    if (!work_head_) return;
    work_.erase(work_.begin(), work_.begin() + std::ptrdiff_t(work_head_));
    work_head_ = 0;
    reset_texture_work_index();
}

void Inbox::reset_texture_work_index() {
    queued_texture_creates_.clear();
    indexed_texture_work_ = work_head_;
}

uint64_t Inbox::take(std::vector<Work>& batch, uint64_t through) {
    const uint64_t before = queued - pending_work();
    if (through <= before || before == queued) return 0;
    if (through >= queued) {
        compact_work();
        batch.swap(work_);
        reset_texture_work_index();
        return queued;
    }
    const auto first = work_.begin() + std::ptrdiff_t(work_head_);
    const auto count = std::ptrdiff_t(through - before);
    batch.assign(std::make_move_iterator(first), std::make_move_iterator(first + count));
    work_head_ += size_t(count);
    return through;
}

void Inbox::requeue(std::span<Work> items) {
    if (items.size() <= work_head_) {
        work_head_ -= items.size();
        std::ranges::move(items, work_.begin() + std::ptrdiff_t(work_head_));
    } else {
        compact_work();
        work_.insert(work_.begin(), std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
    }
    reset_texture_work_index();
}

void Inbox::disconnect() {
    attached = false;
    reset_texture_work_index();
    ++attachment_epoch;
    wait_targets.clear();
    // Work already replayed is as done as it gets. Unreplayed work keeps its tickets.
    completed = std::max(completed, queued - pending_work());
    done.notify_all();
}

void Inbox::complete_present(uint64_t ticket, bool has_image) {
    // Normal completion and error cleanup can both encounter the same present.
    if (ticket <= last_present_ticket_) return;
    last_present_ticket_ = ticket;
    ++presents_replayed;
    last_present_has_image = has_image;
}

void post(Work w) {
    Inbox& in = inbox();
    std::lock_guard lock(in.mutex);
    in.enqueue(std::move(w));
}

std::unordered_map<TextureId, Texture>& textures() {
    static auto* t = new std::unordered_map<TextureId, Texture>;
    return *t;
}

namespace {
uint64_t last_address(uint64_t address, uint64_t size) {
    return address + std::min(size - 1, UINT64_MAX - address);
}

void forget_texture_backing(TextureDesc& desc) {
    desc.memory = nullptr;
    desc.storage_size = 0;
    desc.cpu_visible = false;
}
}  // namespace

void Inbox::retire_detached_texture_memory(uint64_t address, uint64_t size) {
    if (attached || !size) return;
    if (attachment_epoch) retired_texture_memory_.emplace_back(address, last_address(address, size));
    // Index only queued texture snapshots with backing memory. Normal posting and playback need no index.
    indexed_texture_work_ = std::max(indexed_texture_work_, work_head_);
    for (; indexed_texture_work_ < work_.size(); ++indexed_texture_work_) {
        if (const auto* create = std::get_if<CreateWork>(&work_[indexed_texture_work_]);
            create && create->desc.memory && create->desc.storage_size)
            queued_texture_creates_.push_back(indexed_texture_work_);
    }
    // Invalidate snapshots already in the queue. A later create can legitimately use the same address.
    std::erase_if(queued_texture_creates_, [&](size_t index) {
        if (index < work_head_) return true;
        auto& desc = std::get<CreateWork>(work_[index]).desc;
        if (!texture_memory_overlaps(desc, address, size)) return false;
        forget_texture_backing(desc);
        return true;
    });
}

void Inbox::discard_retired_texture_backing() {
    if (retired_texture_memory_.empty()) return;
    // Coalesce overlapping and adjacent retirements once, then look up each carried texture by address.
    std::sort(retired_texture_memory_.begin(), retired_texture_memory_.end());
    size_t merged = 0;
    for (const auto range : retired_texture_memory_) {
        if (merged) {
            auto& previous = retired_texture_memory_[merged - 1];
            if (range.first <= previous.second || range.first - previous.second == 1) {
                previous.second = std::max(previous.second, range.second);
                continue;
            }
        }
        retired_texture_memory_[merged++] = range;
    }
    retired_texture_memory_.resize(merged);
    for (auto& [id, texture] : textures()) {
        if (!texture.desc.memory || !texture.desc.storage_size) continue;
        const auto start = reinterpret_cast<uintptr_t>(texture.desc.memory);
        const auto after = std::ranges::upper_bound(retired_texture_memory_, last_address(start, texture.desc.storage_size),
                                                    {}, [](const auto& range) { return range.first; });
        if (after == retired_texture_memory_.begin() || std::prev(after)->second < start) continue;
        forget_texture_backing(texture.desc);
        texture.dirty = texture.drawn = texture.readback_complete = false;
        texture.recovery = {};
    }
    retired_texture_memory_.clear();
}

VkSampleCountFlagBits sample_bits(uint32_t samples) {
    switch (samples) {
        case 2: return VK_SAMPLE_COUNT_2_BIT;
        case 4: return VK_SAMPLE_COUNT_4_BIT;
        case 8: return VK_SAMPLE_COUNT_8_BIT;
        case 16: return VK_SAMPLE_COUNT_16_BIT;
        default: return VK_SAMPLE_COUNT_1_BIT;
    }
}

// The core formats cover the usual targets and vertex attributes. Retain a stable
// entry for the first device in each slot and use the map for aliases on other
// devices and for the sparse, high-numbered extension formats.
const VkFormatProperties& format_properties(VkPhysicalDevice physical, VkFormat format) {
    struct Entry {
        VkPhysicalDevice device = VK_NULL_HANDLE;
        VkFormatProperties properties{};
    };
    thread_local std::array<Entry, VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1> core;
    const auto index = static_cast<size_t>(format);
    if (physical && index < core.size()) {
        auto& entry = core[index];
        if (entry.device == physical) return entry.properties;
        if (!entry.device) {
            vkGetPhysicalDeviceFormatProperties(physical, format, &entry.properties);
            entry.device = physical;
            return entry.properties;
        }
    }
    thread_local std::map<std::pair<VkPhysicalDevice, VkFormat>, VkFormatProperties> known;
    const auto [it, added] = known.try_emplace({physical, format});
    if (added) vkGetPhysicalDeviceFormatProperties(physical, format, &it->second);
    return it->second;
}

VkFormatFeatureFlags optimal_features(const qilin::host::Gpu& gpu, VkFormat format) {
    return format_properties(gpu.physical, format).optimalTilingFeatures;
}

VkFormat srgb_twin(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8_SRGB;
        case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_SRGB;
        case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}

namespace {

// Whether an image can be seen in `format` (and, `storage`, be written by shaders) as it was made.
bool shows(const GpuImage& img, VkFormat format, bool storage) {
    return img.open || (!storage && (format == img.format || format == srgb_twin(img.format)));
}

Replayer* g_replayer = nullptr;  // main thread only
PresentFilter g_present_filter;   // set_present_filter (main thread only)
FilterIdle g_filter_idle;         // set_present_filter
ViewRetired g_view_retired;       // set_view_retired (main thread only)

template <typename Fn>
void diagnostic_entries(const char* name, Fn use) {
    const char* raw = std::getenv(name);
    if (!raw) return;
    std::string_view list(raw);
    while (!list.empty()) {
        const auto comma = list.find(',');
        const auto item = qilin::rt::trim_number(list.substr(0, comma));
        if (!item.empty() && !use(item))
            qilin::host::note("render diagnostics: %s rejected entry '%.*s'",
                         name, int(std::min<size_t>(item.size(), 120)), item.data());
        if (comma == list.npos) break;
        list.remove_prefix(comma + 1);
    }
}

std::optional<uint64_t> diagnostic_texture(std::string_view id) {
    id = qilin::rt::trim_number(id);
    if (id.starts_with("0x") || id.starts_with("0X")) id.remove_prefix(2);
    return qilin::rt::parse_integer<uint64_t>(id, 16);
}

uint64_t diagnostic_profile_ns(double ms) {
    if (ms <= 0.0) return 0;
    const double ns = ms * 1e6;
    if (ns >= 0x1p64) return UINT64_MAX;
    return static_cast<uint64_t>(ns);
}

}  // namespace

namespace {
struct Carried {
    std::vector<std::pair<ProgramId, std::vector<ShaderStage>>> programs;
    std::unordered_map<uint64_t, std::vector<PoolEntry>> textures;
    std::unordered_map<uint64_t, std::vector<SamplerEntry>> samplers;
    std::optional<KeptState> state;
};
Carried& carried() {
    static auto* c = new Carried;
    return *c;
}
}  // namespace

Replayer::Replayer(qilin::host::Display& display, std::string_view timing)
    : display_(display), gpu_(display.gpu()),
      guest_copy_alignment_(std::max<VkDeviceSize>({gpu_.properties.limits.minUniformBufferOffsetAlignment,
                                                   gpu_.properties.limits.minStorageBufferOffsetAlignment,
                                                   gpu_.properties.limits.minTexelBufferOffsetAlignment, 16})) {
    configure(gpu_.physical, gpu_.bc, gpu_.astc_ldr);
    memory_ = std::make_unique<MemoryPool>(gpu_);
    memory_ahead_ = std::make_unique<MemoryAhead>(*memory_, kChunk, kUploadUsage);
    namespace rt = qilin::rt;
    stats_on_ = rt::env_switch("TOAD_RENDER_STATS");
    trace_on_ = rt::env_switch("TOAD_RENDER_TRACE");
    trace_directory_ = rt::environment_path("TOAD_RENDER_TRACE_DIR");
    memstats_every_ = rt::env_integer<uint64_t>("TOAD_VK_MEMSTATS").value_or(0);
    if (memstats_every_ == 1) memstats_every_ = 600;
    diagnostic_entries("TOAD_RENDER_WATCH", [&](std::string_view item) {
        if (const auto id = diagnostic_texture(item); id && *id) {
            if (std::ranges::find(watch_, *id) == watch_.end()) watch_.push_back(*id);
            return true;
        }
        return false;
    });
    diagnostic_entries("TOAD_RENDER_MARK", [&](std::string_view item) {
        if (const auto id = diagnostic_texture(item); id && *id) {
            if (std::ranges::find(mark_, *id) == mark_.end()) mark_.push_back(*id);
            return true;
        }
        return false;
    });
    no_cull_ = rt::env_switch("TOAD_RENDER_NO_CULL");
    copy_presents_ = rt::env_switch("TOAD_PRESENT_COPY");
    tiles_ = gpu_.draws_in_tiles() || rt::env_switch("TOAD_RENDER_TILES");  // (what only such a GPU gains by)
    profile_ns_ = diagnostic_profile_ns(rt::env_finite_real("TOAD_RENDER_PROFILE").value_or(0.0));
    if (const auto budget = rt::env_integer<uint64_t>("TOAD_RENDER_DUMP_BYTES"); budget && *budget)
        dump_budget_ = *budget;
    diagnostic_entries("TOAD_RENDER_DUMP", [&](std::string_view item) {
        const auto at = item.find('@');
        if (at == item.npos) return false;
        const auto id = diagnostic_texture(item.substr(0, at));
        item.remove_prefix(at + 1);
        const auto colon = item.find(':');
        const auto present = rt::parse_integer<uint64_t>(item.substr(0, colon));
        if (!id || !*id || !present || !*present) return false;
        DumpRequest r{*id, *present};
        if (colon != item.npos) {
            item.remove_prefix(colon + 1);
            const auto slash = item.find('/');
            const auto level = rt::parse_integer<uint32_t>(item.substr(0, slash));
            if (!level) return false;
            r.level = *level;
            r.layers = true;
            if (slash != item.npos) {
                r.layer = rt::parse_integer<uint32_t>(item.substr(slash + 1));
                if (!r.layer) return false;
            }
        }
        if (std::ranges::find(dumps_, r) == dumps_.end()) dumps_.push_back(r);
        return true;
    });
    diagnostic_entries("TOAD_RENDER_DUMP_INPUTS", [&](std::string_view item) {
        const auto at = item.find('@');
        if (at == item.npos) return false;
        const auto target = rt::trim_number(item.substr(0, at));
        const auto id = target == "window" ? std::optional<uint64_t>(0) : diagnostic_texture(target);
        item.remove_prefix(at + 1);
        const auto slash = item.find('/');
        const auto present = rt::parse_integer<uint64_t>(item.substr(0, slash));
        if (!id || (!*id && target != "window") || !present || !*present) return false;
        DumpRequest r{*id, *present};
        if (slash != item.npos) {
            item.remove_prefix(slash + 1);
            const auto dash = item.find('-');
            const auto from = rt::parse_integer<uint32_t>(item.substr(0, dash));
            const auto to = dash == item.npos ? std::optional<uint32_t>(UINT32_MAX)
                                             : rt::parse_integer<uint32_t>(item.substr(dash + 1));
            if (!from || !to || *from > *to) return false;
            r.from = *from;
            r.to = *to;
        }
        if (std::ranges::find(input_dumps_, r) == input_dumps_.end()) input_dumps_.push_back(r);
        return true;
    });
    struct StartupCommands {
        Replayer& renderer;
        bool armed = true;
        ~StartupCommands() {
            if (armed) renderer.destroy_frame_commands();
        }
    } startup{*this};
    auto pci = vk<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = gpu_.family;
    VkCommandPool pool = VK_NULL_HANDLE;
    check(vkCreateCommandPool(gpu_.device, &pci, nullptr, &pool), "vkCreateCommandPool");
    pool_ = pool;
    for (Frame& f : frames_) {
        auto cai = vk<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        cai.commandPool = pool_;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(gpu_.device, &cai, &f.cmd), "vkAllocateCommandBuffers");
        auto fci = vk<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        VkFence fence = VK_NULL_HANDLE;
        check(vkCreateFence(gpu_.device, &fci, nullptr, &fence), "vkCreateFence");
        f.fence = fence;
    }
    recorder_ = Recorder::asked();
    store_ = std::make_unique<PipelineStore>(gpu_, effective_pipeline_options());
    store_->on_missing([this] { look_ahead(); });
    dyn_.set_caps(store_->caps());
    timing_ = std::make_unique<FrameTiming>(gpu_, frames_.size(), timing);
    passes_ = std::make_unique<PassTiming>(gpu_, frames_.size());
    // What the game made while an earlier replayer drew (one whose device was lost): it won't make it again.
    Carried& kept = carried();
    for (auto& [id, stages] : kept.programs) {
        Program& p = programs_[id];
        p.set_stages(std::move(stages));
        p.generation = ++program_generation_;
        store_->announce(p.stages);
    }
    texture_pools_ = std::move(kept.textures);
    sampler_pools_ = std::move(kept.samplers);
    if (kept.state) {
        static_cast<KeptState&>(*this) = std::move(*kept.state);
        key_part(kPartTargets, 0);  // (the formats a pass has are the new device's: begin_pass() says them)
    }
    update_polygon_plan();
    update_depth_bias_plan();
    update_line_width();
    kept = {};
    for (auto& [id, t] : textures()) {
        t.format = host_format(t.desc.nvn_format);  // another device may sample others
        t.texel = {};
    }
    attach_store(store_.get());
    startup.armed = false;
}

Replayer::~Replayer() {
    if (const TextureAhead::Counts c = texture_ahead().counts(); c.used + c.changed + c.late)
        qilin::host::note("render: textures the card can't sample: %llu decoded ahead of their draw, %llu at it (%llu "
                     "changed since), %zu still ready; the pictures waited %.1f ms in all",
                     static_cast<unsigned long long>(c.used), static_cast<unsigned long long>(c.late + c.changed),
                     static_cast<unsigned long long>(c.changed), c.ready, decode_ms_);
    if (lost_) {
        // Nothing more comes of what the GPU was doing: what it held is given back as if it were done, without its results.
        vkDeviceWaitIdle(gpu_.device);
        for (Frame& f : frames_) {
            f.clear_write_backs(), f.target_backs.clear(), f.readback.clear();
            memory_->destroy(f.camera_motion_probe);
            reap(f);
        }
        cur_ = nullptr;
    } else {
        flush();
        wait_all();
    }
    if (lost_) {
        Carried& kept = carried();
        kept.programs.clear();
        for (auto& [id, p] : programs_) kept.programs.emplace_back(id, std::move(p.stages));
        kept.textures = std::move(texture_pools_);
        kept.samplers = std::move(sampler_pools_);
        for (auto& [id, pool] : kept.textures)
            for (PoolEntry& e : pool) e = {e.texture, e.view};  // (without the view made of it)
        for (auto& [id, pool] : kept.samplers)
            for (SamplerEntry& e : pool) e = {e.desc};
        // The state the game set, which it may never set again. (Not where its uniforms were copied to.)
        for (auto& stage : draw_.uniforms)
            for (auto& u : stage) u.copy = {}, u.epoch = 0;
        for (auto& stage : draw_.storage)
            for (auto& b : stage) b.copy = {}, b.epoch = 0;
        for (auto& v : draw_.vertex_buffers) v.copy = {}, v.epoch = 0;
        kept.state = std::move(static_cast<KeptState&>(*this));
    }
    for (auto& dump : pending_dumps_) dump.buffer.destroy(gpu_);
    cur_ = nullptr;  // (the GPU is done: what goes now goes at once)
    forget_kept();
    if (!lost_) display_.release_present_image();
    for (auto& [id, t] : textures()) {
        destroy_image(t.gpu);
        destroy_image(t.ahead);
        t.readback_queued = false;
        if (!lost_) t.readback_complete = false, t.recovery = {};
        t.recovery_read_present = t.recovery_write_present = 0;
        t.recovery_writes.clear();
        t.recovery_copy_slot = Texture::kNoRecoverySlot;
        t.held_clear_slot = 0;
        // A completed readback can restore the whole image of a single-level target. Pending writes from the lost device
        // were dropped above, so guest memory still holds the last completed copy.
        const bool restore = t.readback_complete && t.desc.levels == 1 && !t.desc.window;
        t.drawn = restore || t.recovery.size;
        t.dirty = t.desc.memory && !t.desc.window && (!t.desc.render_target || restore);
        t.image_unsupported = false;
    }
    for (GpuImage& img : shown_) destroy_image(img);
    if (fsr3_fg_checked_) qilin::host::fsr3_fg_shutdown();
    if (fsr3_initialized_) qilin::host::fsr3_upscale_shutdown();
    for (GpuImage* img : {&fsr3_input_, &fsr3_output_, &fsr3_hudless_, &fsr3_generated_, &fsr3_original_, &fsr3_composite_})
        destroy_image(*img);
    destroy_image(copy_staging_);
    for (auto& [id, t] : feedback_copies_) destroy_image(t.gpu);
    feedback_copies_.clear();
    destroy_pipeline_objects();
    for (Frame& f : frames_) {
        for (std::vector<PoolBuffer>* v : {&f.chunks, &f.staging, &f.staging_spare, &f.big, &f.big_spare})
            for (PoolBuffer& b : *v) memory_->destroy(b);
        memory_->destroy(f.card);
        for (VkSampler sm : f.retired_samplers) vkDestroySampler(gpu_.device, sm, nullptr);
        for (const auto* pools : {&f.pools, &f.retired_pools})
            for (VkDescriptorPool dp : *pools) vkDestroyDescriptorPool(gpu_.device, dp, nullptr);
    }
    memory_->destroy(recovery_spare_);
    for (VkDescriptorPool dp : set_cache_.pools) vkDestroyDescriptorPool(gpu_.device, dp, nullptr);
    destroy_frame_commands();
}

void Replayer::destroy_frame_commands() {
    for (Frame& f : frames_)
        if (f.fence) vkDestroyFence(gpu_.device, f.fence, nullptr);
    if (pool_) vkDestroyCommandPool(gpu_.device, pool_, nullptr);
}

// The frames before finished, and what only waits for reuse given back: images retired, spare buffers, and the images
// and kept buffers no draw has asked for in a while (`all`: every one the open command buffer doesn't use). They come
// back from guest memory when they are next drawn with.
void Replayer::make_room(bool all) {
    wait_all();
    if (!cur_ || copy_staging_used_ != recorded_) destroy_image(copy_staging_);
    memory_->destroy(recovery_spare_);
    memory_ahead_->release();
    if (targets_ahead_) drop_targets();
    drop_unused(all ? recorded_ : recorded_ - std::min<uint64_t>(recorded_, 300), UINT64_MAX, true);
    for (auto& [memory, k] : kept_.buffers) {
        // (Two presents ago: the count moves on while the frame that is being presented is still open.)
        if (!k.buffer.buffer || k.used + 2 > presents_seen_) continue;
        set_cache_.forget(k.buffer.buffer, VK_OBJECT_TYPE_BUFFER);
        kept_.bytes -= k.buffer.size;
        --kept_.count;
        memory_->destroy(k.buffer);
        k.state = KeptBuffer::State::lively, k.since = presents_seen_ + 1200;
    }
    for (Frame& f : frames_) {
        if (&f == cur_) continue;  // (being recorded: its spares are small beside the rest)
        for (std::vector<PoolBuffer>* spare : {&f.staging_spare, &f.big_spare}) {
            for (PoolBuffer& b : *spare) set_cache_.forget(b.buffer, VK_OBJECT_TYPE_BUFFER), memory_->destroy(b);
            spare->clear();
        }
        // The upload chunks a course's loading made: up to eleven of 8 MiB, of which a frame in play needs one.
        for (; f.chunks.size() > 1; f.chunks.pop_back())
            set_cache_.forget(f.chunks.back().buffer, VK_OBJECT_TYPE_BUFFER), memory_->destroy(f.chunks.back());
    }
}

// Graphics memory another program has filled for a moment, or that a resolution just changed still holds twice: room
// made, and tried again for up to three seconds, before everything that draws is begun anew (host::check).
void Replayer::with_room(const std::function<VkResult()>& make, const char* what) {
    VkResult r = make();
    for (int k = 0; qilin::host::out_of_memory(r) && k < 60; ++k) {
        if (!k) {
            static int said = 0;
            note(said, 5, "%s: no graphics memory just now: trying again for 3 seconds", what);
            make_room();
        } else if (k == 1) {
            make_room(true);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        r = make();
    }
    check(r, what);
}

// Images made of guest memory (or of another image) that no command buffer has used since the one numbered `since`: the
// longest unused first, until `enough` bytes are given back. `now`: destroyed at once, the GPU being done with them.
void Replayer::drop_unused(uint64_t since, VkDeviceSize enough, bool now) {
    VkDeviceSize given = 0;
    const auto drop = [&](GpuImage& img) {
        given += std::min(img.bytes, std::numeric_limits<VkDeviceSize>::max() - given);
        if (now) destroy_image(img);
        else retire(img);
    };
    for (auto& [id, copy] : feedback_copies_)
        if (copy.gpu && copy.used < since) drop(copy.gpu);
    if (given >= enough) {
        if (stats_on_) stats_[kGuestTrimEntriesSkipped] += textures().size();
        return;
    }

    const auto eligible = [&](TextureId id, const Texture& t) {
        // What the GPU drew is nowhere else.
        return t.gpu && t.used < since && t.uploadable && !t.drawn && t.desc.memory && !t.desc.render_target &&
               !t.desc.window && !t.gpu.presented && !in_pass(id);
    };
    const auto drop_guest = [&](Texture& t) {
        drop(t.gpu);
        t.dirty = true;
    };
    if (enough == std::numeric_limits<VkDeviceSize>::max()) {
        // There is no byte budget to distribute by age.
        for (auto& [id, t] : textures())
            if (eligible(id, t)) {
                drop_guest(t);
                if (stats_on_) ++stats_[kGuestTrimSortEntriesSkipped];
            }
        return;
    }

    std::vector<Texture*> unused;
    for (auto& [id, t] : textures())
        if (eligible(id, t)) unused.push_back(&t);
    std::ranges::sort(unused, {}, &Texture::used);
    for (Texture* t : unused) {
        if (given >= enough) break;
        drop_guest(*t);
    }
}

PoolBuffer Replayer::host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readable) {
    PoolBuffer b;
    with_room([&] { return memory_->host_buffer(size, usage, readable, b); }, "vkAllocateMemory (a buffer)");
    return b;
}

PoolBuffer Replayer::spare_buffer(std::vector<PoolBuffer>& spare, VkDeviceSize size, VkBufferUsageFlags usage,
                                  bool readable) {
    auto best = spare.end();
    for (auto it = spare.begin(); it != spare.end(); ++it)
        if (it->size >= size && it->size / 2 <= size && (best == spare.end() || it->size < best->size)) best = it;
    if (best == spare.end()) return host_buffer(size, usage, readable);
    const PoolBuffer b = *best;
    spare.erase(best);
    return b;
}

void Replayer::begin_frame() {
    Frame& f = frames_[next_frame_];
    if (f.pending) {
        const uint64_t t0 = timing_->on() ? steady_ns() : 0;
        wait_fence(f);
        if (timing_->on()) timing_->add_fence(presents_seen_ + 1, steady_ns() - t0);
        reap(f);
    }
    auto bi = vk<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(f.cmd, &bi), "vkBeginCommandBuffer");  // (what it held is reset by this)
    timing_->begin(f.cmd, size_t(&f - frames_.data()), presents_seen_ + 1);
    passes_->begin(f.cmd, size_t(&f - frames_.data()));
    f.graphics_pipeline = VK_NULL_HANDLE;
    f.compute_pipeline = VK_NULL_HANDLE;
    f.graphics_descriptors.forget();
    f.compute_descriptors.forget();
    f.vertex_buffers = {};
    f.direct_vertices = {};
    f.index_buffer = {};
    f.quad_indices = {};
    f.padded_vertices.prefix_size = 0;
    f.support = {};
    f.support_last = f.support_next = 0;
    f.storage_uniforms = {};
    f.texture_uniforms = {};
    f.shader_constants = {};
    cur_ = &f;
    ++recorded_;
    ++copies_epoch_;
    dyn_.invalidate();  // a new command buffer holds no dynamic state
    if (!builtins_made_) make_builtins();
    if (presents_seen_ >= trim_at_) {
        // Copies of targets of a scene gone by; and, where more is held than the system gives the game (it moves what is
        // over to the computer's memory, whatever it is, and the picture stutters), the textures of places left behind.
        constexpr uint64_t kEvery = 120, kUnused = 600;
        if (trim_at_ && recorded_ > kUnused) drop_unused(recorded_ - kUnused, over_budget(), false);
        trim_at_ = presents_seen_ + kEvery;
        // Textures no draw has asked for in 20 seconds: what was made ready for them goes back.
        if (presents_seen_ > arrived_at_ + 1200) {
            if (memory_ahead_->holds()) arriving_ = arriving_told_ = 0, memory_ahead_->release();
            if (targets_ahead_) drop_targets();
        }
    }
    keep_queued();
}

void Replayer::bind_pipeline(VkPipelineBindPoint point, VkPipeline pipeline) {
    VkPipeline& bound = point == VK_PIPELINE_BIND_POINT_GRAPHICS ? cur_->graphics_pipeline : cur_->compute_pipeline;
    if (bound == pipeline) return;
    vkCmdBindPipeline(cur_->cmd, point, pipeline);
    bound = pipeline;
}

void Replayer::mark_written(TextureId id, Texture& t) {
    if (!t.desc.cpu_visible || !cur_ || t.readback_queued) return;
    cur_->readback.push_back(id);
    t.readback_queued = true;
}

void Replayer::copy_back_targets() {
    Frame& f = *cur_;
    std::ranges::sort(f.readback);
    for (const TextureId id : f.readback) {
        const auto it = textures().find(id);
        // (Made anew since it was written, it isn't asked for. Its image may be another one: turn_over, open_image.)
        if (it == textures().end() || !it->second.readback_queued) continue;
        Texture& t = it->second;
        t.readback_queued = false;
        const TextureDesc& d = t.desc;
        const bool plain = (d.dim == Dim::D2 || d.dim == Dim::Rectangle) && t.uploadable && t.gpu &&
                           t.gpu.format == t.format.vk && t.gpu.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                           t.gpu.samples == VK_SAMPLE_COUNT_1_BIT && (t.gpu.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
                           t.format.block_width == 1 && t.format.block_height == 1 && t.format.bytes && d.memory &&
                           d.width && d.height && d.width <= t.gpu.width && d.height <= t.gpu.height;
        const uint64_t row = uint64_t(d.width) * t.format.bytes;
        if (!plain || row > kCpuVisibleMaxBytes / d.height) {
            static int skipped = 0;
            note(skipped, 5, "texture %llx (NVN format 0x%x, %ux%u) in a CPU-visible pool: not copied back",
                 static_cast<unsigned long long>(id), d.nvn_format, d.width, d.height);
            continue;
        }
        const uint64_t bytes = row * d.height;
        Frame::TargetBack back{id, t.made, const_cast<uint8_t*>(d.memory), d.storage_size, nullptr,
                               nx::gpu::Surface{d.width, d.height, 1, t.format.bytes, d.block_height_log2, 0}, d.stride};
        const uint64_t need = d.stride ? uint64_t(d.stride) * (d.height - 1) + row : nx::gpu::block_linear_size(back.surface);
        if (need > d.storage_size || (d.stride && d.stride < row)) continue;
        // Give the frame ownership before recording commands that use the buffer.
        PoolBuffer& staging = f.staging.emplace_back();
        try {
            staging = spare_buffer(f.staging_spare, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        } catch (...) {
            f.staging.pop_back();
            throw;
        }
        if (!staging.mapped) {
            memory_->destroy(staging);
            f.staging.pop_back();
            continue;
        }
        barrier(t.gpu, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {d.width, d.height, 1};
        back.data = static_cast<const uint8_t*>(staging.mapped);
        f.target_backs.push_back(back);
        vkCmdCopyImageToBuffer(f.cmd, t.gpu.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1, &region);
    }
    f.readback.clear();
}

void Replayer::submit_frame(uint64_t ticket) {
    store_->check_device();
    end_pass();
    clear_all_held();
    flush_barriers();
    Frame& f = *cur_;
    copy_back_targets();
    if (!f.write_backs.empty() || !f.target_backs.empty() || f.recovery_back.size || f.camera_motion_probe) {
        auto mb = vk<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        auto d = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(f.cmd, &d);
    }
    passes_->end(f.cmd, size_t(&f - frames_.data()));
    timing_->end(f.cmd, size_t(&f - frames_.data()));
    check(vkEndCommandBuffer(f.cmd), "vkEndCommandBuffer");
    check(vkResetFences(gpu_.device, 1, &f.fence), "vkResetFences");
    auto cbi = vk<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
    cbi.commandBuffer = f.cmd;
    auto si = vk<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    qilin::host::queue_submit(gpu_, si, f.fence, [this] { make_room(); });
    f.pending = true;
    if (!f.write_backs.empty()) pending_buffer_writes_ |= 1u << next_frame_;
    f.ticket = ticket;
    cur_ticket_ = ticket, open_work_ = 0;
    next_frame_ = (next_frame_ + 1) % frames_.size();
    cur_ = nullptr;
}

void Replayer::reap(Frame& f) {
    if (const uint64_t flip = std::exchange(f.flip, 0)) pacing::frame_ready(flip, steady_ns());
    const auto slot = size_t(&f - frames_.data());
    if (!lost_) {
        timing_->reaped(slot);
        passes_->reaped(slot);
    }
    if (f.camera_motion_probe) report_camera_motion(f);
    // What the shaders wrote, into guest memory before anyone waiting on the frame goes on (in recorded order).
    for (const Frame::WriteBack& w : f.write_backs) std::memcpy(w.guest, w.data, w.size);
    f.clear_write_backs();
    pending_buffer_writes_ &= ~(1u << slot);
    for (const Frame::TargetBack& b : f.target_backs) {
        // Destroyed, made again or its memory moved since the copy: that memory may be something else's now.
        const auto it = textures().find(b.id);
        if (it == textures().end() || it->second.desc.memory != b.guest || it->second.made != b.made) continue;
        const uint64_t row = uint64_t(b.surface.width) * b.surface.bytes_per_element;
        if (b.stride == row)
            std::memcpy(b.guest, b.data, size_t(row * b.surface.height));
        else if (b.stride)
            for (uint32_t y = 0; y < b.surface.height; ++y) std::memcpy(b.guest + uint64_t(y) * b.stride, b.data + y * row, row);
        else if (!nx::gpu::swizzle({b.data, size_t(row * b.surface.height)}, {b.guest, size_t(b.guest_size)}, b.surface))
            continue;
        it->second.readback_complete = true;
    }
    f.target_backs.clear();
    complete_recovery_copy(f);
    for (const auto& entry : f.buffer_views) vkDestroyBufferView(gpu_.device, entry.second, nullptr);
    f.buffer_views.clear();
    // Kept for the slot's next use; what that use did not take goes.
    for (PoolBuffer& b : f.staging_spare) memory_->destroy(b);
    f.staging_spare = std::move(f.staging);
    f.staging.clear();
    for (GpuImage& img : f.retired) destroy_image(img);
    f.retired.clear();
    for (VkPipeline pl : f.retired_pipelines) vkDestroyPipeline(gpu_.device, pl, nullptr);
    f.retired_pipelines.clear();
    for (Program& p : f.retired_programs) destroy_program_objects(p);
    f.retired_programs.clear();
    for (PoolBuffer& b : f.big_spare) set_cache_.forget(b.buffer, VK_OBJECT_TYPE_BUFFER), memory_->destroy(b);
    f.big_spare = std::move(f.big);
    f.big.clear();
    for (PoolBuffer& b : f.retired_buffers) set_cache_.forget(b.buffer, VK_OBJECT_TYPE_BUFFER), memory_->destroy(b);
    f.retired_buffers.clear();
    for (VkSampler sm : f.retired_samplers) destroy_sampler(sm);
    f.retired_samplers.clear();
    // The upload chunks a spike made go once the slot's recent uses have needed fewer (bounded.hpp).
    const size_t used_chunks = std::min(f.chunks.size(), f.chunk + (f.chunk_used ? 1 : 0));
    for (const size_t keep = f.chunk_trim.keep(used_chunks, f.chunks.size()); f.chunks.size() > keep;) {
        set_cache_.forget(f.chunks.back().buffer, VK_OBJECT_TYPE_BUFFER);
        memory_->destroy(f.chunks.back());
        f.chunks.pop_back();
    }
    f.chunk = 0, f.chunk_used = 0, f.card_used = 0;
    if (!lost_ && f.pool_used) {
        // These sets are private to the completed slot. A pool short of memory
        // can be destroyed and replaced when the slot next allocates a set.
        const size_t used = std::min(f.pool + 1, f.pools.size());
        bool discarded = false;
        for (size_t k = 0; k < used; ++k) {
            VkDescriptorPool& pool = f.pools[k];
            const VkResult result = vkResetDescriptorPool(gpu_.device, pool, 0);
            if (qilin::host::out_of_memory(result)) {
                vkDestroyDescriptorPool(gpu_.device, std::exchange(pool, VK_NULL_HANDLE), nullptr);
                discarded = true;
            } else {
                check(result, "vkResetDescriptorPool");
            }
        }
        if (discarded) std::erase(f.pools, VK_NULL_HANDLE);
    }
    f.pool = 0, f.pool_used = false;
    for (VkDescriptorPool dp : f.retired_pools) vkDestroyDescriptorPool(gpu_.device, dp, nullptr);
    f.retired_pools.clear();
    f.copied.clear(stats_on_ ? &stats_[kGuestCopySlotsClearedDirectly] : nullptr);
    f.pending = false;
    Inbox& in = inbox();
    {
        std::lock_guard lock(in.mutex);
        in.completed = std::max(in.completed, f.ticket);
    }
    in.done.notify_all();
}

// A frame's fence. A GPU that stops without the driver noticing (no device loss) would otherwise hold the main thread,
// and with it the game, for good and without a word: past a limit the program ends with the reason in the log.
void Replayer::wait_fence(const Frame& f) { qilin::host::wait_fence(gpu_.device, f.fence, "a frame"); }

// Frames complete in the order they were submitted (one queue): oldest first.
void Replayer::reap_finished(const Frame* through) {
    if (through) wait_fence(*through);  // its fence also covers every older submission on this queue
    for (size_t k = 0; k < frames_.size(); ++k) {
        Frame& f = frames_[(next_frame_ + k) % frames_.size()];
        if (!f.pending) continue;
        if (!through) {
            const VkResult status = vkGetFenceStatus(gpu_.device, f.fence);
            if (status == VK_NOT_READY) return;
            check(status, "vkGetFenceStatus");
        }
        reap(f);
        if (&f == through) return;
    }
}

void Replayer::wait_all() {
    for (size_t offset = frames_.size(); offset > 0; --offset) {
        const Frame& frame = frames_[(next_frame_ + offset - 1) % frames_.size()];
        if (frame.pending) return reap_finished(&frame);
    }
}

void Replayer::finish_through(uint64_t ticket) {
    if (cur_ticket_ < ticket) {
        pump(false, ticket);
        if (cur_ticket_ < ticket) flush();
    }
    for (size_t offset = 0; offset < frames_.size(); ++offset) {
        const Frame& frame = frames_[(next_frame_ + offset) % frames_.size()];
        if (frame.pending && frame.ticket >= ticket) return reap_finished(&frame);
    }
}

void Replayer::log_stats(uint64_t presents) {
    static constexpr const char* kNames[kStatCount] = {
        "draws", "drawn", "no-program", "invalid-program", "unsupported-stage", "no-vertex-stage", "no-targets",
        "empty-viewport", "empty-scissor", "no-pipeline", "pipeline-building", "passes", "clears", "copies", "dispatches", "uploads",
        "guest-writes-ignored", "shown-directly", "support-uploads", "support-reused", "pool-lookups", "pool-reused", "quad-indices-reused", "vertex-copies-reused", "index-copies-reused",
        "target-checks", "target-checks-reused", "targets-repeated", "texture-lookups-reused", "attachment-views-reused", "view-fits-skipped", "descriptor-bind-skips", "descriptor-offsets-reused", "uniform-sets-reused", "scissor-rects-reused", "pass-keys-skipped", "pass-keys-reused", "read-hints-skipped", "read-hint-lookups-reused", "early-hints-skipped",
        "barrier-entries-skipped", "barrier-merges", "held-clear-lookups-skipped", "attachment-write-lookups-skipped",
        "depth-clear-lookups-skipped", "held-clear-lists-reused", "feedback-slot-scans-skipped", "feedback-mip-lookups-skipped",
        "program-lookups-reused", "feedback-program-lookups-skipped", "draw-state-checks", "draw-state-checks-in-insertion-order",
        "shader-sets-repeated", "stencil-commands-merged", "texture-bindings-reused", "sampler-override-reads", "sampler-pool-uses",
        "mixed-barrier-entries-skipped", "target-map-lookups-skipped", "base-target-views", "depth-stencil-plans",
        "tile-program-lookups-skipped", "viewports-reused", "polygon-plans", "padded-vertex-uploads-reused", "compact-index-bytes-saved",
        "previous-index-uploads-reused", "vertex-fetch-limits-reused", "instance-divisions-skipped", "vertex-setups-reused",
        "pass-formats-reused", "empty-held-clears-skipped", "alpha-test-plans", "depth-bias-plans", "depth-bias-plans-used",
        "ready-sampled-views", "sampler-entry-hits", "inactive-descriptor-slots-skipped", "descriptor-bind-slots-skipped",
        "texture-descriptor-plans-used", "texel-plans-reused", "texture-handle-ranges-used", "uniform-texture-handles-read",
        "shader-constant-copies-reused", "generated-uniform-bytes-skipped", "storage-locations-used", "read-only-storage-copies-reused",
        "write-back-index-hits", "pending-write-scans-skipped", "guest-copy-entries-skipped", "guest-copy-slots-cleared-directly",
        "uniform-sets-after-unrelated-bind", "uniform-places-kept-with-new-support", "read-hint-ranges-reused", "target-locations-reused",
        "fixed-feedback-lods-used", "feedback-pool-sources-reused", "same-draw-feedback-copies-reused",
        "clean-copy-mips-skipped", "join-barrier-entries-skipped", "indexed-mip-barriers", "overwritten-color-clears-skipped",
        "held-drain-lookups-skipped", "held-queue-duplicates-skipped", "held-uncleared-slots-skipped", "held-empty-alias-slots-skipped",
        "clear-format-lookups-skipped", "float-clear-colors-copied", "tile-load-slots-skipped", "tile-store-slots-skipped",
        "hidden-load-slots-skipped", "tile-color-plans-reused", "tile-color-plans-skipped", "baked-blend-slots-skipped", "dynamic-attrib-slots-skipped",
        "dynamic-vertex-compare-slots-skipped", "dynamic-blend-payload-slots-skipped", "draw-state-evictions", "copy-staging-reused",
        "guest-copy-probes-reused", "guest-trim-entries-skipped", "guest-trim-sort-entries-skipped"};
    std::string line;
    for (uint32_t k = 0; k < kStatCount; ++k)
        if (stats_[k]) line += " " + std::string(kNames[k]) + "=" + std::to_string(stats_[k]);
    if (kept_.count) line += " kept-buffers=" + std::to_string(kept_.count) + " (" + std::to_string(kept_.bytes >> 10) + " KiB)";
    qilin::host::note("render stats @%llu:%s", static_cast<unsigned long long>(presents), line.c_str());
    stats_ = {};
}

void Replayer::forget_pipelines() { store_->forget_files(); }

bool Replayer::busy() const {
    for (const Frame& f : frames_)
        if (f.pending) return true;
    return false;
}

uint32_t Replayer::wait_for_work_us(uint32_t max_wait_us, bool waiting) const {
    if (has_unsubmitted_work()) {
        if (waiting) return 0;
        const uint64_t elapsed = steady_ns() - open_since_;
        if (elapsed >= kOpenNs) return 0;
        max_wait_us = std::min(max_wait_us, uint32_t((kOpenNs - elapsed + 999u) / 1000u));
    }
    return busy() ? std::min(max_wait_us, 1000u) : max_wait_us;
}

void Replayer::wait_for_gpu(uint32_t max_wait_us) {
    for (size_t k = 0; k < frames_.size(); ++k) {
        Frame& f = frames_[(next_frame_ + k) % frames_.size()];
        if (!f.pending) continue;
        const VkResult r = vkWaitForFences(gpu_.device, 1, &f.fence, VK_TRUE, uint64_t{max_wait_us} * 1000);
        if (r != VK_TIMEOUT) {
            check(r, "vkWaitForFences");
            reap(f);  // a successful wait already confirmed this oldest frame is done
        }
        return;
    }
}

// The device went while work[at] was replayed: its draws are lost, but the textures, programs and pool entries made
// from there on must still be heard of, by the replayer on the next device. They go back to the front of the queue
// (their numbers, counted from its end, stay).
void Replayer::keep_unreplayed(std::vector<Work>& work, size_t at, uint64_t ticket) {
    Inbox& in = inbox();
    {
        std::lock_guard lock(in.mutex);
        if (std::holds_alternative<PresentWork>(work[at])) in.complete_present(ticket, false);
        // (Of a submission whose first command wasn't reached nothing is lost.)
        if (const auto* s = std::get_if<SubmitWork>(&work[at]); s && ahead_.work == s) keep_state(*s), ++at;
        else if (std::holds_alternative<PresentWork>(work[at])) ++at;
        in.requeue(std::span(work).subspan(at));
    }
    in.done.notify_all();
}

// The rest of a submission that the lost device drew only in part: what it sets and writes, without drawing.
void Replayer::keep_state(const SubmitWork& s) {
    if (!cur_) return;
    const Ahead at = ahead_;
    ahead_ = {};
    for (size_t l = at.stretch; l < s.stretches.size(); ++l)
        for (size_t k = l == at.stretch ? at.command + 1 : 0; k < s.stretches[l].size(); ++k)
            std::visit(Overloaded{
                           [&](const Boxed<SetRenderTargets>& t) { set_targets(*t); },
                           [](const Draw&) {},
                           [](const DrawIndexed&) {},
                           [](const DrawIndirect&) {},
                           [](const Boxed<DrawIndexedIndirect>&) {},
                           [](const Dispatch&) {},
                           [](const DispatchIndirect&) {},
                           [](const Barrier&) {},
                           [](const ClearColor&) {},
                           [](const ClearDepthStencil&) {},
                           [](const Boxed<SceneCapture>&) {},
                           [](const SceneDepth&) {},
                           [](const Boxed<CopyTexture>&) {},
                           [](const Boxed<ClearTexture>&) {},
                           [&](const auto&) { state(s.stretches[l][k]); },
                       },
                       s.stretches[l][k]);
}

void Replayer::pump(bool may_hold, uint64_t through) {
    memory_ahead_->check_device();
    store_->check_device();
    pump_may_hold_ = may_hold;
    reap_finished();
    store_->tick();
    if (!targets_to_make_.empty()) make_targets();
    if (held_present_) {
        if (pump_may_hold_ && !held_due(0)) return;
        if (held_present_->flip > steady_ns()) pacing::sleep_until(held_present_->flip);
        show_held();
    }
    Inbox& in = inbox();
    std::vector<Work> work;
    uint64_t last = 0;
    size_t k = 0;  // the item being replayed
    {
        std::lock_guard lock(in.mutex);
        // Flush at the earliest pending game-thread fence. Keep later work in
        // the mailbox so it cannot delay that waiter in the same submission.
        if (may_hold) through = std::min(through, in.next_wait());
        last = in.take(replay_work_, through);
        if (last) work.swap(replay_work_);
    }
    if (!work.empty()) {
        const uint64_t first = last - work.size() + 1;
        try {
        if (timing_->on()) {
            for (; k < work.size(); ++k) {
                const uint64_t frame = presents_seen_ + 1, t0 = steady_ns();
                run(work[k], first + k);
                const uint64_t t1 = steady_ns();
                if (const auto* p = std::get_if<PresentWork>(&work[k])) {
                    timing_->add_present(frame, t1 - t0 - std::min(t1 - t0, flip_wait_ns_));
                    if (held_present_) {
                        ++k;
                        break;
                    }
                    if (presents_seen_ + 1 != frame) timing_->presented(frame, t1, p->game);
                } else {
                    timing_->add_replay(frame, t1 - t0);
                    cost_ns_[kCostCount] += t1 - t0;
                }
            }
        } else if (profile_ns_) {
            for (; k < work.size() && !held_present_; ++k) {
                const uint64_t t0 = steady_ns();
                run(work[k], first + k);
                cost_ns_[kCostCount] += steady_ns() - t0;
            }
        } else {
            for (; k < work.size() && !held_present_; ++k) run(work[k], first + k);
        }
        } catch (...) {  // (the device, or no memory: std::bad_alloc)
            keep_unreplayed(work, k, first + k);
            throw;
        }
        if (held_present_) {  // what came after it waits for it, at the front of the queue again
            last = first + k - 1;
            const auto rest = work.begin() + std::ptrdiff_t(k);
            std::lock_guard lock(in.mutex);
            in.requeue(std::span(work).subspan(k));
            work.erase(rest, work.end());
        }
        ask_ahead();
        if (last > cur_ticket_) {
            if (!open_work_) open_since_ = steady_ns();
            open_work_ = last;  // replayed into the open command buffer, not yet submitted
        }
        // A loading burst should not permanently size the normal frame queue.
        constexpr size_t retained_work_bytes = 256 * 1024;
        if (work.capacity() <= retained_work_bytes / sizeof(Work)) {
            work.clear();
            replay_work_.swap(work);
        }
    }
    if (!has_unsubmitted_work()) return;
    bool waiting = false;
    {
        std::lock_guard lock(in.mutex);
        waiting = in.held();
    }
    // The open command buffer goes to the GPU at the next present, or now if a thread waits for its work, or once it
    // has been open a while (loading screens present seldom): one submission a frame, not one a pump.
    // The waiting thread is let go when its work is seen done: the main thread waits for the fences (pump_wait)
    // a millisecond at most at a time, and goes on replaying meanwhile.
    if (waiting || steady_ns() - open_since_ >= kOpenNs) flush();
}

Replayer::CostScope::CostScope(Replayer& rep, Cost k) : r(rep), outer(kCostCount + 1) {
    if (!r.profile_ns_) return;
    r.charge(steady_ns());
    outer = r.cost_now_;
    r.cost_now_ = k;
    ++r.cost_n_[k];
}

Replayer::CostScope::~CostScope() {
    if (outer > kCostCount) return;
    r.charge(steady_ns());
    r.cost_now_ = outer;
}

void Replayer::charge(uint64_t now) {
    if (cost_now_ < kCostCount) cost_ns_[cost_now_] += now - cost_since_;
    cost_since_ = now;
}

void Replayer::log_profile() {
    if (cost_ns_[kCostCount] > profile_ns_) {
        static const char* const names[kCostCount] = {"uploads", "images", "programs", "pipelines", "bindings",
                                                      "guest copies"};
        uint64_t named = 0;
        std::string line;
        char buf[96];
        for (uint32_t k = 0; k < kCostCount; ++k) {
            named += cost_ns_[k];
            std::snprintf(buf, sizeof buf, ", %s %.2f (%u)", names[k], double(cost_ns_[k]) / 1e6, cost_n_[k]);
            line += buf;
        }
        qilin::host::note("render profile @%llu: replay %.2f ms%s, the rest %.2f",
                     static_cast<unsigned long long>(presents_seen_), double(cost_ns_[kCostCount]) / 1e6, line.c_str(),
                     double(cost_ns_[kCostCount] - std::min(named, cost_ns_[kCostCount])) / 1e6);
    }
    cost_ns_ = {};
    cost_n_ = {};
}

void Replayer::flush() {
    if (put_off_) draw_put_off();
    if (cur_ && has_unsubmitted_work()) submit_frame(open_work_);
}

// ---- images -----------------------------------------------------------------------------------------------------

GpuImage Replayer::make_image(VkFormat format, VkImageAspectFlags aspect, Dim dim, uint32_t width, uint32_t height,
                              uint32_t depth, uint32_t levels, uint32_t samples, bool want_attachment, bool open, ImageUse use) {
    const CostScope cost(*this, kCostImage);
    const bool transfer_only = use == ImageUse::TransferOnly;
    GpuImage img;
    img.open = open;
    img.format = format;
    img.aspect = aspect;
    img.width = std::max(width, 1u), img.height = std::max(height, 1u);
    const bool is3d = dim == Dim::D3;
    const bool is1d = dim == Dim::D1 || dim == Dim::D1Array;
    const bool arrayed = dim == Dim::D1Array || dim == Dim::D2Array || dim == Dim::Cube || dim == Dim::CubeArray ||
                         dim == Dim::D2MultisampleArray;
    img.depth = is3d ? std::max(depth, 1u) : 1;
    img.layers = arrayed ? std::max(depth, 1u) : 1;
    if (is1d) img.height = 1;
    img.samples = sample_bits(samples);
    const uint32_t max_levels = std::bit_width(std::max({img.width, img.height, img.depth}));
    img.levels = img.samples == VK_SAMPLE_COUNT_1_BIT ? std::clamp(levels, 1u, max_levels) : 1;

    const VkFormatFeatureFlags features = transfer_only ? 0 : optimal_features(gpu_, format);
    img.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) img.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    // Shaders may write any texture with a format that allows it (NVN's image flag isn't known here): the image is made
    // for that when one first does, as several GPUs don't compress what shaders may write.
    if (open && (features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && img.samples == VK_SAMPLE_COUNT_1_BIT)
        img.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    // A 3D texture is drawn into a slice at a time (NVN's view of one layer; the game's volumes, eight slices drawn
    // by one pass): a 2D view of a slice, which the image allows only when made 2D-array compatible.
    if (want_attachment) {
        const bool color = aspect & VK_IMAGE_ASPECT_COLOR_BIT;
        if (color && (features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
            img.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (color && tiles_ && gpu_.local_read && dim == Dim::D2 && img.samples == VK_SAMPLE_COUNT_1_BIT && (img.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
            img.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;  // (Replayer::reads_in_place)
        if (!color && !is3d && (features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            img.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    auto ici = vk<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ici.imageType = is3d ? VK_IMAGE_TYPE_3D : is1d ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    // NVN samples a 2D array as a cube through a texture view (the ambient cubes are arrays of six), so any square
    // array of six layers or more can be one.
    if (!transfer_only && (dim == Dim::Cube || dim == Dim::CubeArray || dim == Dim::D2Array) && img.width == img.height &&
        img.layers >= 6)
        ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (is3d && (img.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    // Texture views may read a colour texture in another format of its size. Which ones is said where it is only the sRGB
    // or plain form of its own: with any of them possible, AMD's, Intel's, Qualcomm's and Arm's GPUs leave it
    // uncompressed.
    const VkFormat formats[] = {format, transfer_only ? VK_FORMAT_UNDEFINED : srgb_twin(format)};
    auto list = vk<VkImageFormatListCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
    list.viewFormatCount = 2;
    list.pViewFormats = formats;
    if (!transfer_only && aspect == VK_IMAGE_ASPECT_COLOR_BIT && (open || formats[1])) ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (!open && formats[1]) ici.pNext = &list;
    ici.format = format;
    ici.extent = {img.width, img.height, img.depth};
    ici.mipLevels = img.levels;
    ici.arrayLayers = img.layers;
    ici.samples = img.samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // An image the device can't make with every flag and usage is made without them, dropped one at a time until it
    // can: the cube and slice views first (rarely used), then drawing into it, then shaders writing it.
    const VkImageCreateFlags optional_flags[] = {VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
                                                 VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT};
    const VkImageUsageFlags optional_usage[] = {VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                VK_IMAGE_USAGE_STORAGE_BIT};
    const auto supported = [&]() -> const VkImageFormatProperties* {
        const ImageLimitsKey key{format, ici.imageType, img.usage, ici.flags};
        const auto [entry, inserted] = image_limits_.try_emplace(key);
        if (inserted) {
            VkImageFormatProperties properties{};
            const VkResult result = vkGetPhysicalDeviceImageFormatProperties(gpu_.physical, format, ici.imageType,
                                                                              ici.tiling, img.usage, ici.flags,
                                                                              &properties);
            if (result == VK_SUCCESS) entry->second = properties;
            else if (result != VK_ERROR_FORMAT_NOT_SUPPORTED) check(result, "vkGetPhysicalDeviceImageFormatProperties");
        }
        if (!entry->second) return nullptr;
        const auto& limits = *entry->second;
        if (img.width > limits.maxExtent.width || img.height > limits.maxExtent.height ||
            img.depth > limits.maxExtent.depth || !(limits.sampleCounts & (img.samples | VK_SAMPLE_COUNT_1_BIT)))
            return nullptr;
        return &limits;
    };
    const VkImageFormatProperties* limits = supported();
    if (!limits && (img.usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) {
        img.usage &= ~VkImageUsageFlags(VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
        limits = supported();
    }
    for (const VkImageCreateFlags f : optional_flags) {
        if (!limits && (ici.flags & f)) {
            ici.flags &= ~f;
            limits = supported();
        }
    }
    for (const VkImageUsageFlags u : optional_usage) {
        if (!limits && (img.usage & u)) {
            img.usage &= ~u;
            if (!(img.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
                ici.flags &= ~VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
            limits = supported();
        }
    }
    if (!limits) return {};
    img.flags = ici.flags;
    img.type = ici.imageType;
    ici.usage = img.usage;
    if (!(limits->sampleCounts & img.samples)) ici.samples = img.samples = VK_SAMPLE_COUNT_1_BIT;
    img.layers = ici.arrayLayers = std::min(img.layers, limits->maxArrayLayers);
    img.levels = ici.mipLevels = std::min(img.levels, limits->maxMipLevels);
    with_room([&] { return vkCreateImage(gpu_.device, &ici, nullptr, &img.image); }, "vkCreateImage");

    try {
        // (With no room made after a while, in the computer's memory: slower, but the game goes on.)
        int tries = 0;
        with_room([&] { return memory_->bind_image(img.image, img.usage, img.memory, tries++ > 1); }, "vkAllocateMemory (an image)");
        if (!transfer_only) {
            auto vci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
            vci.image = img.image;
            vci.viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D : is1d ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
            vci.format = format;
            vci.subresourceRange = {aspect, 0, 1, 0, 1};
            with_room([&] { return vkCreateImageView(gpu_.device, &vci, nullptr, &img.view); }, "vkCreateImageView");
        }
    } catch (...) {
        destroy_image(img);  // the image has not been published to a texture or command buffer
        throw;
    }
    img.bytes = img.memory.size;
    img.heap = gpu_.memory.memoryTypes[img.memory.type].heapIndex;
    img.serial = ++image_serial_;
    return img;
}

VkImageView Replayer::image_view(const VkImageViewCreateInfo& info) {
    VkImageView view = VK_NULL_HANDLE;
    with_room([&] {
        const VkResult r = vkCreateImageView(gpu_.device, &info, nullptr, &view);
        if (r != VK_SUCCESS) view = VK_NULL_HANDLE;
        return qilin::host::out_of_memory(r) || r == VK_ERROR_DEVICE_LOST ? r : VK_SUCCESS;
    }, "vkCreateImageView");
    return view;
}

VkImageView Replayer::create_cached_view(GpuImage::Views& views, GpuImage::Views::const_iterator hint, uint64_t key,
                                        const VkImageViewCreateInfo& info, bool retry_refused) {
    // The cache owns a slot before Vulkan can return a live object.
    const auto entry = views.emplace_hint(hint, key, VK_NULL_HANDLE);
    try {
        entry->second = image_view(info);
    } catch (...) {
        views.erase(entry);
        throw;
    }
    const VkImageView view = entry->second;
    if (!view && retry_refused) views.erase(entry);
    return view;
}

void Replayer::copy_levels(GpuImage& from, GpuImage& to, uint32_t levels) {
    const uint32_t all_levels = uint32_t((uint64_t{1} << from.levels) - 1);
    levels &= all_levels;
    if (!levels) return;
    queue_barrier(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    queue_barrier(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true, levels == all_levels);
    flush_barriers();
    // A uint32_t image extent has at most 32 mip levels.
    std::array<VkImageCopy, std::numeric_limits<uint32_t>::digits> regions;
    uint32_t count = 0;
    for (uint32_t remaining = levels; remaining; remaining &= remaining - 1) {
        const auto l = static_cast<uint32_t>(std::countr_zero(remaining));
        VkImageCopy& r = regions[count++];
        r = {};
        r.srcSubresource = r.dstSubresource = {from.aspect, l, 0, from.layers};
        r.extent = {std::max(from.width >> l, 1u), std::max(from.height >> l, 1u), std::max(from.depth >> l, 1u)};
    }
    if (stats_on_) stats_[kCleanCopyMipsSkipped] += from.levels - count;
    vkCmdCopyImage(cur_->cmd, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions.data());
    to.changed_levels |= levels;
}

namespace {
// (One the game doesn't upload may be anything.)
bool drawable(const Texture& t) { return t.target || t.desc.render_target || t.desc.window || !t.desc.memory || !t.format.upload; }
}  // namespace

void Replayer::open_image(Texture& t) {
    GpuImage& old = t.gpu;
    t.open = true;  // (the next time it is made too)
    if (old && !old.open) remake_image(t, true);
}

void Replayer::remake_image(Texture& t, bool open) {
    GpuImage& old = t.gpu;
    if (pass_open_) end_pass();
    GpuImage img = make_image(old.format, old.aspect, t.desc.dim, old.width, old.height,
                              old.type == VK_IMAGE_TYPE_3D ? old.depth : old.layers, old.levels, uint32_t(old.samples),
                              drawable(t), open);
    if (!img || img.levels != old.levels || img.layers != old.layers || img.depth != old.depth || img.samples != old.samples) {
        retire(img);
        old.open |= open;  // (not asked again; the views it can't show are refused by the device)
        return;
    }
    if (old.layout != VK_IMAGE_LAYOUT_UNDEFINED) copy_levels(old, img, ~0u);
    retire(old);
    old = std::move(img);
}

void Replayer::destroy_image(GpuImage& img) {
    if (img.presented && img.image) display_.release_present_image(img.image);
    if (img.presented && img.view && g_view_retired) g_view_retired(img.view);
    if (img.shown_view) {
        if (g_view_retired) g_view_retired(img.shown_view);
        vkDestroyImageView(gpu_.device, img.shown_view, nullptr);
    }
    if (img.image && last_shown_.image == img.image) last_shown_ = {};
    for (auto& [key, v] : img.views) {
        set_cache_.forget(v, VK_OBJECT_TYPE_IMAGE_VIEW);
        vkDestroyImageView(gpu_.device, v, nullptr);
    }
    if (img.view) {
        // A local read can put the attachment's base view in a kept set.
        if (tiles_ && gpu_.local_read && (img.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
            set_cache_.forget(img.view, VK_OBJECT_TYPE_IMAGE_VIEW);
        vkDestroyImageView(gpu_.device, img.view, nullptr);
    }
    if (img.image) vkDestroyImage(gpu_.device, img.image, nullptr);
    memory_->free(img.memory);
    img = {};
}

// Destroyed once the GPU is done with the work recorded so far.
void Replayer::retire(GpuImage& img) {
    if (img) cur_->retired.push_back(std::move(img));
    img = {};
}

namespace {

struct Access {
    VkPipelineStageFlags2 stages;
    VkAccessFlags2 writes, all;
};
// Where an image in a layout of the renderer's is used, so that a barrier holds up only that: a pass's pixels don't
// wait for copies, nor the next pass's vertices for this one's pixels (what a phone's GPU, which does all of a pass's
// vertices first, is slowest at). GENERAL and a new image: anything.
Access access_of(VkImageLayout layout, VkImageAspectFlags aspect, bool vertex) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_ACCESS_2_TRANSFER_READ_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
        case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
            if (aspect & VK_IMAGE_ASPECT_COLOR_BIT)
                return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
            return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR:  // a colour target drawn into and read in place by turns
            return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT};
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: {
            VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            if (vertex) stages |= VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT;
            return {stages, 0, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        }
        case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:  // a depth target tested against and read by shaders at once
            return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT,
                    0, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        default:
            return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    }
}

}  // namespace

// Every level and layer to `to`, after all earlier use of the image (and before all later) on the queue.
void Replayer::queue_barrier(GpuImage& img, VkImageLayout to, bool vertex, bool discard) {
    if (img.held.aspects) [[unlikely]] {
        if (discard) img.held.aspects = 0;
        else clear_held(img);
    }
    // (Read by pixels first and by vertices some draws later, every frame: the second barrier would split a pass.)
    if (to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) vertex = img.vertex_read |= vertex;
    const Access next = access_of(to, img.aspect, vertex);
    // Whole-image transitions keep their index even in a batch with mip transitions.
    // A partial transition for this image has to finish before a whole-image one.
    if (img.barrier_batch == barrier_batch_) {
        if (img.barrier_mips) {
            if (stats_on_) ++stats_[kIndexedMipBarriers];
        } else {
            if (stats_on_ && partial_barrier_groups_) stats_[kMixedBarrierEntriesSkipped] += uint64_t(img.barrier_index) + 1;
            auto& queued = barriers_[img.barrier_index];
            if (queued.newLayout == to) {
                queued.dstStageMask |= next.stages, queued.dstAccessMask |= next.all;
                img.vertex_reads |= to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && vertex;
                if (stats_on_) ++stats_[kBarrierMerges];
                return;
            }
        }
        flush_barriers();
    } else if (stats_on_) {
        if (partial_barrier_groups_) stats_[kMixedBarrierEntriesSkipped] += barriers_.size() - partial_barrier_groups_;
        else stats_[kBarrierEntriesSkipped] += barriers_.size();
    }
    // A read widening to the vertex stages still needs to wait for the earlier write.
    const bool widen = img.layout == to && to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const Access from = access_of(widen ? VK_IMAGE_LAYOUT_GENERAL : img.layout, img.aspect, img.vertex_reads);
    auto b = vk<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
    b.srcStageMask = from.stages;
    b.srcAccessMask = from.writes;
    b.dstStageMask = next.stages;
    b.dstAccessMask = next.all;
    b.oldLayout = discard ? VK_IMAGE_LAYOUT_UNDEFINED : img.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    barriers_.push_back(b);
    img.barrier_index = static_cast<uint32_t>(barriers_.size() - 1);
    img.barrier_mips = 0;
    img.barrier_batch = barrier_batch_;
    img.layout = to;
    img.vertex_reads = to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && vertex;
}

void Replayer::flush_barriers() {
    if (barriers_.empty()) return;
    auto d = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    d.imageMemoryBarrierCount = uint32_t(barriers_.size());
    d.pImageMemoryBarriers = barriers_.data();
    vkCmdPipelineBarrier2(cur_->cmd, &d);
    barriers_.clear();
    partial_barrier_groups_ = 0;
    ++barrier_batch_;
}

void Replayer::barrier(GpuImage& img, VkImageLayout to, bool vertex) {
    queue_barrier(img, to, vertex);
    flush_barriers();
}

Texture* Replayer::use(TextureId id) {
    if (!id) return nullptr;
    const auto it = textures().find(id);
    return use(id, it == textures().end() ? nullptr : &it->second);
}

Texture* Replayer::use(TextureId id, Texture* known) {
    if (!known) {
        if (!id) return nullptr;
        static int unknown = 0;
        note(unknown, 10, "texture %llx used but never created", static_cast<unsigned long long>(id));
        return nullptr;
    }
    if (id == lent_) [[unlikely]] give_back();
    Texture& t = *known;
    if (t.image_unsupported) return nullptr;
    t.used = recorded_;
    if (!t.gpu) {
        const TextureDesc& d = t.desc;
        if (d.dim == Dim::Buffer) {
            static int buffers = 0;
            note(buffers, 5, "buffer texture %llx: not replayed", static_cast<unsigned long long>(id));
            return nullptr;
        }
        VkFormat format = t.format.vk;
        if (t.ahead) {
            --targets_ahead_, ++targets_taken_;
            if (t.open) destroy_image(t.ahead);  // (made for less than it is needed for now; no command knows it yet)
            t.gpu = std::exchange(t.ahead, {});
        }
        if (!t.gpu) t.gpu = image_of(t, format);
        if (!t.gpu && (format = fallback_format(t.format.vk)) != VK_FORMAT_UNDEFINED) t.gpu = image_of(t, format);
        t.uploadable = t.gpu && format == t.format.vk && t.format.upload &&
                       t.gpu.samples == VK_SAMPLE_COUNT_1_BIT && (t.gpu.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        if (!t.gpu) {
            static int failed = 0;
            note(failed, 10, "texture %llx: the device has no image of NVN format 0x%x (%ux%u): RGBA8 instead",
                 static_cast<unsigned long long>(id), d.nvn_format, d.width, d.height);
            t.gpu = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, d.dim, d.width, d.height, d.depth,
                               d.levels, 1, true);
            if (!t.gpu) {
                t.image_unsupported = true;
                return nullptr;
            }
        }
        if (!restore_recovery_image(t) && (!t.dirty || !t.uploadable)) zero_image(t);
    }
    if (t.dirty) upload(id, t);
    return &t;
}

Texture* Replayer::use_target(TextureId id) {
    const auto it = id ? textures().find(id) : textures().end();
    return use_target(id, it != textures().end() ? &it->second : nullptr);
}

Texture* Replayer::use_target(TextureId id, Texture* known) {
    if (known && !drawable(*known)) {
        Texture& t = *known;
        t.target = true;
        const VkFormatFeatureFlags features = t.gpu ? optimal_features(gpu_, t.gpu.format) : 0;
        if (features & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) remake_image(t, t.gpu.open);
    }
    if (stats_on_ && id) ++stats_[kTextureLookupsReused];
    return use(id, known);
}

// A new image holds whatever its memory held before (another image's texels: images share MemoryPool blocks), so
// a target the game reads before drawing all of it (one an effect accumulates into, say) would read that, and
// differ from run to run. Zeros instead, as fresh guest memory reads. Images with guest texels get theirs by an
// upload. A transfer clear works for sampled-only formats too, except native compressed images.
void Replayer::zero_image(Texture& t) {
    GpuImage& img = t.gpu;
    const bool compressed = img.format == t.format.vk && !t.format.decode &&
                            (t.format.block_width > 1 || t.format.block_height > 1);
    if (compressed || !(img.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !(optimal_features(gpu_, img.format) & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) return;
    outside_pass();
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageSubresourceRange range{img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    img.changed_levels = ~0u;
    clear_image_ranges(img, {&range, 1});
}

void Replayer::clear_image_ranges(GpuImage& img, std::span<const VkImageSubresourceRange> ranges) {
    const uint32_t count = uint32_t(ranges.size());
    if (img.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        const VkClearColorValue zero{};
        vkCmdClearColorImage(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, count, ranges.data());
    } else {
        const VkClearDepthStencilValue zero{0.0f, 0};
        vkCmdClearDepthStencilImage(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, count, ranges.data());
    }
}

GpuImage Replayer::image_of(const Texture& t, VkFormat format) {
    const TextureDesc& d = t.desc;
    // (Compressed formats aren't drawn into, and have more views in other formats.)
    const bool open = t.open || t.format.block_width > 1 || t.format.block_height > 1;
    return make_image(format, t.format.aspect, d.dim, d.width, d.height, d.depth, d.levels, d.samples, drawable(t), open);
}

// One a pump, and only where nothing waits: the queue is empty, or the next picture's time is some way off.
void Replayer::make_targets() {
    if (held_present_) {
        if (held_present_->flip < steady_ns() + 3'000'000) return;
    } else {
        Inbox& in = inbox();
        const std::lock_guard lock(in.mutex);
        if (in.pending_work()) return;
    }
    if (over_budget()) return targets_to_make_.clear();
    const TextureId id = targets_to_make_.back();
    targets_to_make_.pop_back();
    const auto it = textures().find(id);
    if (it == textures().end()) return;
    Texture& t = it->second;
    if (t.gpu || t.ahead || t.open || t.image_unsupported || t.desc.dim == Dim::Buffer) return;
    t.ahead = image_of(t, t.format.vk);
    if (t.ahead) ++targets_ahead_, ++targets_made_, arrived_at_ = presents_seen_;
}

void Replayer::drop_targets() {
    targets_to_make_.clear();
    for (auto& [id, t] : textures())
        if (t.ahead) destroy_image(t.ahead);
    targets_ahead_ = 0;
}

// A texture's texels are on their way to the card, or never will be: no memory needs to be ready for them.
void Replayer::arrived(Texture& t) {
    if (t.arriving) arriving_ -= std::min(arriving_, std::exchange(t.arriving, 0));
}

void Replayer::ask_ahead() {
    if (arriving_ == arriving_told_) return;
    // (While they are drawn there is nothing to ask for: what is ready is being taken.)
    if (MemoryAhead::chunks_for(arriving_, kChunk) > MemoryAhead::chunks_for(arriving_told_, kChunk)) memory_ahead_->want(arriving_, !over_budget());
    arriving_told_ = arriving_;
    arrived_at_ = presents_seen_;
}

void Replayer::upload(TextureId id, Texture& t) {
    const CostScope cost(*this, kCostUpload);
    t.dirty = false;
    arrived(t);
    if (!t.uploadable) return;
    ++stats_[kUploads];
    LinearData& data = upload_data_;
    // Staged in the frame's upload memory (no buffer and allocation of its own), at an offset that is a multiple of
    // every texel and block size (1 to 16 bytes, 3, 6 and 12 included) and of 4, as copies need: laid out right there,
    // or copied there once it is decoded.
    Slice staging{};
    const bool decode = t.format.decode != 0;
    const auto before = decode ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool ahead = decode && texture_ahead().take(id, t.desc, data);
    const auto place = [&](size_t bytes) -> uint8_t* {
        bool host_cached = false;
        staging = upload_memory(bytes, 192, decode ? &host_cached : nullptr);
        // Decoders scatter stores across each block's rows. Keep those writes in
        // cached memory and bulk-copy if the upload allocation is write-combined.
        return !decode || host_cached ? staging.data : nullptr;
    };
    if (!ahead && !linear_data(t.desc, t.format, data, place)) {
        static int short_storage = 0;
        note(short_storage, 10, "texture of NVN format 0x%x (%ux%u): its storage is missing or too small",
             t.desc.nvn_format, t.desc.width, t.desc.height);
        if (t.gpu.layout == VK_IMAGE_LAYOUT_UNDEFINED) zero_image(t);  // (not what its memory held before)
        return;
    }
    if (decode) decode_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
    std::erase_if(data.regions, [&](const VkBufferImageCopy& r) {
        return r.imageSubresource.mipLevel >= t.gpu.levels || r.imageSubresource.layerCount > t.gpu.layers;
    });
    if (data.regions.empty()) return;
    if (!data.bytes.empty()) {
        if (!staging.data) staging = upload_memory(data.bytes.size(), 192);
        std::memcpy(staging.data, data.bytes.data(), data.bytes.size());
    }
    for (VkBufferImageCopy& r : data.regions) {
        r.bufferOffset += staging.offset;
        t.gpu.changed_levels |= 1u << r.imageSubresource.mipLevel;
    }
    barrier(t.gpu, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cur_->cmd, staging.buffer, t.gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<uint32_t>(data.regions.size()), data.regions.data());
    // (Memory of this size comes from the system page by page: kept for the next texture, a huge one's not.)
    if (data.bytes.capacity() > (size_t{16} << 20) || data.scratch.capacity() > (size_t{16} << 20)) data = {};
}

// ---- replay -----------------------------------------------------------------------------------------------------

void Replayer::run(const Work& w, uint64_t ticket) {
    if (!cur_) begin_frame();
    if (put_off_ && !std::holds_alternative<PresentWork>(w)) draw_put_off();
    if (recorder_) recorder_->before(*this, w);
    std::visit(Overloaded{
                   [&](const CreateWork& c) {
                       auto [entry, inserted] = textures().try_emplace(c.id);
                       Texture& t = entry->second;
                       if (!inserted) forget_read_hints(c.id);
                       ++textures_epoch_;
                       if (c.id == lent_) lent_ = 0;
                       if (t.gpu) {  // the guest made a new texture at the same address without destroying the old
                           if (in_pass(c.id)) end_pass();  // (the GPU is done with the image before it goes)
                           retire(t.gpu);
                       }
                       arrived(t);
                       if (t.ahead) --targets_ahead_, destroy_image(t.ahead);
                       const size_t held_clear_slot = t.held_clear_slot;
                       t = {};
                       t.held_clear_slot = held_clear_slot;  // the queue still points at this map node
                       t.made = textures_epoch_;
                       t.desc = c.desc;
                       t.format = host_format(c.desc.nvn_format);
                       // Render targets start without guest data; others have theirs in memory already.
                       t.dirty = c.desc.memory && !c.desc.render_target && !c.desc.window;
                       // (One of more than half a chunk gets a buffer of its own: a chunk made ahead, or one its size.)
                       if (t.dirty && c.desc.storage_size <= kChunk)
                           arriving_ += t.arriving = c.desc.storage_size > kChunk / 2 ? kChunk : c.desc.storage_size;
                       if (c.desc.render_target && !c.desc.window) targets_to_make_.push_back(c.id);
                   },
                   [&](const DestroyWork& d) {
                       auto it = textures().find(d.id);
                       if (it == textures().end()) return;
                       arrived(it->second);
                       if (it->second.ahead) --targets_ahead_, destroy_image(it->second.ahead);
                       if (it->second.gpu) {
                           if (in_pass(d.id)) end_pass();
                           retire(it->second.gpu);
                       }
                       ++textures_epoch_;
                       if (d.id == lent_) lent_ = 0;
                       forget_read_hints(d.id);
                       if (const size_t slot = it->second.held_clear_slot) held_[slot - 1] = nullptr;
                       textures().erase(it);
                       if (auto f = feedback_copies_.find(d.id); f != feedback_copies_.end()) {
                           retire(f->second.gpu);
                           feedback_copies_.erase(f);
                       }
                   },
                   [&](const WrittenWork& wr) {
                       // A flush over memory the GPU drew into isn't new texels (pools flushed whole): the
                       // image keeps what was drawn rather than the guest's stale copy.
                       auto it = textures().find(wr.id);
                       if (it == textures().end()) return;
                       if (it->second.drawn) return void(++stats_[kGuestWritesIgnored]);
                       it->second.dirty = true;
                   },
                   [&](const SubmitWork& s) {
                       ahead_ = {&s, 0, 0, false};
                       for (size_t l = 0; l < s.stretches.size(); ++l) {
                           const auto& commands = s.stretches[l];
                           ahead_.stretch = l;
                           for (size_t k = 0; k < commands.size(); ++k) {
                               // The most frequent by far (seven a draw), without the ways to the others.
                               if (const auto* b = std::get_if<BindUniformBuffer>(&commands[k])) {
                                   bind_uniform(*b);
                                   continue;
                               }
                               ahead_.command = k;
                               state(commands[k]);
                           }
                       }
                       ahead_ = {};
                   },
                   [&](const ProgramWork& p) {
                       auto it = programs_.find(p.id);
                       // Only reuse a working program. An explicit replacement is also a chance to retry a failed build.
                       if (!p.stages.empty() && it != programs_.end() && it->second.valid &&
                           std::ranges::equal(it->second.stages, p.stages, [](const ShaderStage& a, const ShaderStage& b) {
                               return a.info == b.info && a.code == b.code;
                           })) {
                           if (stats_on_) ++stats_[kRepeatedShaderSets];
                           return;
                       }
                       if (p.id == last_program_id_) last_program_ = nullptr;
                       if (it != programs_.end()) {
                           cur_->retired_programs.push_back(std::move(it->second));
                           programs_.erase(it);
                       }
                       if (p.stages.empty()) return;  // destroyed
                       Program& prog = programs_[p.id];
                       prog.set_stages(p.stages);
                       prog.generation = ++program_generation_;
                       store_->announce(prog.stages);  // its recorded pipelines built ahead (pipeline_store.hpp)
                   },
                   [&](const DestroyProgramWork& d) { run(ProgramWork{d.id, {}}, ticket); },
                   [&](const TextureEntryWork& e) {
                       if (e.pool == draw_.texture_pool) texture_binding_program_ = 0;
                       auto& pool = texture_pools_[e.pool];
                       if (e.index >= pool.size()) pool.resize(e.index + 1);
                       pool[e.index] = {e.texture, e.view};
                       selected_texture_pool_.registered(e.pool, pool);
                   },
                   [&](const SamplerEntryWork& e) {
                       if (e.pool == draw_.sampler_pool) texture_binding_program_ = 0;
                       auto& pool = sampler_pools_[e.pool];
                       if (e.index >= pool.size()) pool.resize(e.index + 1);
                       pool[e.index] = {e.sampler};
                       selected_sampler_pool_.registered(e.pool, pool);
                   },
                   [&](const PresentWork& p) {
                       const bool has_image = present(p.id, ticket, p.flip, p.crop, pump_may_hold_);
                       if (held_present_) held_present_->game = p.game;  // (counted once it is shown)
                       else present_replayed(ticket, has_image);
                   },
               },
               w);
    if (recorder_) recorder_->after(*this, w);
}

void Replayer::present_replayed(uint64_t ticket, bool has_image) {
    Inbox& in = inbox();
    {
        std::lock_guard lock(in.mutex);
        in.complete_present(ticket, has_image);
    }
    in.done.notify_all();
}

void Replayer::reads_guest(const void* memory, uint64_t size) { recorder_->reads(memory, size); }

void Replayer::set_scene_depth(TextureId depth) {
    if (!fsr3_.enabled()) return;
    if (!camera_motion_checked_) init_camera_motion();
    if (!camera_motion_pipeline_) return;
    if (!fsr3_initialized_) {
        qilin::host::fsr3_upscale_init({gpu_.physical, gpu_.device, store_->cache(), gpu_.fsr3_storage_images});
        fsr3_initialized_ = true;
        std::string why;
        fsr3_ready_ = qilin::host::fsr3_upscale_available(&why);
        if (fsr3_ready_ && !(optimal_features(gpu_, VK_FORMAT_R16G16B16A16_SFLOAT) & VK_FORMAT_FEATURE_BLIT_SRC_BIT))
            fsr3_ready_ = false, why = "half-float images can't be copied scaled";
        if (!fsr3_ready_) qilin::host::note("FSR 3 can't be used on this graphics card (%s): the picture is drawn without it", why.c_str());
    }
    if (!fsr3_ready_ || presents_seen_ < fsr3_rest_until_) return;
    jittered_depth_ = depth;
    const int phases = int(8 * fsr3_.ratio * fsr3_.ratio);
    qilin::host::fsr3_upscale_jitter(int32_t(presents_seen_ % 4096), phases, &jitter_x_, &jitter_y_);
}

void Replayer::capture_scene(const SceneCapture& scene) {
    if (!fsr3_.trace && (!fsr3_.enabled() || scene.view != 0)) return;
    const auto color = textures().find(scene.color);
    const auto depth = textures().find(scene.depth);
    if (color == textures().end() || depth == textures().end()) return;
    const GpuImage& c = color->second.gpu;
    const GpuImage& d = depth->second.gpu;
    if (!c || !d || c.samples != VK_SAMPLE_COUNT_1_BIT ||
        d.samples != VK_SAMPLE_COUNT_1_BIT || !(d.aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    const bool minus_w = inbox().depth_mode.load(std::memory_order_relaxed) == 0;
    const uint64_t frame = presents_seen_ + 1;
    std::optional<Reprojection> motion;
    if (!captured_views_[scene.view].observe(scene, frame, d.width, d.height, minus_w, motion)) return;
    const bool reset = !motion || fsr3_frame_ + 1 != frame;

    // Restrict the work to the main view. Other views need their own motion image and history.
    const bool have_motion = scene.view == 0 &&
                             record_camera_motion(depth->second, motion ? motion->data() : nullptr);
    if (have_motion && fsr3_ready_ && scene.depth == jittered_depth_) {
        apply_fsr3(scene, color->second, depth->second, reset);
        jittered_depth_ = 0;
    }
    if (have_motion && fsr3_.trace && !(presents_seen_ % 120) && !cur_->camera_motion_probe &&
        (d.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && (camera_motion_.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
        (d.format == VK_FORMAT_D32_SFLOAT || d.format == VK_FORMAT_D32_SFLOAT_S8_UINT)) {
        barrier(camera_motion_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        cur_->camera_motion_probe = host_buffer(8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        cur_->camera_motion_frame = frame;
        cur_->camera_motion_x = float(d.width / 2) + 0.5f;
        cur_->camera_motion_y = float(d.height / 2) + 0.5f;
        cur_->camera_motion_has_history = motion.has_value();
        if (motion) cur_->camera_motion_transform = *motion;
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {int32_t(d.width / 2), int32_t(d.height / 2), 0};
        region.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(cur_->cmd, camera_motion_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               cur_->camera_motion_probe.buffer, 1, &region);
        barrier(camera_motion_, VK_IMAGE_LAYOUT_GENERAL);

        GpuImage& depth_image = depth->second.gpu;
        const VkImageLayout saved = depth_image.layout;
        barrier(depth_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        region.bufferOffset = 4;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCmdCopyImageToBuffer(cur_->cmd, depth_image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               cur_->camera_motion_probe.buffer, 1, &region);
        barrier(depth_image, saved);
    }

    if (fsr3_.trace && !(presents_seen_ % 120)) {
        qilin::host::note("fsr3: frame %llu view %u scene %llx %ux%u vk %d, depth %llx vk %d, near %g far %g fov %g,"
                     " clip %s, camera history %s",
                     static_cast<unsigned long long>(frame), scene.view, static_cast<unsigned long long>(scene.color),
                     c.width, c.height, int(c.format), static_cast<unsigned long long>(scene.depth), int(d.format),
                     scene.near_plane, scene.far_plane, scene.fov_y, minus_w ? "-1..1" : "0..1",
                     motion ? "paired" : "reset");

    }
}

void Replayer::apply_fsr3(const SceneCapture& scene, Texture& color, Texture& depth, bool reset) {
    GpuImage& src = color.gpu;
    GpuImage& z = depth.gpu;
    if (!(optimal_features(gpu_, src.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
        !(std::isfinite(scene.near_plane) && std::isfinite(scene.far_plane) && std::isfinite(scene.fov_y)) ||
        scene.near_plane <= 0 || scene.far_plane <= scene.near_plane || scene.fov_y <= 0) return;
    const uint32_t w = std::max(src.width, scene.output_width), h = std::max(src.height, scene.output_height);
    const uint32_t limit = gpu_.properties.limits.maxImageDimension2D;
    if (w > limit || h > limit) return;
    const uint64_t now = steady_ns();
    const auto pace = pacing::step_config();
    const auto timing = scene_frame_timing(now, fsr3_last_ns_, pace.grid.hz(), pace.fixed_time);
    reset = reset || timing.reset;
    const VkImageView depth_view = sample_view(depth, {}, nx::gpu::kSampler2D, false);
    if (!depth_view) return;
    const bool resize = src.width != w || src.height != h;
    if (resize && (!fsr3_composite_ || fsr3_composite_.width != w || fsr3_composite_.height != h ||
                   fsr3_composite_.format != src.format)) {
        retire(fsr3_composite_);
        fsr3_composite_ = make_image(src.format, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, w, h, 1, 1, 1, true);
    }
    if (resize && !(fsr3_composite_.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return;
    if (!fsr3_output_ || fsr3_output_.width != w || fsr3_output_.height != h) {
        retire(fsr3_output_);
        fsr3_output_ = make_image(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2,
                                  w, h, 1, 1, 1, false);
    }
    if (!(fsr3_output_.usage & VK_IMAGE_USAGE_STORAGE_BIT)) return;
    const VkImageLayout color_layout = src.layout, depth_layout = z.layout;
    VkImageView color_view = VK_NULL_HANDLE;
    if (src.width == z.width && src.height == z.height) {
        color_view = sample_view(color, {}, nx::gpu::kSampler2D, false);
        if (!color_view) return;
        barrier(src, VK_IMAGE_LAYOUT_GENERAL);
    } else {
        if (!(optimal_features(gpu_, src.format) & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return;
        if (!fsr3_input_ || fsr3_input_.width != z.width || fsr3_input_.height != z.height ||
            fsr3_input_.format != src.format) {
            retire(fsr3_input_);
            fsr3_input_ = make_image(src.format, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, z.width, z.height, 1, 1, 1, false);
        }
        if (!(fsr3_input_.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return;
        queue_barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false);
        barrier(fsr3_input_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(src.width), int32_t(src.height), 1};
        blit.dstOffsets[1] = {int32_t(z.width), int32_t(z.height), 1};
        vkCmdBlitImage(cur_->cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fsr3_input_.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        barrier(fsr3_input_, VK_IMAGE_LAYOUT_GENERAL);
        color_view = fsr3_input_.view;
    }
    refine_scene_motion(src.width == z.width && src.height == z.height ? src : fsr3_input_, color_view, reset);
    queue_barrier(z, VK_IMAGE_LAYOUT_GENERAL, false);
    queue_barrier(fsr3_output_, VK_IMAGE_LAYOUT_GENERAL, false);
    flush_barriers();  // (refine_scene_motion's with them)
    const qilin::host::Fsr3UpscaleInput input{color_view, depth_view, camera_motion_.view, fsr3_output_.view,
                                             z.width, z.height, w, h, jitter_x_, jitter_y_,
                                             timing.milliseconds, scene.near_plane, scene.far_plane, scene.fov_y, reset, true};
    // The backend records its own compute pipeline binds into this command buffer.
    cur_->compute_pipeline = VK_NULL_HANDLE;
    cur_->compute_descriptors.layout = VK_NULL_HANDLE;
    if (qilin::host::fsr3_upscale_record(cur_->cmd, input)) {
        queue_barrier(fsr3_output_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false);
        GpuImage& dst = resize ? fsr3_composite_ : src;
        barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
        vkCmdBlitImage(cur_->cmd, fsr3_output_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        dst.changed_levels |= 1u;
        fsr3_last_ns_ = now;
        fsr3_frame_ = presents_seen_ + 1;
        fsr3_scene_ = scene;
        fsr3_dx_ = jitter_x_;
        fsr3_dy_ = jitter_y_;
        fsr3_dt_ms_ = timing.milliseconds;
        fsr3_reset_ = reset;
        if (fsr3_.trace && !(presents_seen_ % 120)) {
            if (z.width == w && z.height == h)
                qilin::host::note("fsr3: applied temporal AA at %ux%u", w, h);
            else
                qilin::host::note("fsr3: applied temporal upscaling %ux%u -> %ux%u", z.width, z.height, w, h);
        }
        if (resize) {
            queue_barrier(src, color_layout, false);
            fsr3_original_ = std::exchange(src, std::exchange(fsr3_composite_, {}));
            fsr3_redirect_ = scene.color;
        }
    } else {
        fsr3_rest_until_ = presents_seen_ + kFsr3Rest;
        qilin::host::note("FSR 3 couldn't get what it needs of the graphics card's memory: the picture is drawn without it for a while");
    }
    queue_barrier(src, color_layout, false);
    barrier(z, depth_layout);
}

// (Leaves barriers queued: apply_fsr3's next go with them.)
void Replayer::refine_scene_motion(GpuImage& color, VkImageView color_view, bool reset) {
    if (!(optimal_features(gpu_, color.format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return;
    if (!object_motion_checked_ && !init_object_motion()) {
        qilin::host::note("fsr3: object motion shader unavailable, using camera motion");
        return;
    }
    if (!object_motion_pipeline_) return;

    GpuImage& previous = previous_scene_color_;
    if (!previous || previous.width != color.width || previous.height != color.height || previous.format != color.format) {
        retire(previous);
        previous = make_image(color.format, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, color.width, color.height, 1, 1, 1, false);
        reset = true;
    }
    if (!(previous.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return;
    const VkCommandBuffer cmd = cur_->cmd;
    if (!reset) {
        SamplerDesc linear;
        linear.min_filter = linear.mag_filter = 1;
        linear.wrap_s = linear.wrap_t = linear.wrap_r = 7;
        const VkDescriptorImageInfo images[] = {
            {sampler(SamplerDesc{}), color_view, VK_IMAGE_LAYOUT_GENERAL},
            {sampler(linear), previous.view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, camera_motion_.view, VK_IMAGE_LAYOUT_GENERAL},
        };
        const VkDescriptorSet set = allocate_set(object_motion_set_);
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i] = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(gpu_.device, uint32_t(std::size(writes)), writes, 0, nullptr);
        const float jitter[] = {fsr3_dx_ - jitter_x_, fsr3_dy_ - jitter_y_};
        bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, object_motion_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, object_motion_layout_, 0, 1, &set, 0, nullptr);
        cur_->compute_descriptors.layout = VK_NULL_HANDLE;
        vkCmdPushConstants(cmd, object_motion_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof jitter, jitter);
        vkCmdDispatch(cmd, (color.width + 7) / 8, (color.height + 7) / 8, 1);
        queue_barrier(camera_motion_, VK_IMAGE_LAYOUT_GENERAL, false);
        if (fsr3_.trace && !(presents_seen_ % 120))
            qilin::host::note("fsr3: refined motion from consecutive scene images at %ux%u", color.width, color.height);
    }
    queue_barrier(color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false);
    barrier(previous, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {color.width, color.height, 1};
    vkCmdCopyImage(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, previous.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    queue_barrier(color, VK_IMAGE_LAYOUT_GENERAL, false);
    queue_barrier(previous, VK_IMAGE_LAYOUT_GENERAL, false);
}

void Replayer::restore_fsr3_target() {
    if (!fsr3_redirect_) return;
    if (cur_) clear_all_held();
    const auto target = textures().find(std::exchange(fsr3_redirect_, 0));
    if (target == textures().end()) {
        retire(fsr3_original_);
        return;
    }
    fsr3_composite_ = std::exchange(target->second.gpu, std::exchange(fsr3_original_, {}));
}

bool Replayer::generate_fsr3_frame(GpuImage& with_hud, const PresentFrame& source) {
    using namespace qilin::host;
    if (!fsr3_.generation || fsr3_frame_ != presents_seen_ || source.format != VK_FORMAT_R8G8B8A8_UNORM) return false;
    const auto found = textures().find(fsr3_scene_.depth);
    if (found == textures().end()) return false;
    Texture& depth = found->second;
    const VkImageView depth_view = sample_view(depth, {}, nx::gpu::kSampler2D, false);
    if (!depth_view) return false;
    if (!fsr3_fg_checked_) {
        fsr3_fg_checked_ = true;
        std::string why;
        if (!fsr3_fg_init(gpu_.physical, gpu_.device, store_->cache(), uint32_t(frames_.size()), &why))
            qilin::host::note("fsr3: frame generation unavailable: %s", why.c_str());
    }
    if (!fsr3_fg_supported() || presents_seen_ < fsr3_fg_rest_until_) return false;

    constexpr VkFormat srgb = VK_FORMAT_R8G8B8A8_SRGB;
    constexpr VkFormat encoded = VK_FORMAT_R8G8B8A8_UNORM;
    const uint32_t w = with_hud.width, h = with_hud.height;
    if (!fsr3_hudless_ || fsr3_hudless_.width != w || fsr3_hudless_.height != h) {
        retire(fsr3_hudless_);
        retire(fsr3_generated_);
        fsr3_hudless_ = make_image(srgb, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, w, h, 1, 1, 1, false);
        fsr3_generated_ = make_image(encoded, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, w, h, 1, 1, 1, false);
        // Shown (through the present filter, which keeps a descriptor set per view): its view said retired with it,
        // as the shown images' are, or the filter sampled a destroyed view after a resize.
        fsr3_generated_.presented = true;
        fsr3_last_generated_ = 0;
    }
    if (!(fsr3_hudless_.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(fsr3_generated_.usage & VK_IMAGE_USAGE_STORAGE_BIT))
        return false;
    // The scene was linear before the window pass. Encode it like that pass and sample its stored bytes,
    // because the other input (the window image) already contains sRGB-encoded colour.
    VkImageView& hudless_view = fsr3_hudless_.views[0];
    if (!hudless_view) {
        auto info = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        info.image = fsr3_hudless_.image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = encoded;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(gpu_.device, &info, nullptr, &hudless_view) != VK_SUCCESS) return false;
    }

    const bool reset = fsr3_reset_ || fsr3_last_generated_ + 1 != presents_seen_;
    const Fsr3FgInput in{fsr3_hudless_.image, with_hud.image, fsr3_generated_.image,
                         hudless_view, source.view, fsr3_generated_.view, encoded, w, h, depth_view, camera_motion_.view,
                         depth.gpu.width, depth.gpu.height, fsr3_dx_, fsr3_dy_, fsr3_scene_.near_plane,
                         fsr3_scene_.far_plane, fsr3_scene_.fov_y, fsr3_dt_ms_, reset, presents_seen_,
                         uint32_t(cur_ - frames_.data())};
    if (fsr3_fg_needs_images(in)) wait_all();
    barrier(fsr3_output_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(fsr3_hudless_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(fsr3_output_.width), int32_t(fsr3_output_.height), 1};
    blit.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
    vkCmdBlitImage(cur_->cmd, fsr3_output_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fsr3_hudless_.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

    const VkImageLayout old_depth = depth.gpu.layout;
    barrier(depth.gpu, VK_IMAGE_LAYOUT_GENERAL);
    barrier(fsr3_hudless_, VK_IMAGE_LAYOUT_GENERAL);
    barrier(with_hud, VK_IMAGE_LAYOUT_GENERAL);
    barrier(fsr3_generated_, VK_IMAGE_LAYOUT_GENERAL);
    const bool generated = fsr3_fg_record(cur_->cmd, in);
    barrier(depth.gpu, old_depth);
    barrier(with_hud, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(fsr3_generated_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (generated) {
        fsr3_last_generated_ = presents_seen_;
        if (fsr3_.trace && presents_seen_ % 120 == 1)
            qilin::host::note("fsr3: frame generation recorded at %ux%u (%s)", w, h, reset ? "reset" : "interpolated");
    }
    if (!generated) {
        fsr3_fg_rest_until_ = presents_seen_ + kFsr3Rest;
        qilin::host::note("frame generation couldn't get what it needs of the graphics card's memory: no frames between for a while");
    }
    return generated && !reset;
}

bool Replayer::record_camera_motion(Texture& depth, const float* reprojection) {
    if (!camera_motion_checked_ && !init_camera_motion()) {
        qilin::host::note("fsr3: camera motion compute unavailable on this device");
        return false;
    }
    if (!camera_motion_pipeline_) return false;
    const VkImageView depth_view = sample_view(depth, {}, nx::gpu::kSampler2D, false);
    if (!depth_view || depth.gpu.layout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
    GpuImage& source = depth.gpu;
    end_pass();
    if (!camera_motion_ || camera_motion_.width != source.width || camera_motion_.height != source.height) {
        retire(camera_motion_);
        camera_motion_ = make_image(VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2,
                                    source.width, source.height, 1, 1, 1, true);
    }
    if (!(camera_motion_.usage & VK_IMAGE_USAGE_STORAGE_BIT)) return false;

    const VkImageLayout old_depth = source.layout;
    queue_barrier(source, VK_IMAGE_LAYOUT_GENERAL, false);
    barrier(camera_motion_, VK_IMAGE_LAYOUT_GENERAL);
    const VkDescriptorSet set = allocate_set(camera_motion_set_);
    const VkDescriptorImageInfo images[] = {
        {sampler(SamplerDesc{}), depth_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, camera_motion_.view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i] = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(gpu_.device, uint32_t(std::size(writes)), writes, 0, nullptr);
    struct Push {
        float rows[16];
        uint32_t valid;
        float unused;
        float jitter[2];
    } push{};
    static_assert(sizeof(Push) == 80);
    if (fsr3_ready_ && jittered_depth_) {
        push.jitter[0] = jitter_x_;
        push.jitter[1] = jitter_y_;
    }
    if (reprojection) {
        std::memcpy(push.rows, reprojection, sizeof push.rows);
        push.valid = 1;
    }
    const VkCommandBuffer cmd = cur_->cmd;
    bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, camera_motion_pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, camera_motion_layout_, 0, 1, &set, 0, nullptr);
    cur_->compute_descriptors.layout = VK_NULL_HANDLE;
    vkCmdPushConstants(cmd, camera_motion_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(cmd, (source.width + 7) / 8, (source.height + 7) / 8, 1);
    queue_barrier(camera_motion_, VK_IMAGE_LAYOUT_GENERAL, false);
    barrier(source, old_depth);
    return true;
}

namespace {
bool target_subresource_exists(const GpuImage& img, TargetView where) {
    if (where.level >= img.levels) return false;
    const uint32_t layers = img.type == VK_IMAGE_TYPE_3D ? std::max(img.depth >> where.level, 1u) : img.layers;
    return where.layer < layers;
}
}  // namespace

Replayer::TargetExtent Replayer::target_view(Texture& texture, TargetView where) {
    GpuImage& img = texture.gpu;
    const uint32_t base_nvn = texture.desc.nvn_format;
    if (img.type != VK_IMAGE_TYPE_3D && !where.level && !where.layer &&
        (!where.nvn_format || where.nvn_format == base_nvn)) {
        if (stats_on_) ++stats_[kBaseTargetViews];
        return {img.view, img.width, img.height, img.format, base_nvn};
    }
    if (!target_subresource_exists(img, where)) return {};

    const uint32_t width = std::max(img.width >> where.level, 1u);
    const uint32_t height = std::max(img.height >> where.level, 1u);
    // AGL can draw through an sRGB view of an RGBA8 target. The attachment format controls conversion and blending.
    if (where.nvn_format && where.nvn_format != base_nvn && img.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        img.format == texture.format.vk) {
        const HostFormat view_format = host_format(where.nvn_format);
        if (view_format.aspect == img.aspect && view_format.bytes == texture.format.bytes &&
            view_format.block_width == 1 && view_format.block_height == 1 && !view_format.decode &&
            !texture.format.decode && (optimal_features(gpu_, view_format.vk) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            if (!shows(img, view_format.vk, false)) open_image(texture);  // (img: the new one)
            if (const VkImageView view = level_view(img, where.level, where.layer, view_format.vk))
                return {view, width, height, view_format.vk, where.nvn_format, where.level, where.layer};
        }
    }

    const VkImageView view = img.type != VK_IMAGE_TYPE_3D && !where.level && !where.layer
                                 ? img.view
                                 : level_view(img, where.level, where.layer);
    return {view, width, height, img.format, base_nvn, where.level, where.layer};
}

// A pass on the current render targets, every attachment loaded (or cleared) and stored, over the area they all cover.
bool Replayer::begin_pass() {
    if (pass_left_) end_pass();  // (its targets aren't the ones set now)
    if (pass_reading_) turn_local(false);
    if (pass_open_) return true;
    const uint32_t splits = std::exchange(split_targets_, 0);
    const size_t count = std::min<size_t>(targets_.colors.size(), 8);
    Texture* colors[8] = {};
    // (Drawn over from edge to edge, as a frame's first draw into it is, it isn't owed a thing: drop_hidden_loads().)
    if (lent_ && !owed_ && targets_.depth != lent_ && std::ranges::count(targets_.colors, lent_) == 1)
        owed_ = std::exchange(lent_, 0), owed_shown_ = true;
    const auto use_slot = [&](size_t slot, TextureId id) -> Texture* {
        if (!id) return nullptr;
        TargetLookup& lookup = target_lookups_[slot];
        if (lookup.id != id || lookup.epoch != textures_epoch_) {
            const auto at = textures().find(id);
            lookup = {id, at != textures().end() ? &at->second : nullptr, textures_epoch_};
        } else if (stats_on_) {
            ++stats_[kTargetMapLookupsSkipped];
        }
        return use_target(id, lookup.texture);
    };
    // Reject incompatible attachments before consuming held clears or preparing any writes.
    // The host can fall back to fewer samples when allocating a format on this device.
    VkSampleCountFlagBits samples{};
    const auto matches_samples = [&](const Texture* texture, size_t slot, VkImageUsageFlags usage) {
        if (!texture || !(texture->gpu.usage & usage) || !target_subresource_exists(texture->gpu, targets_.views[slot]))
            return true;
        const auto attachment_samples = texture->gpu.samples;
        if (samples && samples != attachment_samples) {
            static int mixed_samples = 0;
            note(mixed_samples, 10, "target slot %zu has %u samples while the pass has %u: skipped", slot,
                 unsigned(attachment_samples), unsigned(samples));
            if (owed_) settle();
            return false;
        }
        samples = attachment_samples;
        return true;
    };
    for (size_t k = 0; k < count; ++k) {
        colors[k] = use_slot(k, targets_.colors[k]);
        if (!matches_samples(colors[k], k, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return false;
    }
    Texture* depth = use_slot(8, targets_.depth);
    if (!matches_samples(depth, 8, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return false;
    uint32_t width = UINT32_MAX, height = UINT32_MAX;
    const auto previous_samples = pass_samples_;
    uint32_t format_slots = 0;
    bool formats_changed = false;
    const auto set_format = [&](size_t slot, VkFormat format, uint32_t nvn) {
        format_slots |= 1u << slot;
        const bool format_changed = pass_formats_[slot] != format;
        if (!format_changed && pass_nvn_[slot] == nvn) return;
        if (format_changed && slot < pass_color_numeric_.size()) pass_color_numeric_[slot] = numeric_of(format);
        pass_formats_[slot] = format;
        pass_nvn_[slot] = nvn;
        formats_changed = true;
    };
    std::array<std::optional<GpuImage::Held>, 9> held;
    uint32_t held_slots = 0;
    // A target's clear still to be done, if it is of the view drawn into now (else queue_barrier does it).
    const auto take = [&](size_t k, GpuImage& img, const TargetExtent& at) {
        pass_extents_[k] = {at.width, at.height};
        if (!img.held.aspects || img.held.view != at.view) return false;
        held[k].emplace(img.held);
        img.held.aspects = 0;
        held_slots |= 1u << k;
        return true;
    };
    pass_used_ = 0;
    pass_clear_slots_ = 0;
    pass_write_pending_ = pass_base_readback_ = 0;
    pass_samples_ = VK_SAMPLE_COUNT_1_BIT;
    pass_volume_ = false;
    pass_local_ = kNoSlot;
    uint64_t pass_key = 0;
    uint32_t local = kNoSlot;
    if (!local_targets_.empty() && !pass_depth_read_ && inbox().read_in_place.load(std::memory_order_relaxed)) {
        pass_key = targets_key();
        if (const auto it = std::ranges::find(local_targets_, pass_key, &LocalTarget::pass); it != local_targets_.end())
            local = it->slot;
    }
    for (size_t k = 0; k < count; ++k) {
        auto& ca = pass_color_[k];
        ca = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        Texture* t = colors[k];
        if (!t) continue;
        if (!(t->gpu.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
            static int not_target = 0;
            note(not_target, 10, "colour target %zu (NVN format 0x%x) can't be drawn into here", k,
                 t->desc.nvn_format);
            continue;
        }
        const TargetExtent at = target_view(*t, targets_.views[k]);
        if (!at.view) continue;
        forget_early(*t);
        if ((splits & (1u << k)) && !t->gpu.held.aspects) {
            pass_extents_[k] = {at.width, at.height};
            split_levels(t->gpu, at.level, static_cast<uint32_t>(k));
        } else if (!take(k, t->gpu, at)) {
            if (k == local && (t->gpu.usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) pass_local_ = local;
            queue_barrier(t->gpu, pass_local_ == k ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR : VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
        }
        pass_write_pending_ |= 1u << k;
        pass_textures_[k] = t;
        pass_write_levels_[k] = at.level;
        pass_write_layers_[k] = at.layer;
        if (t->desc.window) {
            t->drawn = true;
            if (!at.level && !at.layer) mark_written(targets_.colors[k], *t);
        } else if (t->desc.cpu_visible && !at.level && !at.layer) {
            pass_base_readback_ |= 1u << k;
        }
        ca.imageView = at.view;
        ca.imageLayout = pass_local_ == k ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR : VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        width = std::min(width, at.width), height = std::min(height, at.height);
        pass_used_ = static_cast<uint32_t>(k + 1);
        set_format(k, at.format, at.nvn_format);
        pass_samples_ = t->gpu.samples;
        pass_volume_ |= t->gpu.type == VK_IMAGE_TYPE_3D;
    }
    const TargetExtent dat = depth ? target_view(*depth, targets_.views[8]) : TargetExtent{};
    if (depth && dat.view && (depth->gpu.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        const VkImageLayout layout = pass_depth_read_ ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        forget_early(*depth);
        if ((pass_depth_read_ || !take(8, depth->gpu, dat)) && (!pass_depth_read_ || depth->gpu.layout != layout))
            queue_barrier(depth->gpu, layout);
        pass_textures_[8] = depth;
        if (!pass_depth_read_) {
            if (depth->desc.window) depth->drawn = true;
            pass_write_pending_ |= kDepthWritten;
            pass_write_levels_[8] = dat.level;
            pass_write_layers_[8] = dat.layer;
        }
        pass_depth_ = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        pass_depth_.imageView = dat.view;
        pass_depth_.imageLayout = layout;
        pass_depth_.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        pass_depth_.storeOp = pass_depth_read_ ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
        pass_stencil_ = pass_depth_;
        pass_depth_aspect_ = depth->gpu.aspect;
        width = std::min(width, dat.width), height = std::min(height, dat.height);
        set_format(8, depth->gpu.format, depth->desc.nvn_format);
        pass_samples_ = depth->gpu.samples;
    }
    if (stats_on_) stats_[kEmptyHeldClearsSkipped] += held.size() - std::popcount(held_slots);
    for (uint32_t remaining = held_slots; remaining; remaining &= remaining - 1) {
        const auto k = size_t(std::countr_zero(remaining));
        const GpuImage::Held& h = *held[k];
        if (width != h.extent.width || height != h.extent.height) {  // (a smaller target beside it: this pass covers less)
            Texture& t = k == 8 ? *depth : *colors[k];
            t.gpu.held = h;
            queue_barrier(t.gpu, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
            continue;
        }
        const auto clear = [&](VkRenderingAttachmentInfo& a) {
            a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, a.clearValue = h.value;
        };
        if (h.aspects & VK_IMAGE_ASPECT_COLOR_BIT) clear(pass_color_[k]);
        if (h.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) clear(pass_depth_);
        if (h.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) clear(pass_stencil_);
        pass_clear_slots_ |= 1u << k;
    }
    // What was drawn into before this pass and is read during it, by the last frames' account.
    if (!read_later_.empty() && !pass_key) pass_key = targets_key();
    if (!pass_key && stats_on_) ++stats_[kPassKeysSkipped];
    const auto range = read_hint_range(pass_key);
    const auto hints = std::span(read_later_).subspan(range.first, range.count);
    if (stats_on_) stats_[kReadHintsSkipped] += read_later_.size() - hints.size();
    for (const ReadLater& later : hints) {
        if (stats_on_) ++stats_[kReadHintLookupsReused];
        if (is_target(later.id)) continue;
        GpuImage& img = later.texture->gpu;
        if (!img || (img.layout != VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL && img.layout != VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR) || img.held.aspects) continue;
        queue_barrier(img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        img.early = pass_key;
    }
    // (The barriers go with start_pass()'s, in one command: every one of them is a stop of the GPU.)
    const uint32_t removed = pass_format_slots_ & ~format_slots;
    for (uint32_t remaining = removed; remaining; remaining &= remaining - 1) {
        const auto k = size_t(std::countr_zero(remaining));
        pass_formats_[k] = VK_FORMAT_UNDEFINED;
        pass_nvn_[k] = 0;
    }
    if (formats_changed || format_slots != pass_format_slots_ || previous_samples != pass_samples_) {
        uint64_t h = uint64_t(pass_samples_);
        for (size_t k = 0; k < pass_formats_.size(); ++k)
            h = mixed(h, format_slots >> k & 1 ? uint64_t(pass_formats_[k]) << 32 | pass_nvn_[k] : ~uint64_t{0});
        key_part(kPartTargets, h);
    } else if (stats_on_) {
        ++stats_[kPassFormatsReused];
    }
    pass_format_slots_ = format_slots;
    const bool float_depth = pass_formats_[8] == VK_FORMAT_D32_SFLOAT || pass_formats_[8] == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const uint32_t guest_bits = float_depth ? unorm_depth_bits(pass_nvn_[8]) : 0;
    if (depth_bias_guest_bits_ != guest_bits) {
        depth_bias_guest_bits_ = guest_bits;
        update_depth_bias_plan();
    }
    if (!format_slots) return false;
    pass_area_ = {{0, 0}, {width, height}};
    pass_open_ = true;
    return true;
}

// What nothing in the pass about to begin writes isn't stored, nor loaded where nothing looks at it either: a GPU that draws
// in tiles moves all of a target each time.
void Replayer::leave_alone() {
    uint32_t all = 0;
    const uint32_t occupied_colors = pass_format_slots_ & 0xFF;
    if (stats_on_) stats_[kTileLoadSlotsSkipped] += pass_used_ - std::popcount(occupied_colors);
    for (uint32_t remaining = occupied_colors; remaining; remaining &= remaining - 1) {
        const auto k = std::countr_zero(remaining);
        if (pass_color_[k].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) all |= 1u << k;
    }
    if ((pass_format_slots_ & kDepthWritten) && !pass_depth_read_ && pass_depth_.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
        pass_stencil_.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
        all |= kDepthWritten | (gpu_.load_none ? kDepthTested : 0);
    if (pass_local_ != kNoSlot) all &= ~(1u | 1u << pass_local_);  // (what is drawn between reads the one and darkens the other)
    if (!all) return;
    pass_kept_ = all & ~used_ahead(all);
    const uint32_t kept_colors = pass_kept_ & 0xFF;
    if (stats_on_) stats_[kTileStoreSlotsSkipped] += pass_used_ - std::popcount(kept_colors);
    for (uint32_t remaining = kept_colors; remaining; remaining &= remaining - 1) {
        const auto k = std::countr_zero(remaining);
        pass_color_[k].storeOp = VK_ATTACHMENT_STORE_OP_NONE;
        if (gpu_.load_none) pass_color_[k].loadOp = VK_ATTACHMENT_LOAD_OP_NONE_KHR;
    }
    if (pass_kept_ & kDepthWritten) pass_depth_.storeOp = pass_stencil_.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
    if ((pass_kept_ & (kDepthWritten | kDepthTested)) == (kDepthWritten | kDepthTested))
        pass_depth_.loadOp = pass_stencil_.loadOp = VK_ATTACHMENT_LOAD_OP_NONE_KHR;
}

void Replayer::start_pass() {
    if (pass_begun_) return;
    if (owed_) settle();
    flush_barriers();
    if (tiles_) leave_alone();
    auto ri = vk<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = pass_area_;
    ri.layerCount = 1;
    ri.colorAttachmentCount = pass_used_;
    ri.pColorAttachments = pass_color_.data();
    if (pass_format_slots_ & kDepthWritten) {
        if (pass_depth_aspect_ & VK_IMAGE_ASPECT_DEPTH_BIT) ri.pDepthAttachment = &pass_depth_;
        if (pass_depth_aspect_ & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &pass_stencil_;
    }
    if (passes_->on()) {
        std::string what = std::to_string(pass_area_.extent.width) + "x" + std::to_string(pass_area_.extent.height);
        char part[64];
        for (uint32_t remaining = pass_format_slots_; remaining; remaining &= remaining - 1) {
            const auto k = static_cast<uint32_t>(std::countr_zero(remaining));
            const VkAttachmentLoadOp load = k == 8 ? pass_depth_.loadOp : pass_color_[k].loadOp;
            std::snprintf(part, sizeof part, " %s%x:%llx%s", k == 8 ? "depth " : "", pass_nvn_[k],
                          static_cast<unsigned long long>(k == 8 ? targets_.depth : targets_.colors[k]),
                          load == VK_ATTACHMENT_LOAD_OP_CLEAR ? " cleared" : "");
            what += part;
        }
        passes_->mark(cur_->cmd, size_t(cur_ - frames_.data()), std::move(what));
    }
    vkCmdBeginRendering(cur_->cmd, &ri);
    ++stats_[kPasses];
    pass_begun_ = true;
    pass_clear_slots_ = 0;
}

void Replayer::split_levels(GpuImage& img, uint32_t level, uint32_t slot) {
    const bool readable = img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !img.vertex_reads;
    const uint32_t level_mask = uint32_t{1} << level;
    // (Another level's end of drawing may be queued: no order is needed between the two.)
    if (img.barrier_batch == barrier_batch_) {
        if (stats_on_ && img.barrier_mips) ++stats_[kIndexedMipBarriers];
        if (!img.barrier_mips || !readable || (img.barrier_mips & level_mask)) flush_barriers();
    } else if (stats_on_) {
        stats_[kMixedBarrierEntriesSkipped] += barriers_.size() - partial_barrier_groups_;
    }
    const Access from = access_of(img.layout, img.aspect, img.vertex_reads);
    const auto turn = [&](VkImageLayout to, uint32_t first, uint32_t count) {
        if (!count) return;
        const Access next = access_of(to, img.aspect, false);
        auto b = vk<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
        b.srcStageMask = from.stages, b.srcAccessMask = from.writes;
        b.dstStageMask = next.stages, b.dstAccessMask = next.all;
        b.oldLayout = img.layout, b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange = {img.aspect, first, count, 0, VK_REMAINING_ARRAY_LAYERS};
        barriers_.push_back(b);
    };
    turn(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, level, 1);
    if (!readable) {
        turn(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, level);
        turn(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, level + 1, img.levels - level - 1);
    }
    note_mip_barrier(img, readable ? level_mask : ~uint32_t{0});
    // Readable, as far as anything after the pass is concerned: join_levels() sees to the one level as it ends.
    img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, img.vertex_reads = false;
    pass_splits_[pass_split_count_++] = {img.image, level, slot};
}

void Replayer::join_levels() {
    const size_t count = std::exchange(pass_split_count_, 0);
    const std::span<const SplitMip> splits(pass_splits_.data(), count);
    if (!barriers_.empty()) {
        const bool overlap = std::ranges::any_of(splits, [&](const SplitMip& split) {
            return pass_textures_[split.slot]->gpu.barrier_batch == barrier_batch_;
        });
        if (overlap) flush_barriers();
        else if (stats_on_) stats_[kJoinBarrierEntriesSkipped] += barriers_.size();
    }
    const Access from = access_of(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, false);
    const Access next = access_of(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, false);
    auto b = vk<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
    b.srcStageMask = from.stages, b.srcAccessMask = from.writes;
    b.dstStageMask = next.stages, b.dstAccessMask = next.all;
    b.oldLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    for (const SplitMip& split : splits) {
        b.image = split.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, split.level, 1, 0, VK_REMAINING_ARRAY_LAYERS};
        barriers_.push_back(b);
        note_mip_barrier(pass_textures_[split.slot]->gpu, uint32_t{1} << split.level);
    }
}

void Replayer::note_mip_barrier(GpuImage& img, uint32_t levels) {
    img.barrier_mips = img.barrier_batch == barrier_batch_ ? img.barrier_mips | levels : levels;
    img.barrier_batch = barrier_batch_;
    ++partial_barrier_groups_;
}

void Replayer::end_pass() {
    if (owed_) settle();
    pass_left_ = false;
    if (!pass_open_) {
        pass_depth_read_ = false;
        return;
    }
    if (pass_clear_slots_ && !hold_clears()) start_pass();
    if (pass_begun_) {
        vkCmdEndRendering(cur_->cmd);
        passes_->mark(cur_->cmd, size_t(cur_ - frames_.data()), "between passes");
    }
    pass_open_ = pass_begun_ = pass_depth_read_ = pass_reading_ = false;
    pass_local_ = kNoSlot;
    pass_kept_ = 0;
    if (pass_split_count_) join_levels();
}

bool Replayer::hold_clears() {
    for (uint32_t pending = pass_clear_slots_; pending; pending &= pending - 1) {
        const auto k = std::countr_zero(pending);
        const Texture* const texture = pass_textures_[k];
        const auto& img = texture->gpu;
        if (stats_on_) ++stats_[kHeldClearLookupsSkipped];
        if (!img || img.held.aspects || img.layout != VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL ||
            pass_extents_[k].width != pass_area_.extent.width || pass_extents_[k].height != pass_area_.extent.height)
            return false;
        const uint32_t earlier = pass_format_slots_ & ((1u << k) - 1);
        for (uint32_t occupied = earlier; occupied; occupied &= occupied - 1) {
            if (stats_on_) ++stats_[kHeldClearLookupsSkipped];
            if (pass_textures_[std::countr_zero(occupied)] == texture) return false;  // one held clear per image
        }
        if (stats_on_) stats_[kHeldEmptyAliasSlotsSkipped] += k - std::popcount(earlier);
    }
    if (stats_on_) stats_[kHeldUnclearedSlotsSkipped] += pass_formats_.size() - std::popcount(pass_clear_slots_);
    for (uint32_t deferred = pass_clear_slots_; deferred; deferred &= deferred - 1) {
        const auto k = std::countr_zero(deferred);
        if (stats_on_) ++stats_[kHeldClearLookupsSkipped];
        Texture& texture = *pass_textures_[k];
        GpuImage::Held& h = texture.gpu.held;
        h.extent = pass_extents_[k];
        if (k < 8) {
            h.aspects = VK_IMAGE_ASPECT_COLOR_BIT, h.view = pass_color_[k].imageView, h.value = pass_color_[k].clearValue;
            h.level = pass_write_levels_[k], h.layer = pass_write_layers_[k];
        } else {
            h.view = pass_depth_.imageView;
            h.aspects = 0;
            h.value.depthStencil = {};
            if (pass_depth_.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
                h.aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
                h.value.depthStencil.depth = pass_depth_.clearValue.depthStencil.depth;
            }
            if (pass_stencil_.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
                h.aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
                h.value.depthStencil.stencil = pass_stencil_.clearValue.depthStencil.stencil;
            }
        }
        if (!texture.held_clear_slot) {
            if (stats_on_ && held_.empty() && held_.capacity()) ++stats_[kHeldClearListsReused];
            held_.push_back(&texture);
            texture.held_clear_slot = held_.size();
        } else if (stats_on_) {
            ++stats_[kHeldQueueDuplicatesSkipped];
        }
    }
    pass_clear_slots_ = 0;
    return true;
}

// A transfer writing the entire selected level and layers makes an earlier attachment clear unnecessary.
void Replayer::discard_held_color(GpuImage& img, uint32_t level, uint32_t layer, uint32_t layers) {
    const auto& held = img.held;
    if (held.aspects != VK_IMAGE_ASPECT_COLOR_BIT || held.level != level || held.layer < layer || held.layer - layer >= layers)
        return;
    img.held.aspects = 0;
    if (stats_on_) ++stats_[kOverwrittenColorClearsSkipped];
}

void Replayer::clear_held(GpuImage& img) {
    const GpuImage::Held h = img.held;
    img.held.aspects = 0;
    flush_barriers();
    auto attachment = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    attachment.imageView = h.view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue = h.value;
    // (Of one with depth and stencil the other part stays as it is: not named, not touched.)
    auto ri = vk<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = {{0, 0}, h.extent};
    ri.layerCount = 1;
    if (h.aspects & VK_IMAGE_ASPECT_COLOR_BIT) ri.colorAttachmentCount = 1, ri.pColorAttachments = &attachment;
    if (h.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) ri.pDepthAttachment = &attachment;
    if (h.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &attachment;
    const size_t slot = size_t(cur_ - frames_.data());
    if (passes_->on()) passes_->mark(cur_->cmd, slot, "a clear by itself");
    vkCmdBeginRendering(cur_->cmd, &ri);
    vkCmdEndRendering(cur_->cmd);
    if (passes_->on()) passes_->mark(cur_->cmd, slot, "between passes");
    ++stats_[kPasses];
}

void Replayer::clear_all_held() {
    for (Texture*& entry : held_) {
        Texture* const texture = std::exchange(entry, nullptr);
        if (!texture) continue;
        if (stats_on_) ++stats_[kHeldDrainLookupsSkipped];
        texture->held_clear_slot = 0;
        if (texture->gpu.held.aspects) clear_held(texture->gpu);
    }
    held_.clear();
}

// A target again. Made readable ahead of a read that never came: the next time it is left as it was.
Replayer::ReadHintRange Replayer::read_hint_range(uint64_t pass) {
    if (!pass || read_later_.empty()) return {};
    auto& cached = read_hint_ranges_[(pass >> 1) % read_hint_ranges_.size()];
    if (cached.pass == pass && cached.epoch == read_hint_epoch_) {
        if (stats_on_) ++stats_[kReadHintRangesReused];
        return cached;
    }
    const auto hints = std::ranges::equal_range(read_later_, pass, {}, &ReadLater::pass);
    cached = {pass, read_hint_epoch_, size_t(hints.begin() - read_later_.begin()), size_t(hints.size())};
    return cached;
}

void Replayer::learn_read_hint(TextureId id, Texture& texture) {
    const uint64_t pass = targets_key();
    const auto range = read_hint_range(pass);
    const auto first = read_later_.begin() + range.first;
    const auto end = first + range.count;
    if (std::ranges::find(first, end, id, &ReadLater::id) != end) return;
    if (read_later_.size() >= 128) {
        read_later_.clear();  // targets that come and go
        read_later_.push_back({id, pass, &texture});
    } else {
        read_later_.insert(end, {id, pass, &texture});
    }
    ++read_hint_epoch_;
}

void Replayer::forget_early(Texture& t) {
    const uint64_t pass = std::exchange(t.gpu.early, 0);
    if (!pass) return;
    const auto range = read_hint_range(pass);
    if (stats_on_) stats_[kEarlyHintsSkipped] += read_later_.size() - range.count;
    const auto first = read_later_.begin() + range.first;
    const auto end = first + range.count;
    if (auto it = std::ranges::find(first, end, &t, &ReadLater::texture); it != end) {
        read_later_.erase(it);
        ++read_hint_epoch_;
    }
}

void Replayer::forget_read_hints(TextureId id) {
    if (std::erase_if(read_later_, [id](const ReadLater& later) { return later.id == id; }))
        ++read_hint_epoch_;
}

uint64_t Replayer::targets_key() {
    if (current_targets_key_) {
        if (stats_on_) ++stats_[kPassKeysReused];
    } else {
        current_targets_key_ = targets_key(targets_);
    }
    return current_targets_key_;
}

uint64_t Replayer::targets_key(const SetRenderTargets& t) {
    uint64_t key = mixed(1, t.depth);
    for (const TextureId id : t.colors) key = mixed(key, id);
    return key | 1;
}

// Within the pass, pixel by pixel: what was drawn into the target before what reads it in place, or the other way round.
void Replayer::turn_local(bool reading) {
    pass_reading_ = reading;
    auto mb = vk<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    mb.srcStageMask = reading ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    mb.srcAccessMask = reading ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_2_NONE;
    mb.dstStageMask = reading ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    mb.dstAccessMask = reading ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    auto d = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    d.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cur_->cmd, &d);
}

void Replayer::outside_pass() {
    if (pass_begun_) end_pass();
}

// The pass's area within the scissor (clears are scissored, as on the console's GPU).
VkRect2D Replayer::clear_rect() { return scissor_rect(inbox().window_origin.load(std::memory_order_relaxed) == 0); }

bool Replayer::whole_pass(const VkRect2D& rect) const {
    return !rect.offset.x && !rect.offset.y && rect.extent.width == pass_area_.extent.width &&
           rect.extent.height == pass_area_.extent.height;
}

namespace {
// A clear's float as an integer target's value: the nearest it can hold (a NaN: 0).
template <class T>
T clear_integer(float v) {
    if (!(v > float(std::numeric_limits<T>::min()))) return std::isnan(v) ? T{0} : std::numeric_limits<T>::min();
    return v >= float(std::numeric_limits<T>::max()) ? std::numeric_limits<T>::max() : T(v);
}
}  // namespace

void Replayer::clear_color(const ClearColor& c) {
    if ((c.mask & 0xF) == 0 || c.index >= targets_.colors.size() || c.index >= 8 || !targets_.colors[c.index]) return;
    if ((c.mask & 0xF) != 0xF) return masked_clear(c.index, c.rgba, c.mask & 0xF);
    if (pass_kept_ >> c.index & 1) end_pass();
    if (!begin_pass() || !(pass_format_slots_ >> c.index & 1)) return;
    ++stats_[kClears];
    trace_event("clear colour", targets_.colors[c.index]);
    const VkRect2D rect = clear_rect();
    if (rect.extent.width == 0) return;
    note_attachment_writes(1u << c.index);
    VkClearValue value{};
    if (stats_on_) ++stats_[kClearFormatLookupsSkipped];
    switch (pass_color_numeric_[c.index]) {
        case Numeric::uint:
            for (size_t k = 0; k < std::size(c.rgba); ++k) value.color.uint32[k] = clear_integer<uint32_t>(c.rgba[k]);
            break;
        case Numeric::sint:
            for (size_t k = 0; k < std::size(c.rgba); ++k) value.color.int32[k] = clear_integer<int32_t>(c.rgba[k]);
            break;
        case Numeric::float_:
            std::memcpy(value.color.float32, c.rgba, sizeof c.rgba);
            if (stats_on_) ++stats_[kFloatClearColorsCopied];
            break;
    }
    if (!pass_begun_ && whole_pass(rect)) {  // nothing drawn yet: the target needn't be read first
        pass_color_[c.index].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        pass_color_[c.index].clearValue = value;
        pass_clear_slots_ |= 1u << c.index;
        return;
    }
    start_pass();
    const VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, c.index, value};
    const VkClearRect r{rect, 0, 1};
    vkCmdClearAttachments(cur_->cmd, 1, &a, 1, &r);
}

void Replayer::clear_depth_stencil(const ClearDepthStencil& c) {
    if (pass_depth_read_ || (pass_kept_ & (kDepthWritten | kDepthTested))) end_pass();
    if (!targets_.depth || !begin_pass() || !(pass_format_slots_ & kDepthWritten)) return;
    ++stats_[kClears];
    trace_event("clear depth", targets_.depth);
    if (stats_on_) ++stats_[kDepthClearLookupsSkipped];
    VkImageAspectFlags aspect = 0;
    if (c.clear_depth) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (const uint32_t bits = c.stencil_mask & 0xFF; bits == 0xFF) {
        aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    } else if (bits && (pass_depth_aspect_ & VK_IMAGE_ASPECT_STENCIL_BIT)) {
        masked_stencil_clear(c.stencil & 0xFF, bits);
        if (!c.clear_depth || !begin_pass() || !(pass_format_slots_ & kDepthWritten)) return;
    }
    aspect &= pass_depth_aspect_;
    const VkRect2D rect = clear_rect();
    if (!aspect || rect.extent.width == 0) return;
    note_attachment_writes(kDepthWritten);
    VkClearAttachment a{};
    a.aspectMask = aspect;
    a.clearValue.depthStencil = {std::clamp(c.depth, 0.0f, 1.0f), c.stencil & 0xFF};
    if (!pass_begun_ && whole_pass(rect)) {
        for (auto [bit, attachment] : {std::pair{VK_IMAGE_ASPECT_DEPTH_BIT, &pass_depth_},
                                       std::pair{VK_IMAGE_ASPECT_STENCIL_BIT, &pass_stencil_}}) {
            if (!(aspect & bit)) continue;
            attachment->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment->clearValue = a.clearValue;
        }
        pass_clear_slots_ |= kDepthWritten;
        return;
    }
    start_pass();
    const VkClearRect r{rect, 0, 1};
    vkCmdClearAttachments(cur_->cmd, 1, &a, 1, &r);
}

namespace {
// A copy rectangle within a level of `w` x `h`: clipped, false if nothing is left.
bool clip(int32_t& x, int32_t& y, int64_t& w, int64_t& h, uint32_t lw, uint32_t lh) {
    if (x < 0) w += x, x = 0;
    if (y < 0) h += y, y = 0;
    w = std::min<int64_t>(w, int64_t(lw) - x);
    h = std::min<int64_t>(h, int64_t(lh) - y);
    return w > 0 && h > 0;
}
bool ranges_meet(int64_t a, int64_t an, int64_t b, int64_t bn) { return a < b + bn && b < a + an; }

bool block_aligned_copy(const Texture& t, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mip_w, uint32_t mip_h) {
    const HostFormat& format = t.format;
    if (format.decode || format.vk != t.gpu.format) return true;  // the host image has individual texels
    const auto aligned = [](uint32_t offset, uint32_t size, uint32_t edge, uint32_t block) {
        return offset % block == 0 && (size % block == 0 || offset + size == edge);
    };
    return aligned(uint32_t(x), w, mip_w, format.block_width) && aligned(uint32_t(y), h, mip_h, format.block_height);
}
}  // namespace

void Replayer::copy(const CopyTexture& c) {
    static int failed = 0;
    end_pass();
    Texture* s = use(c.src);
    Texture* d = use(c.dst);
    if (!s || !d) return;
    GpuImage& si = s->gpu;
    GpuImage& di = d->gpu;
    const uint32_t sl = c.src_level, dl = c.dst_level;
    if (sl >= si.levels || dl >= di.levels) return;
    int32_t sx = c.src_rect.x, sy = c.src_rect.y, dx = c.dst_rect.x, dy = c.dst_rect.y;
    int64_t sw = c.src_rect.w, sh = c.src_rect.h, dw = c.dst_rect.w, dh = c.dst_rect.h;
    // Where FSR 3's upscaled scene stands in for the game's smaller one: the same part of it (as target_rect).
    const auto on_upscaled = [&](TextureId id, uint32_t level, int32_t& x, int32_t& y, int64_t& w, int64_t& h) {
        if (!fsr3_redirect_ || id != fsr3_redirect_ || level) return;
        const GpuImage& now = id == c.src ? si : di;
        const int64_t gw = fsr3_original_.width, gh = fsr3_original_.height;
        const int64_t x1 = (x + w) * now.width / gw, y1 = (y + h) * now.height / gh;
        x = int32_t(int64_t(x) * now.width / gw), y = int32_t(int64_t(y) * now.height / gh);
        w = x1 - x, h = y1 - y;
    };
    on_upscaled(c.src, sl, sx, sy, sw, sh);
    on_upscaled(c.dst, dl, dx, dy, dw, dh);
    const bool requested_same_size = sw == dw && sh == dh;
    const uint32_t src_width = std::max(si.width >> sl, 1u), src_height = std::max(si.height >> sl, 1u);
    const uint32_t dst_width = std::max(di.width >> dl, 1u), dst_height = std::max(di.height >> dl, 1u);
    if (!clip(sx, sy, sw, sh, src_width, src_height) ||
        !clip(dx, dy, dw, dh, dst_width, dst_height))
        return;
    // Equal-size requests keep their copy extent even if one side clips first.
    // Different requests need no scaling if their clipped rectangles now match.
    const bool same_size = requested_same_size || (sw == dw && sh == dh);
    // The z ranges: layers of an array image, slices of a 3D one (at the level), as many as both have.
    const auto z_extent = [](const GpuImage& g, uint32_t level) {
        return g.type == VK_IMAGE_TYPE_3D ? std::max(g.depth >> level, 1u) : g.layers;
    };
    const uint32_t s_count = z_extent(si, sl), d_count = z_extent(di, dl);
    if (c.src_z >= s_count || c.dst_z >= d_count) return;
    const uint32_t zn = std::min({c.src_depth, c.dst_depth, s_count - c.src_z, d_count - c.dst_z});
    if (!zn) return;
    const bool s3d = si.type == VK_IMAGE_TYPE_3D, d3d = di.type == VK_IMAGE_TYPE_3D;
    const bool same = &si == &di;
    // A resolve is colour only. For blits, use the actual Vulkan formats in case
    // either image fell back to a different format at allocation time.
    const bool resolve = si.samples != VK_SAMPLE_COUNT_1_BIT && di.samples == VK_SAMPLE_COUNT_1_BIT &&
                         si.format == di.format && same_size && si.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                         (optimal_features(gpu_, di.format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    // Core Vulkan allows a direct copy between different image types only for 2D layers and 3D slices.
    const bool copy_types = si.type == di.type ||
                            (s3d && di.type == VK_IMAGE_TYPE_2D) || (d3d && si.type == VK_IMAGE_TYPE_2D);
    const bool direct = copy_types && si.format == di.format && si.samples == di.samples && same_size;
    // A blit involving a 3D image has one array layer, with baseArrayLayer zero, on both sides.
    const bool blit_layers = s3d == d3d || (zn == 1 && (s3d ? c.dst_z : c.src_z) == 0);
    const bool blit = !resolve && !direct && si.samples == VK_SAMPLE_COUNT_1_BIT && di.samples == VK_SAMPLE_COUNT_1_BIT &&
                      si.aspect == di.aspect && (si.aspect == VK_IMAGE_ASPECT_COLOR_BIT || si.format == di.format) &&
                      (si.format == di.format || numeric_of(si.format) == numeric_of(di.format)) &&
                      (optimal_features(gpu_, si.format) & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                      (optimal_features(gpu_, di.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if (!resolve && !direct && !blit) {
        note(failed, 10, "copy NVN format 0x%x -> 0x%x (%lldx%lld -> %lldx%lld): not replayed", s->desc.nvn_format,
             d->desc.nvn_format, static_cast<long long>(sw), static_cast<long long>(sh), static_cast<long long>(dw),
             static_cast<long long>(dh));
        return;
    }

    const VkImageLayout slay = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkImageLayout dlay = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const auto copied_width = static_cast<uint32_t>(blit ? dw : std::min(sw, dw));
    const auto copied_height = static_cast<uint32_t>(blit ? dh : std::min(sh, dh));
    // An unscaled copy reads and writes the same clipped extent. A blit uses separate source and destination extents.
    if (same && sl == dl && ranges_meet(sx, blit ? sw : copied_width, dx, copied_width) &&
        ranges_meet(sy, blit ? sh : copied_height, dy, copied_height) && ranges_meet(c.src_z, zn, c.dst_z, zn)) {
        note(failed, 10, "an overlapping copy within one texture: dropped");
        return;
    }
    if (direct && (s->format.block_width > 1 || s->format.block_height > 1 ||
                   d->format.block_width > 1 || d->format.block_height > 1) &&
        (!block_aligned_copy(*s, sx, sy, copied_width, copied_height, src_width, src_height) ||
         !block_aligned_copy(*d, dx, dy, copied_width, copied_height, dst_width, dst_height))) {
        note(failed, 10, "copy region does not align with the compressed texture's blocks: dropped");
        return;
    }
    const bool whole_level = !dx && !dy && copied_width == dst_width && copied_height == dst_height;
    const bool all = whole_level && di.levels == 1 && zn == d_count;
    const bool staged_blit = blit && !blit_layers;
    const bool stage_source = staged_blit && s3d;
    std::optional<GpuImage> temporary;
    GpuImage* staging = nullptr;
    if ((resolve && d3d) || staged_blit) {
        // Blit or resolve between array layers. The direct copy then transfers
        // between those layers and the volume slices (or in the opposite order).
        const GpuImage& volume = stage_source ? si : di;
        const uint32_t width = stage_source ? uint32_t(sw) : copied_width;
        const uint32_t height = stage_source ? uint32_t(sh) : copied_height;
        if (copy_staging_ && copy_staging_.format == volume.format && copy_staging_.aspect == volume.aspect &&
            copy_staging_.width == width && copy_staging_.height == height && copy_staging_.layers == zn) {
            staging = &copy_staging_;
            if (stats_on_) ++stats_[kCopyStagingReused];
        } else {
            temporary.emplace(make_image(volume.format, volume.aspect, Dim::D2Array, width, height, zn, 1, 1, false, false,
                                         ImageUse::TransferOnly));
            if (!*temporary || temporary->layers != zn) {
                retire(*temporary);
                note(failed, 10, "could not allocate the array for a 3D texture transfer");
                return;
            }
            staging = &*temporary;
            // Keep a single modest image. Large transfers still release their staging at the frame fence.
            if (temporary->bytes <= 16 * 1024 * 1024) {
                retire(copy_staging_);
                copy_staging_ = std::move(*temporary);
                temporary.reset();
                staging = &copy_staging_;
            }
        }
        if (staging == &copy_staging_) copy_staging_used_ = recorded_;
        // This layout transition waits for the last transfer's reads, even across submissions.
        queue_barrier(*staging, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    queue_barrier(si, slay);
    if (!same) {
        if (whole_level && di.held.aspects) discard_held_color(di, dl, c.dst_z, zn);
        queue_barrier(di, dlay, true, all);
    }
    flush_barriers();
    // (A 3D image's slices are its z, an array's layers its subresources; a 2D-to-3D copy's counts must match.)
    const VkImageSubresourceLayers ss{si.aspect, sl, s3d ? 0 : c.src_z, s3d ? 1 : zn},
        ds{di.aspect, dl, d3d ? 0 : c.dst_z, d3d ? 1 : zn};
    const int32_t sz = s3d ? int32_t(c.src_z) : 0, dz = d3d ? int32_t(c.dst_z) : 0;
    const uint32_t ze = s3d || d3d ? zn : 1;
    const auto copy_staging_to_volume = [&] {
        barrier(*staging, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkImageCopy slices{{staging->aspect, 0, 0, zn}, {}, ds, {dx, dy, dz}, {copied_width, copied_height, zn}};
        vkCmdCopyImage(cur_->cmd, staging->image, staging->layout, di.image, dlay, 1, &slices);
    };
    if (resolve) {
        // Some drivers fail to resolve directly into a volume.
        if (staging) {
            const VkImageResolve region{ss, {sx, sy, 0}, {staging->aspect, 0, 0, zn}, {}, {copied_width, copied_height, 1}};
            vkCmdResolveImage(cur_->cmd, si.image, slay, staging->image, staging->layout, 1, &region);
            copy_staging_to_volume();
        } else {
            const VkImageResolve region{ss, {sx, sy, 0}, ds, {dx, dy, 0}, {copied_width, copied_height, 1}};
            vkCmdResolveImage(cur_->cmd, si.image, slay, di.image, dlay, 1, &region);
        }
    } else if (direct) {
        VkImageCopy r{};
        r.srcSubresource = ss, r.dstSubresource = ds;
        r.srcOffset = {sx, sy, sz}, r.dstOffset = {dx, dy, dz};
        r.extent = {copied_width, copied_height, ze};
        vkCmdCopyImage(cur_->cmd, si.image, slay, di.image, dlay, 1, &r);
    } else {
        VkImageBlit b{};
        b.srcSubresource = ss, b.dstSubresource = ds;
        b.srcOffsets[0] = {sx, sy, sz}, b.srcOffsets[1] = {sx + int32_t(sw), sy + int32_t(sh), sz + int32_t(ze)};
        b.dstOffsets[0] = {dx, dy, dz}, b.dstOffsets[1] = {dx + int32_t(dw), dy + int32_t(dh), dz + int32_t(ze)};
        // NVN_COPY_FLAGS_LINEAR_FILTER_BIT: a scaled copy filtered (a downsample's), where the format can be.
        const bool linear = (c.flags & 1) && !same_size && si.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                            (optimal_features(gpu_, si.format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
        const VkFilter filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        if (stage_source) {
            const VkImageSubresourceLayers layers{staging->aspect, 0, 0, zn};
            const VkImageCopy slices{ss, {sx, sy, sz}, layers, {}, {uint32_t(sw), uint32_t(sh), zn}};
            vkCmdCopyImage(cur_->cmd, si.image, slay, staging->image, staging->layout, 1, &slices);
            barrier(*staging, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            b.srcSubresource = layers;
            b.srcOffsets[0] = {}, b.srcOffsets[1] = {int32_t(sw), int32_t(sh), 1};
            vkCmdBlitImage(cur_->cmd, staging->image, staging->layout, di.image, dlay, 1, &b, filter);
        } else if (staging) {
            b.dstSubresource = {staging->aspect, 0, 0, zn};
            b.dstOffsets[0] = {}, b.dstOffsets[1] = {int32_t(dw), int32_t(dh), 1};
            vkCmdBlitImage(cur_->cmd, si.image, slay, staging->image, staging->layout, 1, &b, filter);
            copy_staging_to_volume();
        } else {
            vkCmdBlitImage(cur_->cmd, si.image, slay, di.image, dlay, 1, &b, filter);
        }
    }
    if (temporary) retire(*temporary);
    trace_event("copy", c.dst);
    ++stats_[kCopies];
    if (s != d) s->note_gpu_read(presents_seen_ + 1);
    note_target_write(*d, dl, c.dst_z, zn);
    if (!dl && !c.dst_z) mark_written(c.dst, *d);
}

// What a window texture is shown as: its stored values (an sRGB format's UNORM twin, which the display samples
// without decoding).
static VkFormat shown_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        default: return f;
    }
}

Rect scaled_present_crop(Rect crop, uint32_t guest_width, uint32_t guest_height,
                         uint32_t image_width, uint32_t image_height) {
    if (!crop.w || !crop.h || crop.x < 0 || crop.y < 0 ||
        uint32_t(crop.x) >= guest_width || uint32_t(crop.y) >= guest_height)
        return {0, 0, image_width, image_height};

    const auto scale_axis = [](uint32_t offset, uint32_t length, uint32_t guest, uint32_t image) {
        const uint32_t end = offset + std::min(length, guest - offset);
        const uint32_t start_px = uint32_t(uint64_t(offset) * image / guest);
        const uint32_t end_px = uint32_t(uint64_t(end) * image / guest);
        return std::pair{int32_t(start_px), std::max(1u, end_px - start_px)};
    };
    const auto [x, w] = scale_axis(uint32_t(crop.x), crop.w, guest_width, image_width);
    const auto [y, h] = scale_axis(uint32_t(crop.y), crop.h, guest_height, image_height);
    return {x, y, w, h};
}

// The view the window texture is shown by, or none where a copy is needed (see the top).
VkImageView Replayer::shown_as_it_is(GpuImage& img, const Rect& area) {
    if (copy_presents_ || img.samples != VK_SAMPLE_COUNT_1_BIT || img.levels != 1 || img.layers != 1 ||
        img.type != VK_IMAGE_TYPE_2D || !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || area.x || area.y ||
        area.w != img.width || area.h != img.height || fsr3_.generation || fsr3_.trace || store_->prebuild_progress().running)
        return VK_NULL_HANDLE;
    const VkFormat format = shown_format(img.format);
    if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_B8G8R8A8_UNORM) return VK_NULL_HANDLE;
    return present_view(img, format);
}

VkImageView Replayer::present_view(GpuImage& img, VkFormat format) {
    if (!img.shown_view) {
        auto usage = vk<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
        usage.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        auto info = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        info.pNext = &usage;
        info.image = img.image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (!(img.shown_view = image_view(info))) return VK_NULL_HANDLE;
        img.presented = true;
    }
    return img.shown_view;
}

// Whether what a draw puts on this window texture could be drawn on the screen itself: nothing has to have it in between.
bool Replayer::shows_directly(const Texture& window, TextureId picture) const {
    const GpuImage& img = window.gpu;
    const auto it = textures().find(picture);
    if (it == textures().end() || !it->second.gpu) return false;
    return (img.format == VK_FORMAT_R8G8B8A8_UNORM || img.format == VK_FORMAT_B8G8R8A8_UNORM) && img.samples == VK_SAMPLE_COUNT_1_BIT &&
           img.levels == 1 && img.layers == 1 && !fsr3_.generation && !fsr3_.trace && !store_->prebuild_progress().running &&
           (!g_present_filter || (g_filter_idle && g_filter_idle(it->second.gpu.width, it->second.gpu.height, img.height))) &&
           display_.enlarges_itself(img.width, img.height, float(img.width) / float(img.height), img.height);
}

// The picture's image goes to the display, the target gets the one that was shown two pictures ago.
bool Replayer::lend(TextureId picture) {
    const auto it = textures().find(picture);
    if (it == textures().end() || !it->second.gpu) return false;
    GpuImage &now = it->second.gpu, &old = shown_[shown_next_];
    const auto alike = [&] {
        return old && old.format == now.format && old.type == now.type && old.width == now.width && old.height == now.height && old.levels == 1 &&
               old.layers == 1 && old.samples == now.samples && old.usage == now.usage && old.flags == now.flags && old.open == now.open;
    };
    if (!alike()) {
        retire(old);
        old = make_image(now.format, now.aspect, it->second.desc.dim, now.width, now.height, 1, 1, 1, true, now.open);
        if (!alike()) return false;
    }
    std::swap(now, old);
    now.changed_levels = old.changed_levels = ~0u;
    old.presented = true;
    lent_ = picture, lent_from_ = shown_next_;
    return true;
}

void Replayer::give_back() {
    const auto it = textures().find(std::exchange(lent_, 0));
    if (it == textures().end() || !it->second.gpu || !shown_[lent_from_]) return;
    outside_pass();
    copy_levels(shown_[lent_from_], it->second.gpu, 1);
    ++stats_[kCopies];
}

bool Replayer::present(TextureId id, uint64_t ticket, uint64_t flip, Rect crop, bool may_hold) {
    flip_wait_ns_ = 0;
    static int failed = 0;
    if (lent_) give_back();
    bool direct = false, srgb = false;
    if (put_off_) {
        const auto window = textures().find(id);
        if (put_off_->window == id && window != textures().end() && shows_directly(window->second, put_off_->picture)) {
            const TextureDesc& d = window->second.desc;
            const GpuImage& img = window->second.gpu;
            const Rect area = scaled_present_crop(crop, d.width, d.height, img.width, img.height);
            direct = !area.x && !area.y && area.w == img.width && area.h == img.height && lend(put_off_->picture);
        }
        if (direct) srgb = put_off_->srgb, put_off_.reset(), ++stats_[kShownDirectly];
        else draw_put_off();
    }
    end_pass();
    Texture* t = use(id);
    if (!t || !(t->gpu.aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        note(failed, 10, "present of texture %llx: no colour image", static_cast<unsigned long long>(id));
        jittered_depth_ = 0;
        restore_fsr3_target();
        return false;
    }
    if (trace_on_ && (traced_ < 8 || (presents_seen_ & (presents_seen_ + 1)) == 0))
        qilin::host::note("render trace: present %llu of texture %llx: %llu draws into it since its last present",
                     static_cast<unsigned long long>(presents_seen_ + 1), static_cast<unsigned long long>(id),
                     static_cast<unsigned long long>(t->draws));
    ++presents_seen_;
    passes_->presented();
    jittered_depth_ = 0;
    t->draws = 0;
    if (profile_ns_) log_profile();
    GpuImage& src = t->gpu;
    GpuImage& dst = shown_[shown_next_];
    const VkFormat format = shown_format(src.format);
    // The window's crop (nvnWindowSetCrop), in the game's pixels (the image may be drawn larger: scaled to it) and
    // kept inside the texture: what is shown. None, or nothing left of it: all of it.
    const auto [cx, cy, cw, ch] = scaled_present_crop(crop, t->desc.width, t->desc.height, src.width, src.height);
    const VkImageView own_view = direct ? VK_NULL_HANDLE : shown_as_it_is(src, {cx, cy, cw, ch});
    VkImageView copied_view = dst.view;
    if (direct) {
        barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    } else if (own_view) {
        barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    } else {
        const bool resolve = src.samples != VK_SAMPLE_COUNT_1_BIT;
        // Vulkan requires matching formats for a resolve. The display still samples the stored bytes through UNORM.
        const VkFormat storage_format = resolve ? src.format : format;
        if (!dst || dst.width != cw || dst.height != ch || dst.format != storage_format) {
            retire(dst);  // (not the one shown now: that's the other)
            dst = make_image(storage_format, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, cw, ch, 1, 1, 1, false, false);
            dst.presented = true;
            if (!dst || !(dst.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
                note(failed, 10, "present: the display can't sample VkFormat %d", int(format));
                retire(dst);
                restore_fsr3_target();
                return false;
            }
        }
        copied_view = dst.format == format ? dst.view : present_view(dst, format);
        if (!copied_view) {
            restore_fsr3_target();
            return false;
        }
        queue_barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        queue_barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true, true);
        flush_barriers();
        VkImageCopy r{};
        r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.srcOffset = {cx, cy, 0};
        r.extent = {cw, ch, 1};
        if (!resolve) {
            vkCmdCopyImage(cur_->cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        } else {
            VkImageResolve rr{};
            rr.srcSubresource = rr.dstSubresource = r.srcSubresource;
            rr.srcOffset = r.srcOffset;
            rr.extent = r.extent;
            vkCmdResolveImage(cur_->cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rr);
        }
        draw_progress(dst);  // while pipelines are being built ahead (pipeline.cpp)
        barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
    record_dumps(presents_seen_);  // (this present's number)
    PresentFrame shown = own_view ? PresentFrame{src.image, own_view, src.width, src.height, format}
                                  : PresentFrame{dst.image, copied_view, dst.width, dst.height, format};
    if (direct) shown.format = dst.format;
    PresentFrame generated{};
    const auto pace = pacing::inputs();
    const float refresh = fsr3_.generation ? display_.refresh_rate() : 0;
    const bool insert_frame = refresh > 0 && pace.frame_rate > 0 && refresh + 0.5f >= 2.0f * float(pace.frame_rate);
    if ((insert_frame || (fsr3_.trace && !display_.sdl_window())) && generate_fsr3_frame(dst, shown)) {
        if (insert_frame) {
            const auto& pic = fsr3_generated_;
            generated = {pic.image, pic.view, pic.width, pic.height, pic.format};
            if (g_present_filter) generated = g_present_filter(cur_->cmd, generated);
        }
    }
    if (g_present_filter && !direct) shown = g_present_filter(cur_->cmd, shown);  // (FXAA, the area downscale: runtime/post)
    restore_fsr3_target();
    copy_recovery_target(id);
    cur_->flip = flip;
    submit_frame(ticket);
    if (generated.image) {
        const uint64_t half = uint64_t(0.5e9 / pace.frame_rate);
        if (flip > half && steady_ns() < flip - half) pacing::sleep_until(flip - half);
        display_.present_image(generated.image, generated.view, generated.width, generated.height,
                               float(cw) / float(ch), generated.height);
        if (fsr3_.trace && presents_seen_ % 120 == 1)
            qilin::host::note("fsr3: presented interpolated frame at base %g FPS on a %g Hz display",
                         double(pace.frame_rate), double(refresh));
    }
    // Keep generated and game frames half a period apart even on a faster FIFO swapchain.
    const bool at_flip = generated.image || inbox().present_at_flip.load(std::memory_order_relaxed);
    HeldPresent p;
    p.shown = shown;
    p.aspect = float(cw) / float(ch);  // (the frame's shape stays the game's: a filter may shrink each axis on its own)
    p.flip = at_flip ? flip : 0;
    p.frame = presents_seen_;
    p.ticket = ticket;
    p.since = steady_ns();
    p.own_view = own_view != VK_NULL_HANDLE;
    if (direct) p.enlarged = {cw, ch, srgb};
    if (may_hold) held_present_ = p;
    if (may_hold && !generated.image && !held_due(0)) return true;
    held_present_.reset();
    if (p.flip > steady_ns()) pacing::sleep_until(p.flip);
    flip_wait_ns_ = steady_ns() - p.since;
    return show(p);
}

// Whether the held picture's time has come, after waiting for that `wait_us` at most.
bool Replayer::held_due(uint32_t wait_us) {
    const uint64_t flip = held_present_->flip, now = steady_ns(), wait = uint64_t{wait_us} * 1000;
    if (flip > now) {
        if (flip - now > wait) return false;
        pacing::sleep_until(flip);
        wait_us = 0;
    }
    return display_.last_picture_shown(wait_us);
}

void Replayer::wait_for_present(uint32_t max_wait_us) {
    Inbox& in = inbox();
    const uint64_t now = steady_ns(), flip = held_present_->flip;
    if (flip <= now) return void(held_due(max_wait_us));
    // (How long the frame takes the GPU decides when the next begins: seen as it ends.)
    if (pacing::late_start() && busy()) return wait_for_gpu(uint32_t(std::min<uint64_t>(max_wait_us, (flip - now) / 1000)));
    if (flip - now <= uint64_t{max_wait_us} * 1000) return pacing::sleep_until(flip);
    std::unique_lock lock(in.mutex);
    if (in.held() && busy()) {
        lock.unlock();
        return wait_for_gpu(max_wait_us);
    }
    in.work_ready.wait_for(lock, std::chrono::microseconds(max_wait_us), [&] { return in.held() && busy(); });
}

void Replayer::show_held() {
    const HeldPresent p = *held_present_;
    held_present_.reset();
    const uint64_t t0 = steady_ns();
    bool shown;
    try {
        shown = show(p);
    } catch (...) {
        present_replayed(p.ticket, false);
        throw;
    }
    if (timing_->on()) {
        const uint64_t t1 = steady_ns();
        timing_->add_present(p.frame, t1 - t0);
        timing_->presented(p.frame, t1, p.game);
    }
    present_replayed(p.ticket, shown);
}

void Replayer::abandon_held_present() {
    if (!held_present_) return;
    present_replayed(held_present_->ticket, false);
    held_present_.reset();
}

bool Replayer::show(const HeldPresent& p) {
    const PresentFrame& shown = p.shown;
    const bool accepted = display_.present_image(shown.image, shown.view, shown.width, shown.height, p.aspect,
                                                 p.enlarged.height ? p.enlarged.height : shown.height, p.enlarged);
    // The rejected source may have no view, and the next replay can overwrite it.
    last_shown_ = accepted ? shown : PresentFrame{};
    last_enlarged_ = accepted ? p.enlarged : qilin::host::Enlarged{};
    store_->end_frame();
    if (accepted) {
        const uint64_t count = inbox().presents.fetch_add(1, std::memory_order_release) + 1;
        if (stats_on_ && (count & (count - 1)) == 0) log_stats(count);
        if (memstats_every_ && count % memstats_every_ == 0) log_memstats(count);
    }
    if (!p.own_view) shown_next_ ^= 1;
    marked_.clear();
    inputs_dumped_.clear(), input_draws_ = 0;
    if (!pending_dumps_.empty()) write_dumps();
    return accepted;
}

Screenshot Replayer::screenshot() const {
    PresentFrame frame = last_shown_;
    if (!frame.image) return {};
    if (last_enlarged_.width) {  // as the window texture would have it
        const qilin::host::Image& made = display_.enlarge(frame.image, frame.view, last_enlarged_);
        frame = {made.image, made.view, made.width, made.height, made.format};
    }
    const bool bgra = frame.format == VK_FORMAT_B8G8R8A8_UNORM || frame.format == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgra && frame.format != VK_FORMAT_R8G8B8A8_UNORM && frame.format != VK_FORMAT_R8G8B8A8_SRGB)
        return {};
    auto rgba = qilin::host::read_image(gpu_, {.image = frame.image, .format = frame.format, .width = frame.width,
                                              .height = frame.height});
    if (bgra) {
        for (size_t i = 0; i < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
    }
    return {frame.width, frame.height, std::move(rgba)};
}

Screenshot Replayer::picture_between() const {
    const GpuImage& img = fsr3_generated_;
    if (!img || fsr3_last_generated_ != presents_seen_) return {};
    return {img.width, img.height, qilin::host::read_image(gpu_, {.image = img.image, .format = img.format, .width = img.width, .height = img.height})};
}

}  // namespace nx::render::detail

namespace nx::render {

using namespace detail;

// ---- the interface ----------------------------------------------------------------------------------------------

void create_texture(TextureId id, const TextureDesc& desc) {
    texture_ahead().want(id, desc);
    post(CreateWork{id, desc});
}
void replace_texture_backings(std::span<const TextureCreation> textures) {
    if (textures.empty()) return;
    Inbox& in = inbox();
    const std::lock_guard lock(in.mutex);
    in.reserve_work(2 * textures.size());
    for (const auto& [id, desc] : textures) {
        texture_ahead().want(id, desc);
        in.enqueue(CreateWork{id, desc});
        if (desc.memory && desc.render_target && !desc.window) in.enqueue(WrittenWork{id});
    }
}
void destroy_texture(TextureId id) {
    texture_ahead().forget(id);
    post(DestroyWork{id});
}
void texture_written(TextureId id) {
    texture_ahead().written(id);
    post(WrittenWork{id});
}
void memory_leaving(uint64_t addr, uint64_t size) {
    if (!size) return;
    texture_ahead().leave_memory(reinterpret_cast<const uint8_t*>(addr), size);
    Inbox& in = inbox();
    const std::lock_guard lock(in.mutex);
    in.retire_detached_texture_memory(addr, size);
}

void submit(std::span<const std::shared_ptr<const CommandList>> lists) {
    submit(std::vector<std::shared_ptr<const CommandList>>(lists.begin(), lists.end()));
}

void submit(std::vector<std::shared_ptr<const CommandList>>&& lists) {
    SubmitWork work{std::move(lists), {}};
    for (const auto& list : work.lists)
        if (list) append_stretches(*list, work.stretches);
    post(std::move(work));
}

void set_present_at_flip(bool on) { inbox().present_at_flip.store(on, std::memory_order_relaxed); }
void flipped(uint64_t ns) { inbox().flipped_ns.store(ns, std::memory_order_relaxed); }

void present(TextureId texture, uint64_t flip, Rect crop) {
    Inbox& in = inbox();
    GameTimes game;
    game.posted_ns = steady_ns();
    game.flipped_ns = in.flipped_ns.load(std::memory_order_relaxed);
    game.ahead_ns = in.ahead_ns.exchange(0, std::memory_order_relaxed);
    game.sync_ns = in.sync_ns.exchange(0, std::memory_order_relaxed);
    game.syncs = in.syncs.exchange(0, std::memory_order_relaxed);
    std::unique_lock lock(in.mutex);
    in.enqueue(PresentWork{texture, game, flip, crop});
    const uint64_t mine = ++in.presents_posted;
    const uint64_t attachment = in.attachment_epoch;
    const uint32_t ahead = in.frames_ahead;
    if (std::this_thread::get_id() == in.main_thread) return;
    const auto ready = [&] {
        return !in.attached || in.attachment_epoch != attachment || in.presents_replayed >= mine ||
               mine - in.presents_replayed <= std::max(ahead, in.frames_ahead);
    };
    if (ready()) return;
    const uint64_t t0 = steady_ns();
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::pictures);
    in.done.wait(lock, ready);
    in.ahead_ns.fetch_add(steady_ns() - t0, std::memory_order_relaxed);
}

void set_one_step(bool on) { inbox().one_step.store(on, std::memory_order_relaxed); }
void set_read_in_place(bool on) { inbox().read_in_place.store(on, std::memory_order_relaxed); }

void set_anisotropy(float max_anisotropy) {
    const float value = std::isnan(max_anisotropy) ? 1.0f : std::clamp(max_anisotropy, 1.0f, 16.0f);
    inbox().anisotropy.store(value, std::memory_order_relaxed);
}

void set_present_filter(PresentFilter filter, FilterIdle idle) {
    g_present_filter = std::move(filter), g_filter_idle = std::move(idle);
}
void set_view_retired(ViewRetired hook) { g_view_retired = std::move(hook); }

void set_frames_ahead(uint32_t frames) {
    Inbox& in = inbox();
    const uint32_t limit = std::clamp<uint32_t>(frames, 1, 3);
    bool increased;
    {
        const std::lock_guard lock(in.mutex);
        increased = limit > in.frames_ahead;
        in.frames_ahead = limit;
    }
    if (increased) in.done.notify_all();
}

void finish() { finish_to(UINT64_MAX); }

uint64_t fence() {
    Inbox& in = inbox();
    std::lock_guard lock(in.mutex);
    return in.queued;
}

void finish_to(uint64_t point) {
    Inbox& in = inbox();
    std::unique_lock lock(in.mutex);
    if (!in.attached) return;  // nothing can be replayed yet
    if (std::this_thread::get_id() == in.main_thread) {
        const uint64_t target = std::min(point, in.queued);
        if (point != UINT64_MAX) {
            if (in.completed >= target) return;
            lock.unlock();
            g_replayer->finish_through(target);
            return;
        }
        lock.unlock();
        g_replayer->pump();
        g_replayer->flush();
        g_replayer->wait_all();
        return;
    }
    const uint64_t target = std::min(point, in.queued);
    in.syncs.fetch_add(1, std::memory_order_relaxed);
    if (in.completed >= target) return;
    const uint64_t t0 = steady_ns();
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::gpu);
    const uint64_t attachment = in.attachment_epoch;
    in.wait_targets.insert(std::ranges::lower_bound(in.wait_targets, target), target);
    in.work_ready.notify_one();
    in.done.wait(lock, [&] { return in.completed >= target || in.attachment_epoch != attachment; });
    if (in.attachment_epoch == attachment)
        in.wait_targets.erase(std::ranges::lower_bound(in.wait_targets, target));
    in.sync_ns.fetch_add(steady_ns() - t0, std::memory_order_relaxed);
}

void create_program(ProgramId id, std::span<const ShaderStage> stages) {
    std::vector<ShaderStage> v(stages.begin(), stages.end());
    if (v.empty()) v.push_back({});  // (no stages: a program that draws nothing, not a destroy)
    post(ProgramWork{id, std::move(v)});
}
void destroy_program(ProgramId id) { post(DestroyProgramWork{id}); }
void register_texture(uint64_t pool, uint32_t index, TextureId texture, const TextureView& view) {
    post(TextureEntryWork{pool, index, texture, view});
}
void register_sampler(uint64_t pool, uint32_t index, const SamplerDesc& sampler) {
    post(SamplerEntryWork{pool, index, sampler});
}
void set_address_resolver(const uint8_t* (*resolve)(uint64_t)) { inbox().resolve = resolve; }
void set_window_origin(uint32_t nvn_mode) { inbox().window_origin = nvn_mode; }
void set_depth_mode(uint32_t nvn_mode) { inbox().depth_mode = nvn_mode; }

uint64_t presented() { return inbox().presents.load(std::memory_order_acquire); }

PresentStatus last_present() {
    Inbox& in = inbox();
    std::lock_guard lock(in.mutex);
    return {in.presents_replayed, in.last_present_has_image};
}

Screenshot picture_between() { return g_replayer ? g_replayer->picture_between() : Screenshot{}; }
Screenshot screenshot() { return g_replayer ? g_replayer->screenshot() : Screenshot{}; }
void break_timing_interval() { if (g_replayer) g_replayer->break_timing_interval(); }
FrameCost frame_cost(bool wanted) { return g_replayer ? g_replayer->frame_cost(wanted) : FrameCost{}; }
void forget_pipelines() { if (g_replayer) g_replayer->forget_pipelines(); }

namespace {
const void *g_keep_from = nullptr, *g_keep_to = nullptr;  // set_keep_buffers
}
void attach(qilin::host::Display& display, std::string_view timing) {
    if (g_replayer) detach();
    g_replayer = new Replayer(display, timing);
    g_replayer->keep_buffers(g_keep_from, g_keep_to);
    Inbox& in = inbox();
    std::lock_guard lock(in.mutex);
    in.discard_retired_texture_backing();
    in.main_thread = std::this_thread::get_id();
    in.attached = true;
}

void pump() {
    if (g_replayer) g_replayer->pump();
}

void pump_wait(uint32_t max_wait_us) {
    if (!g_replayer) return;
    Inbox& in = inbox();
    uint32_t gpu_wait = 0;  // a finish() waits and there is nothing to replay: only the GPU can let it go
    if (g_replayer->holds_present()) {
        // The picture's time first, a millisecond of it at a time; a finish() that waits hears of the GPU's in between.
        const qilin::rt::Waiting waiting(qilin::rt::WaitFor::pace);
        g_replayer->wait_for_present(std::min(max_wait_us, 1000u));
    } else {
        // With GPU work in flight, wake often enough to see it done (finish() callers wait on that).
        std::unique_lock lock(in.mutex);
        const bool already_waiting = in.held();
        const uint32_t wait = g_replayer->wait_for_work_us(max_wait_us, already_waiting);
        if (wait && already_waiting && !in.has_ready_work() && g_replayer->busy()) gpu_wait = std::min(wait, 1000u);
        else if (wait) {
            const qilin::rt::Waiting waiting(qilin::rt::WaitFor::work);
            in.work_ready.wait_for(lock, std::chrono::microseconds(wait), [&] {
                return in.has_ready_work() ||
                       (!already_waiting && in.held() && (g_replayer->has_unsubmitted_work() || g_replayer->busy()));
            });
        }
    }
    if (gpu_wait) {
        const qilin::rt::Waiting waiting(qilin::rt::WaitFor::gpu);
        g_replayer->wait_for_gpu(gpu_wait);
    }
    g_replayer->pump(true);
}

void set_keep_buffers(const void* from, const void* to) {
    g_keep_from = from, g_keep_to = to;
    if (g_replayer) g_replayer->keep_buffers(from, to);
}

uint64_t kept_buffers() { return g_replayer ? g_replayer->kept_count() : 0; }

void detach(bool lost) {
    if (!g_replayer) return;
    g_replayer->abandon_held_present();
    if (lost) g_replayer->device_lost();
    delete g_replayer;
    g_replayer = nullptr;
    Inbox& in = inbox();
    std::lock_guard lock(in.mutex);
    in.disconnect();
}

void release_unused() {
    if (g_replayer) g_replayer->make_room();
}

uint64_t live_images() {
    uint64_t n = 0;
    for (const auto& [id, t] : textures()) n += t.gpu ? 1 : 0;
    return n;
}

}  // namespace nx::render
