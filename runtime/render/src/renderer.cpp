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
// A present copies the window texture into one of two images of the renderer's own (the UNORM form of an sRGB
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
#include "qilin/rt/options.hpp"
#include "render_internal.hpp"
#include "replayer.hpp"
#include "scene_motion.hpp"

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
    std::fputs("render: ", stderr);
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
}

// Never destroyed: game threads can still call in while statics are torn down.
Inbox& inbox() {
    static Inbox* in = new Inbox;
    return *in;
}

void Inbox::enqueue(Work&& item) {
    const bool wake = work.empty();
    work.push_back(std::move(item));
    ++queued;
    if (wake) work_ready.notify_one();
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

namespace {

Replayer* g_replayer = nullptr;  // main thread only
PresentFilter g_present_filter;   // set_present_filter (main thread only)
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
            std::fprintf(stderr, "render diagnostics: %s rejected entry '%.*s'\n",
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

Replayer::Replayer(qilin::host::Display& display, std::string_view timing)
    : display_(display), gpu_(display.gpu()),
      guest_copy_alignment_(std::max<VkDeviceSize>({gpu_.properties.limits.minUniformBufferOffsetAlignment,
                                                   gpu_.properties.limits.minStorageBufferOffsetAlignment,
                                                   gpu_.properties.limits.minTexelBufferOffsetAlignment, 16})) {
    configure(gpu_.physical, gpu_.bc, gpu_.astc_ldr);
    memory_ = std::make_unique<MemoryPool>(gpu_);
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
    auto pci = vk<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = gpu_.family;
    check(vkCreateCommandPool(gpu_.device, &pci, nullptr, &pool_), "vkCreateCommandPool");
    for (Frame& f : frames_) {
        auto cai = vk<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        cai.commandPool = pool_;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(gpu_.device, &cai, &f.cmd), "vkAllocateCommandBuffers");
        auto fci = vk<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        check(vkCreateFence(gpu_.device, &fci, nullptr, &f.fence), "vkCreateFence");
    }
    store_ = std::make_unique<PipelineStore>(gpu_, effective_pipeline_options());
    dyn_.set_caps(store_->caps());
    attach_store(store_.get());
    timing_ = std::make_unique<FrameTiming>(gpu_, frames_.size(), timing);
}

Replayer::~Replayer() {
    flush();
    wait_all();
    for (auto& dump : pending_dumps_) dump.buffer.destroy(gpu_);
    display_.release_present_image();
    for (auto& [id, t] : textures()) {
        destroy_image(t.gpu);
        t.dirty = t.uploadable;  // made again, from guest memory, after the next attach
        t.image_unsupported = false;
    }
    for (GpuImage& img : shown_) destroy_image(img);
    if (fsr3_fg_checked_) qilin::host::fsr3_fg_shutdown();
    if (fsr3_initialized_) qilin::host::fsr3_upscale_shutdown();
    for (GpuImage* img : {&fsr3_input_, &fsr3_output_, &fsr3_hudless_, &fsr3_generated_, &fsr3_original_, &fsr3_composite_})
        destroy_image(*img);
    for (auto& [id, t] : feedback_copies_) destroy_image(t.gpu);
    feedback_copies_.clear();
    destroy_pipeline_objects();
    for (Frame& f : frames_) {
        for (std::vector<PoolBuffer>* v : {&f.chunks, &f.staging, &f.staging_spare, &f.big, &f.big_spare})
            for (PoolBuffer& b : *v) memory_->destroy(b);
        for (VkSampler sm : f.retired_samplers) vkDestroySampler(gpu_.device, sm, nullptr);
        for (VkDescriptorPool dp : f.pools) vkDestroyDescriptorPool(gpu_.device, dp, nullptr);
        vkDestroyFence(gpu_.device, f.fence, nullptr);
    }
    vkDestroyCommandPool(gpu_.device, pool_, nullptr);
}

// The frames before finished, and what only waits for reuse given back: images retired, spare buffers.
void Replayer::make_room() {
    wait_all();
    for (Frame& f : frames_) {
        if (&f == cur_) continue;  // (being recorded: its spares are small beside the rest)
        for (std::vector<PoolBuffer>* spare : {&f.staging_spare, &f.big_spare}) {
            for (PoolBuffer& b : *spare) memory_->destroy(b);
            spare->clear();
        }
    }
}

// Graphics memory another program has filled for a moment, or that a resolution just changed still holds twice: room
// made, and tried again for up to three seconds, before the game ends with the reason.
template <class Make>
void Replayer::with_room(const Make& make, const char* what) {
    VkResult r = make();
    for (int k = 0; qilin::host::out_of_memory(r) && k < 60; ++k) {
        if (!k) {
            static int said = 0;
            note(said, 5, "%s: no graphics memory just now: trying again for 3 seconds", what);
            make_room();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        r = make();
    }
    check(r, what);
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
    check(vkResetCommandBuffer(f.cmd, 0), "vkResetCommandBuffer");
    auto bi = vk<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(f.cmd, &bi), "vkBeginCommandBuffer");
    timing_->begin(f.cmd, size_t(&f - frames_.data()), presents_seen_ + 1);
    f.graphics_pipeline = VK_NULL_HANDLE;
    f.compute_pipeline = VK_NULL_HANDLE;
    f.graphics_descriptors.program_generation = f.compute_descriptors.program_generation = 0;
    f.graphics_descriptors.bound = f.compute_descriptors.bound = false;
    f.support = {};
    f.storage_uniforms = {};
    f.texture_uniforms = {};
    cur_ = &f;
    dyn_.invalidate();  // a new command buffer holds no dynamic state
    if (!builtins_made_) make_builtins();
}

void Replayer::bind_pipeline(VkPipelineBindPoint point, VkPipeline pipeline) {
    VkPipeline& bound = point == VK_PIPELINE_BIND_POINT_GRAPHICS ? cur_->graphics_pipeline : cur_->compute_pipeline;
    if (bound == pipeline) return;
    vkCmdBindPipeline(cur_->cmd, point, pipeline);
    bound = pipeline;
}

void Replayer::mark_written(TextureId id, Texture& t) {
    if (!t.desc.cpu_visible || !cur_ || t.readback_queued) return;
    cur_->readback.push_back({id, t.gpu.image});
    t.readback_queued = true;
}

void Replayer::copy_back_targets() {
    Frame& f = *cur_;
    std::ranges::sort(f.readback, {}, &Frame::Readback::id);
    for (const auto& [id, image] : f.readback) {
        const auto it = textures().find(id);
        if (it == textures().end() || it->second.gpu.image != image) continue;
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
        Frame::TargetBack back{id, t.gpu.image, const_cast<uint8_t*>(d.memory), d.storage_size, nullptr,
                               nx::gpu::Surface{d.width, d.height, 1, t.format.bytes, d.block_height_log2, 0}, d.stride};
        const uint64_t need = d.stride ? uint64_t(d.stride) * (d.height - 1) + row : nx::gpu::block_linear_size(back.surface);
        if (need > d.storage_size || (d.stride && d.stride < row)) continue;
        PoolBuffer staging = spare_buffer(f.staging_spare, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        if (!staging.mapped) {
            memory_->destroy(staging);
            continue;
        }
        barrier(t.gpu, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {d.width, d.height, 1};
        vkCmdCopyImageToBuffer(f.cmd, t.gpu.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1, &region);
        back.data = static_cast<const uint8_t*>(staging.mapped);
        f.staging.push_back(staging);
        f.target_backs.push_back(back);
    }
    f.readback.clear();
}

void Replayer::submit_frame(uint64_t ticket) {
    end_pass();
    Frame& f = *cur_;
    copy_back_targets();
    if (!f.write_backs.empty() || !f.target_backs.empty() || f.camera_motion_probe) {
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
    f.ticket = ticket;
    cur_ticket_ = ticket, open_work_ = 0;
    next_frame_ = (next_frame_ + 1) % frames_.size();
    cur_ = nullptr;
}

void Replayer::reap(Frame& f) {
    timing_->reaped(size_t(&f - frames_.data()));
    if (f.camera_motion_probe) report_camera_motion(f);
    // What the shaders wrote, into guest memory before anyone waiting on the frame goes on (in recorded order).
    for (const Frame::WriteBack& w : f.write_backs) std::memcpy(w.guest, w.data, w.size);
    f.write_backs.clear();
    for (const Frame::TargetBack& b : f.target_backs) {
        // Destroyed, made again or its memory moved since the copy: that memory may be something else's now.
        const auto it = textures().find(b.id);
        if (it == textures().end() || it->second.desc.memory != b.guest || it->second.gpu.image != b.image) continue;
        const uint64_t row = uint64_t(b.surface.width) * b.surface.bytes_per_element;
        if (b.stride == row)
            std::memcpy(b.guest, b.data, size_t(row * b.surface.height));
        else if (b.stride)
            for (uint32_t y = 0; y < b.surface.height; ++y) std::memcpy(b.guest + uint64_t(y) * b.stride, b.data + y * row, row);
        else
            nx::gpu::swizzle({b.data, size_t(row * b.surface.height)}, {b.guest, size_t(b.guest_size)}, b.surface);
    }
    f.target_backs.clear();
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
    for (PoolBuffer& b : f.big_spare) memory_->destroy(b);
    f.big_spare = std::move(f.big);
    f.big.clear();
    for (VkSampler sm : f.retired_samplers) destroy_sampler(sm);
    f.retired_samplers.clear();
    // The upload chunks a spike made go once the slot's recent uses have needed fewer (bounded.hpp).
    const size_t used_chunks = std::min(f.chunks.size(), f.chunk + (f.chunk_used ? 1 : 0));
    for (const size_t keep = f.chunk_trim.keep(used_chunks, f.chunks.size()); f.chunks.size() > keep;) {
        memory_->destroy(f.chunks.back());
        f.chunks.pop_back();
    }
    f.chunk = 0, f.chunk_used = 0;
    for (VkDescriptorPool dp : f.pools) vkResetDescriptorPool(gpu_.device, dp, 0);
    f.pool = 0;
    f.copied.clear();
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
void Replayer::wait_fence(Frame& f) { qilin::host::wait_fence(gpu_.device, f.fence, "a frame"); }

// Frames complete in the order they were submitted (one queue): oldest first.
void Replayer::reap_finished(bool wait) {
    for (size_t k = 0; k < frames_.size(); ++k) {
        Frame& f = frames_[(next_frame_ + k) % frames_.size()];
        if (!f.pending) continue;
        if (wait) {
            wait_fence(f);
        } else {
            const VkResult status = vkGetFenceStatus(gpu_.device, f.fence);
            if (status == VK_NOT_READY) return;
            check(status, "vkGetFenceStatus");
        }
        reap(f);
    }
}

void Replayer::wait_all() { reap_finished(true); }

void Replayer::log_stats(uint64_t presents) {
    static constexpr const char* kNames[kStatCount] = {
        "draws", "drawn", "no-program", "invalid-program", "unsupported-stage", "no-vertex-stage", "no-targets",
        "empty-viewport", "empty-scissor", "no-pipeline", "pipeline-building", "passes", "clears", "copies", "dispatches", "uploads",
        "guest-writes-ignored"};
    std::string line;
    for (uint32_t k = 0; k < kStatCount; ++k)
        if (stats_[k]) line += " " + std::string(kNames[k]) + "=" + std::to_string(stats_[k]);
    std::fprintf(stderr, "render stats @%llu:%s\n", static_cast<unsigned long long>(presents), line.c_str());
    stats_ = {};
}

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
    return busy() ? std::min(max_wait_us, waiting ? 100u : 500u) : max_wait_us;
}

void Replayer::pump() {
    reap_finished(false);
    store_->tick();
    Inbox& in = inbox();
    std::vector<Work> work;
    uint64_t last = 0;
    {
        std::lock_guard lock(in.mutex);
        if (!in.work.empty()) {
            replay_work_.swap(in.work);
            work.swap(replay_work_);
            last = in.queued;
        }
    }
    if (!work.empty()) {
        const uint64_t first = last - work.size() + 1;
        if (timing_->on()) {
            for (size_t k = 0; k < work.size(); ++k) {
                const uint64_t frame = presents_seen_ + 1, t0 = steady_ns();
                run(work[k], first + k);
                const uint64_t t1 = steady_ns();
                if (const auto* p = std::get_if<PresentWork>(&work[k])) {
                    timing_->add_present(frame, t1 - t0 - std::min(t1 - t0, flip_wait_ns_));
                    if (presents_seen_ + 1 != frame) timing_->presented(frame, t1, p->game);
                } else {
                    timing_->add_replay(frame, t1 - t0);
                    cost_ns_[kCostCount] += t1 - t0;
                }
            }
        } else if (profile_ns_) {
            for (size_t k = 0; k < work.size(); ++k) {
                const uint64_t t0 = steady_ns();
                run(work[k], first + k);
                cost_ns_[kCostCount] += steady_ns() - t0;
            }
        } else {
            for (size_t k = 0; k < work.size(); ++k) run(work[k], first + k);
        }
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
        waiting = in.waiting > 0;
    }
    // The open command buffer goes to the GPU at the next present, or now if a thread waits for its work, or once it
    // has been open a while (loading screens present seldom): one submission a frame, not one a pump.
    // The waiting thread is let go when its work is seen done: the main thread polls the fences (pump_wait) and
    // goes on replaying meanwhile, rather than stopping for the GPU.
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
        std::fprintf(stderr, "render profile @%llu: replay %.2f ms%s, the rest %.2f\n",
                     static_cast<unsigned long long>(presents_seen_), double(cost_ns_[kCostCount]) / 1e6, line.c_str(),
                     double(cost_ns_[kCostCount] - std::min(named, cost_ns_[kCostCount])) / 1e6);
    }
    cost_ns_ = {};
    cost_n_ = {};
}

void Replayer::flush() {
    if (cur_ && has_unsubmitted_work()) submit_frame(open_work_);
}

// ---- images -----------------------------------------------------------------------------------------------------

GpuImage Replayer::make_image(VkFormat format, VkImageAspectFlags aspect, Dim dim, uint32_t width, uint32_t height,
                              uint32_t depth, uint32_t levels, uint32_t samples, bool want_attachment) {
    const CostScope cost(*this, kCostImage);
    GpuImage img;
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

    const VkFormatFeatureFlags features = optimal_features(gpu_, format);
    img.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) img.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    // Shaders may write any texture with a format that allows it (NVN's image flag isn't known here).
    if ((features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && img.samples == VK_SAMPLE_COUNT_1_BIT)
        img.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    // A 3D texture is drawn into a slice at a time (NVN's view of one layer; the game's volumes, eight slices drawn
    // by one pass): a 2D view of a slice, which the image allows only when made 2D-array compatible.
    if (want_attachment) {
        const bool color = aspect & VK_IMAGE_ASPECT_COLOR_BIT;
        if (color && (features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
            img.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (!color && !is3d && (features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            img.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    auto ici = vk<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ici.imageType = is3d ? VK_IMAGE_TYPE_3D : is1d ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    // NVN samples a 2D array as a cube through a texture view (the ambient cubes are arrays of six), so any square
    // array of six layers or more can be one.
    if ((dim == Dim::Cube || dim == Dim::CubeArray || dim == Dim::D2Array) && img.width == img.height &&
        img.layers >= 6)
        ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (is3d && (img.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    // Texture views may read a colour texture in another format of its size (sRGB and UNORM, say).
    if (aspect == VK_IMAGE_ASPECT_COLOR_BIT) ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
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

    with_room([&] { return memory_->bind_image(img.image, img.usage, img.memory); }, "vkAllocateMemory (an image)");
    img.bytes = img.memory.size;
    img.heap = gpu_.memory.memoryTypes[img.memory.type].heapIndex;

    auto vci = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    vci.image = img.image;
    vci.viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D : is1d ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {aspect, 0, 1, 0, 1};
    check(vkCreateImageView(gpu_.device, &vci, nullptr, &img.view), "vkCreateImageView");
    return img;
}

void Replayer::destroy_image(GpuImage& img) {
    if (img.presented && img.image) display_.release_present_image(img.image);
    if (img.presented && img.view && g_view_retired) g_view_retired(img.view);
    for (auto& [key, v] : img.views) vkDestroyImageView(gpu_.device, v, nullptr);
    if (img.view) vkDestroyImageView(gpu_.device, img.view, nullptr);
    if (img.image) vkDestroyImage(gpu_.device, img.image, nullptr);
    memory_->free(img.memory);
    img = {};
}

// Destroyed once the GPU is done with the work recorded so far.
void Replayer::retire(GpuImage& img) {
    if (img) cur_->retired.push_back(std::move(img));
    img = {};
}

// Every level and layer to `to`, after all earlier work (and before all later work) on the queue.
void Replayer::barrier(GpuImage& img, VkImageLayout to) {
    auto b = vk<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = img.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    auto d = vk<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cur_->cmd, &d);
    img.layout = to;
}

Texture* Replayer::use(TextureId id) {
    if (!id) return nullptr;
    auto it = textures().find(id);
    if (it == textures().end()) {
        static int unknown = 0;
        note(unknown, 10, "texture %llx used but never created", static_cast<unsigned long long>(id));
        return nullptr;
    }
    Texture& t = it->second;
    if (t.image_unsupported) return nullptr;
    if (!t.gpu) {
        const TextureDesc& d = t.desc;
        if (d.dim == Dim::Buffer) {
            static int buffers = 0;
            note(buffers, 5, "buffer texture %llx: not replayed", static_cast<unsigned long long>(id));
            return nullptr;
        }
        const bool attachment = true;  // the game can draw into any texture it has a view of
        VkFormat format = t.format.vk;
        t.gpu = make_image(format, t.format.aspect, d.dim, d.width, d.height, d.depth, d.levels, d.samples, attachment);
        if (!t.gpu && (format = fallback_format(t.format.vk)) != VK_FORMAT_UNDEFINED)
            t.gpu = make_image(format, t.format.aspect, d.dim, d.width, d.height, d.depth, d.levels, d.samples, attachment);
        t.uploadable = t.gpu && format == t.format.vk && t.format.upload &&
                       t.gpu.samples == VK_SAMPLE_COUNT_1_BIT && (t.gpu.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        if (!t.gpu) {
            static int failed = 0;
            note(failed, 10, "texture %llx: the device has no image of NVN format 0x%x (%ux%u): RGBA8 instead",
                 static_cast<unsigned long long>(id), d.nvn_format, d.width, d.height);
            t.gpu = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, d.dim, d.width, d.height, d.depth,
                               d.levels, 1, attachment);
            if (!t.gpu) {
                t.image_unsupported = true;
                return nullptr;
            }
        }
        if (!t.dirty || !t.uploadable) zero_image(t.gpu);
    }
    if (t.dirty) upload(t);
    return &t;
}

// A new image holds whatever its memory held before (another image's texels: images share MemoryPool blocks), so
// a target the game reads before drawing all of it (one an effect accumulates into, say) would read that, and
// differ from run to run. Zeros instead, as fresh guest memory reads. Images with guest texels get theirs by an
// upload; those that can't be drawn into (compressed formats) are only ever uploaded.
void Replayer::zero_image(GpuImage& img) {
    const bool depth = (img.aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
    const VkImageUsageFlags attachment =
        depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (!(img.usage & attachment) || !(img.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return;
    end_pass();
    barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageSubresourceRange range{img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (depth) {
        const VkClearDepthStencilValue zero{0.0f, 0};
        vkCmdClearDepthStencilImage(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    } else {
        const VkClearColorValue zero{};
        vkCmdClearColorImage(cur_->cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    }
}

void Replayer::upload(Texture& t) {
    const CostScope cost(*this, kCostUpload);
    t.dirty = false;
    if (!t.uploadable) return;
    ++stats_[kUploads];
    LinearData data;
    if (!linear_data(t.desc, t.format, data)) {
        static int short_storage = 0;
        note(short_storage, 10, "texture of NVN format 0x%x (%ux%u): its storage is missing or too small",
             t.desc.nvn_format, t.desc.width, t.desc.height);
        return;
    }
    std::erase_if(data.regions, [&](const VkBufferImageCopy& r) {
        return r.imageSubresource.mipLevel >= t.gpu.levels || r.imageSubresource.layerCount > t.gpu.layers;
    });
    if (data.regions.empty()) return;
    // Staged in the frame's upload memory (no buffer and allocation of its own), at an offset that is a multiple of
    // every texel and block size (1 to 16 bytes, 3, 6 and 12 included) and of 4, as copies need.
    const Slice staging = upload_memory(data.bytes.size(), 192);
    std::memcpy(staging.data, data.bytes.data(), data.bytes.size());
    for (VkBufferImageCopy& r : data.regions) r.bufferOffset += staging.offset;
    barrier(t.gpu, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cur_->cmd, staging.buffer, t.gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<uint32_t>(data.regions.size()), data.regions.data());
}

// ---- replay -----------------------------------------------------------------------------------------------------

void Replayer::run(const Work& w, uint64_t ticket) {
    if (!cur_) begin_frame();
    std::visit(Overloaded{
                   [&](const CreateWork& c) {
                       Texture& t = textures()[c.id];
                       if (t.gpu) {  // the guest made a new texture at the same address without destroying the old
                           end_pass();
                           retire(t.gpu);
                       }
                       t = {};
                       t.desc = c.desc;
                       t.format = host_format(c.desc.nvn_format);
                       // Render targets start without guest data; others have theirs in memory already.
                       t.dirty = c.desc.memory && !c.desc.render_target && !c.desc.window;
                   },
                   [&](const DestroyWork& d) {
                       auto it = textures().find(d.id);
                       if (it == textures().end()) return;
                       if (it->second.gpu) {
                           end_pass();
                           retire(it->second.gpu);
                       }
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
                       for (const auto& list : s.lists)
                           if (list)
                               for (const Command& c : list->commands) replay(c);
                   },
                   [&](const ProgramWork& p) {
                       auto it = programs_.find(p.id);
                       if (it != programs_.end()) {
                           cur_->retired_programs.push_back(std::move(it->second));
                           programs_.erase(it);
                       }
                       if (p.stages.empty()) return;  // destroyed
                       Program& prog = programs_[p.id];
                       prog.stages = p.stages;
                       prog.generation = ++program_generation_;
                       store_->announce(prog.stages);  // its recorded pipelines built ahead (pipeline_store.hpp)
                   },
                   [&](const DestroyProgramWork& d) { run(ProgramWork{d.id, {}}, ticket); },
                   [&](const TextureEntryWork& e) {
                       auto& pool = texture_pools_[e.pool];
                       if (e.index >= pool.size()) pool.resize(e.index + 1);
                       pool[e.index] = {e.texture, e.view};
                   },
                   [&](const SamplerEntryWork& e) {
                       auto& pool = sampler_pools_[e.pool];
                       if (e.index >= pool.size()) pool.resize(e.index + 1);
                       pool[e.index] = e.sampler;
                   },
                   [&](const PresentWork& p) {
                       const bool has_image = present(p.id, ticket, p.flip, p.crop);
                       Inbox& in = inbox();
                       {
                           std::lock_guard lock(in.mutex);
                           ++in.presents_replayed;
                           in.last_present_has_image = has_image;
                       }
                       in.done.notify_all();
                   },
               },
               w);
}

void Replayer::replay(const Command& c) {
    std::visit(Overloaded{
                   [&](const SetRenderTargets& t) {
                       if (t.colors != targets_.colors || t.depth != targets_.depth || t.views != targets_.views)
                           end_pass();
                       targets_ = t;
                   },
                   [&](const ClearColor& cc) { clear_color(cc); },
                   [&](const ClearDepthStencil& cd) { clear_depth_stencil(cd); },
                   [&](const SceneCapture& s) { capture_scene(s); },
                   [&](const SceneDepth& s) { set_scene_depth(s.texture); },
                   [&](const SetViewport& v) { viewport_ = v, viewport_set_ = true; },
                   [&](const SetScissor& s) { scissor_ = s.rect; },
                   [&](const CopyTexture& cp) { copy(cp); },
                   [&](const ClearTexture& ct) { clear_texture(ct); },
                   [&](const auto&) { state(c); },  // draw state, bindings, draws (draw.cpp)
               },
               c);
}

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
    if (!fsr3_ready_) return;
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
        std::fprintf(stderr,
                     "fsr3: frame %llu view %u scene %llx %ux%u vk %d, depth %llx vk %d, near %g far %g fov %g,"
                     " clip %s, camera history %s\n",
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
        barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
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
    barrier(z, VK_IMAGE_LAYOUT_GENERAL);
    barrier(fsr3_output_, VK_IMAGE_LAYOUT_GENERAL);
    const qilin::host::Fsr3UpscaleInput input{color_view, depth_view, camera_motion_.view, fsr3_output_.view,
                                             z.width, z.height, w, h, jitter_x_, jitter_y_,
                                             timing.milliseconds, scene.near_plane, scene.far_plane, scene.fov_y, reset, true};
    // The backend records its own compute pipeline binds into this command buffer.
    cur_->compute_pipeline = VK_NULL_HANDLE;
    cur_->compute_descriptors.bound = false;
    if (qilin::host::fsr3_upscale_record(cur_->cmd, input)) {
        barrier(fsr3_output_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        GpuImage& dst = resize ? fsr3_composite_ : src;
        barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
        vkCmdBlitImage(cur_->cmd, fsr3_output_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        fsr3_last_ns_ = now;
        fsr3_frame_ = presents_seen_ + 1;
        fsr3_scene_ = scene;
        fsr3_dx_ = jitter_x_;
        fsr3_dy_ = jitter_y_;
        fsr3_dt_ms_ = timing.milliseconds;
        fsr3_reset_ = reset;
        if (fsr3_.trace && !(presents_seen_ % 120)) {
            if (z.width == w && z.height == h)
                std::fprintf(stderr, "fsr3: applied temporal AA at %ux%u\n", w, h);
            else
                std::fprintf(stderr, "fsr3: applied temporal upscaling %ux%u -> %ux%u\n", z.width, z.height, w, h);
        }
        if (resize) {
            barrier(src, color_layout);
            fsr3_original_ = std::exchange(src, std::exchange(fsr3_composite_, {}));
            fsr3_redirect_ = scene.color;
        }
    }
    barrier(src, color_layout);
    barrier(z, depth_layout);
}

void Replayer::refine_scene_motion(GpuImage& color, VkImageView color_view, bool reset) {
    if (!(optimal_features(gpu_, color.format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return;
    if (!object_motion_checked_ && !init_object_motion()) {
        std::fprintf(stderr, "fsr3: object motion shader unavailable, using camera motion\n");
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
        cur_->compute_descriptors.bound = false;
        vkCmdPushConstants(cmd, object_motion_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof jitter, jitter);
        vkCmdDispatch(cmd, (color.width + 7) / 8, (color.height + 7) / 8, 1);
        barrier(camera_motion_, VK_IMAGE_LAYOUT_GENERAL);
        if (fsr3_.trace && !(presents_seen_ % 120))
            std::fprintf(stderr, "fsr3: refined motion from consecutive scene images at %ux%u\n", color.width, color.height);
    }
    barrier(color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(previous, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {color.width, color.height, 1};
    vkCmdCopyImage(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, previous.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(color, VK_IMAGE_LAYOUT_GENERAL);
    barrier(previous, VK_IMAGE_LAYOUT_GENERAL);
}

void Replayer::restore_fsr3_target() {
    if (!fsr3_redirect_) return;
    const auto target = textures().find(std::exchange(fsr3_redirect_, 0));
    if (target == textures().end()) {
        retire(fsr3_original_);
        return;
    }
    fsr3_composite_ = std::exchange(target->second.gpu, std::exchange(fsr3_original_, {}));
}

bool Replayer::generate_fsr3_frame(GpuImage& with_hud) {
    using namespace qilin::host;
    if (!fsr3_.generation || fsr3_frame_ != presents_seen_ || with_hud.format != VK_FORMAT_R8G8B8A8_UNORM) return false;
    const auto found = textures().find(fsr3_scene_.depth);
    if (found == textures().end()) return false;
    Texture& depth = found->second;
    const VkImageView depth_view = sample_view(depth, {}, nx::gpu::kSampler2D, false);
    if (!depth_view) return false;
    if (!fsr3_fg_checked_) {
        fsr3_fg_checked_ = true;
        std::string why;
        if (!fsr3_fg_init(gpu_.physical, gpu_.device, store_->cache(), uint32_t(frames_.size()), &why))
            std::fprintf(stderr, "fsr3: frame generation unavailable: %s\n", why.c_str());
    }
    if (!fsr3_fg_supported()) return false;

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
                         hudless_view, with_hud.view, fsr3_generated_.view, encoded, w, h, depth_view, camera_motion_.view,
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
            std::fprintf(stderr, "fsr3: frame generation recorded at %ux%u (%s)\n", w, h, reset ? "reset" : "interpolated");
    }
    return generated && !reset;
}

bool Replayer::record_camera_motion(Texture& depth, const float* reprojection) {
    if (!camera_motion_checked_ && !init_camera_motion()) {
        std::fprintf(stderr, "fsr3: camera motion compute unavailable on this device\n");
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
    barrier(source, VK_IMAGE_LAYOUT_GENERAL);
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
    cur_->compute_descriptors.bound = false;
    vkCmdPushConstants(cmd, camera_motion_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(cmd, (source.width + 7) / 8, (source.height + 7) / 8, 1);
    barrier(camera_motion_, VK_IMAGE_LAYOUT_GENERAL);
    barrier(source, old_depth);
    return true;
}

Replayer::TargetExtent Replayer::target_view(Texture& texture, TargetView where) {
    GpuImage& img = texture.gpu;
    const uint32_t base_nvn = texture.desc.nvn_format;
    if (img.type == VK_IMAGE_TYPE_3D) {
        if (where.level >= img.levels || where.layer >= std::max(img.depth >> where.level, 1u)) return {};
    } else if (img.type != VK_IMAGE_TYPE_2D || where.level >= img.levels || where.layer >= img.layers) {
        return {img.view, img.width, img.height, img.format, base_nvn};
    }

    const uint32_t width = std::max(img.width >> where.level, 1u);
    const uint32_t height = std::max(img.height >> where.level, 1u);
    // AGL can draw through an sRGB view of an RGBA8 target. The attachment format controls conversion and blending.
    if (where.nvn_format && where.nvn_format != base_nvn && img.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        img.format == texture.format.vk && (img.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        const HostFormat view_format = host_format(where.nvn_format);
        if (view_format.aspect == img.aspect && view_format.bytes == texture.format.bytes &&
            view_format.block_width == 1 && view_format.block_height == 1 && !view_format.decode &&
            !texture.format.decode && (optimal_features(gpu_, view_format.vk) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            if (const VkImageView view = level_view(img, where.level, where.layer, view_format.vk))
                return {view, width, height, view_format.vk, where.nvn_format};
        }
    }

    const VkImageView view = img.type != VK_IMAGE_TYPE_3D && !where.level && !where.layer
                                 ? img.view
                                 : level_view(img, where.level, where.layer);
    return {view, width, height, img.format, base_nvn};
}

// A pass on the current render targets, every attachment loaded and stored, over the area they all cover.
bool Replayer::begin_pass() {
    if (pass_open_) return true;
    const size_t count = std::min<size_t>(targets_.colors.size(), 8);
    Texture* colors[8] = {};
    for (size_t k = 0; k < count; ++k) colors[k] = use(targets_.colors[k]);
    Texture* depth = use(targets_.depth);
    std::array<VkRenderingAttachmentInfo, 8> ca{};
    uint32_t width = UINT32_MAX, height = UINT32_MAX, used = 0;
    pass_has_ = {};
    pass_formats_ = {};
    pass_nvn_ = {};
    pass_samples_ = VK_SAMPLE_COUNT_1_BIT;
    pass_volume_ = false;
    for (size_t k = 0; k < count; ++k) {
        ca[k] = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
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
        barrier(t->gpu, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
        t->drawn = true;
        mark_written(targets_.colors[k], *t);
        ca[k].imageView = at.view;
        ca[k].imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        width = std::min(width, at.width), height = std::min(height, at.height);
        used = static_cast<uint32_t>(k + 1);
        pass_has_[k] = true;
        pass_formats_[k] = at.format;
        pass_nvn_[k] = at.nvn_format;
        pass_samples_ = t->gpu.samples;
        pass_volume_ |= t->gpu.type == VK_IMAGE_TYPE_3D;
    }
    auto da = vk<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    const TargetExtent dat = depth ? target_view(*depth, targets_.views[8]) : TargetExtent{};
    if (depth && dat.view && (depth->gpu.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        barrier(depth->gpu, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
        depth->drawn = true;
        da.imageView = dat.view;
        da.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        width = std::min(width, dat.width), height = std::min(height, dat.height);
        pass_has_[8] = true;
        pass_formats_[8] = depth->gpu.format;
        pass_nvn_[8] = depth->desc.nvn_format;
        pass_samples_ = depth->gpu.samples;
    }
    if (!used && !pass_has_[8]) return false;
    auto ri = vk<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    pass_area_ = {{0, 0}, {width, height}};
    ri.renderArea = pass_area_;
    ri.layerCount = 1;
    ri.colorAttachmentCount = used;
    ri.pColorAttachments = ca.data();
    if (pass_has_[8]) {
        if (depth->gpu.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ri.pDepthAttachment = &da;
        if (depth->gpu.aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &da;
    }
    vkCmdBeginRendering(cur_->cmd, &ri);
    ++stats_[kPasses];
    pass_open_ = true;
    return true;
}

void Replayer::end_pass() {
    if (!pass_open_) return;
    vkCmdEndRendering(cur_->cmd);
    pass_open_ = false;
}

// The pass's area within the scissor (clears are scissored, as on the console's GPU).
VkRect2D Replayer::clear_rect() const { return target_rect(scissor_.x, scissor_.y, scissor_.w, scissor_.h); }

void Replayer::clear_color(const ClearColor& c) {
    if ((c.mask & 0xF) == 0 || c.index >= targets_.colors.size() || c.index >= 8 || !targets_.colors[c.index]) return;
    if ((c.mask & 0xF) != 0xF) return masked_clear(c.index, c.rgba, c.mask & 0xF);
    if (!begin_pass() || !pass_has_[c.index]) return;
    ++stats_[kClears];
    trace_event("clear colour", targets_.colors[c.index]);
    const VkRect2D rect = clear_rect();
    if (rect.extent.width == 0) return;
    const HostFormat format = host_format(pass_nvn_[c.index]);
    VkClearAttachment a{};
    a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    a.colorAttachment = c.index;
    for (int k = 0; k < 4; ++k) {
        switch (pass_formats_[c.index] == format.vk ? format.numeric : Numeric::float_) {
            case Numeric::uint: a.clearValue.color.uint32[k] = uint32_t(std::max(c.rgba[k], 0.0f)); break;
            case Numeric::sint: a.clearValue.color.int32[k] = int32_t(c.rgba[k]); break;
            default: a.clearValue.color.float32[k] = c.rgba[k]; break;
        }
    }
    const VkClearRect r{rect, 0, 1};
    vkCmdClearAttachments(cur_->cmd, 1, &a, 1, &r);
}

void Replayer::clear_depth_stencil(const ClearDepthStencil& c) {
    if (!targets_.depth || !begin_pass() || !pass_has_[8]) return;
    ++stats_[kClears];
    trace_event("clear depth", targets_.depth);
    const Texture& t = textures().at(targets_.depth);
    VkImageAspectFlags aspect = 0;
    if (c.clear_depth) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (c.stencil_mask & 0xFF) aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    aspect &= t.gpu.aspect;
    const VkRect2D rect = clear_rect();
    if (!aspect || rect.extent.width == 0) return;
    VkClearAttachment a{};
    a.aspectMask = aspect;
    a.clearValue.depthStencil = {std::clamp(c.depth, 0.0f, 1.0f), c.stencil & 0xFF};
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
}  // namespace

void Replayer::copy(const CopyTexture& c) {
    static int failed = 0;
    end_pass();
    Texture* s = use(c.src);
    Texture* d = use(c.dst);
    trace_event("copy", c.dst);
    ++stats_[kCopies];
    if (!s || !d) return;
    GpuImage& si = s->gpu;
    GpuImage& di = d->gpu;
    const uint32_t sl = std::min(c.src_level, si.levels - 1), dl = std::min(c.dst_level, di.levels - 1);
    int32_t sx = c.src_rect.x, sy = c.src_rect.y, dx = c.dst_rect.x, dy = c.dst_rect.y;
    int64_t sw = c.src_rect.w, sh = c.src_rect.h, dw = c.dst_rect.w, dh = c.dst_rect.h;
    const bool same_size = sw == dw && sh == dh;
    if (!clip(sx, sy, sw, sh, std::max(si.width >> sl, 1u), std::max(si.height >> sl, 1u)) ||
        !clip(dx, dy, dw, dh, std::max(di.width >> dl, 1u), std::max(di.height >> dl, 1u)))
        return;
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
    if (same && sl == dl && ranges_meet(sx, sw, dx, dw) && ranges_meet(sy, sh, dy, dh) &&
        ranges_meet(c.src_z, zn, c.dst_z, zn)) {
        note(failed, 10, "an overlapping copy within one texture: dropped");
        return;
    }
    // A resolve is colour only. For blits, use the actual Vulkan formats in case
    // either image fell back to a different format at allocation time.
    const bool resolve = si.samples != VK_SAMPLE_COUNT_1_BIT && di.samples == VK_SAMPLE_COUNT_1_BIT &&
                         si.format == di.format && same_size && si.aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    const bool direct = si.format == di.format && si.samples == di.samples && same_size;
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
    barrier(si, slay);
    if (!same) barrier(di, dlay);
    // (A 3D image's slices are its z, an array's layers its subresources; a 2D-to-3D copy's counts must match.)
    const VkImageSubresourceLayers ss{si.aspect, sl, s3d ? 0 : c.src_z, s3d ? 1 : zn},
        ds{di.aspect, dl, d3d ? 0 : c.dst_z, d3d ? 1 : zn};
    const int32_t sz = s3d ? int32_t(c.src_z) : 0, dz = d3d ? int32_t(c.dst_z) : 0;
    const uint32_t ze = s3d || d3d ? zn : 1;
    if (resolve) {
        VkImageResolve r{};
        r.srcSubresource = ss, r.dstSubresource = ds;
        r.srcOffset = {sx, sy, sz}, r.dstOffset = {dx, dy, dz};
        r.extent = {uint32_t(std::min(sw, dw)), uint32_t(std::min(sh, dh)), ze};
        vkCmdResolveImage(cur_->cmd, si.image, slay, di.image, dlay, 1, &r);
    } else if (direct) {
        VkImageCopy r{};
        r.srcSubresource = ss, r.dstSubresource = ds;
        r.srcOffset = {sx, sy, sz}, r.dstOffset = {dx, dy, dz};
        r.extent = {uint32_t(std::min(sw, dw)), uint32_t(std::min(sh, dh)), ze};
        vkCmdCopyImage(cur_->cmd, si.image, slay, di.image, dlay, 1, &r);
    } else {
        VkImageBlit b{};
        b.srcSubresource = ss, b.dstSubresource = ds;
        b.srcOffsets[0] = {sx, sy, sz}, b.srcOffsets[1] = {sx + int32_t(sw), sy + int32_t(sh), sz + int32_t(ze)};
        b.dstOffsets[0] = {dx, dy, dz}, b.dstOffsets[1] = {dx + int32_t(dw), dy + int32_t(dh), dz + int32_t(ze)};
        // NVN_COPY_FLAGS_LINEAR_FILTER_BIT: a scaled copy filtered (a downsample's), where the format can be.
        const bool linear = (c.flags & 1) && !same_size && si.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                            (optimal_features(gpu_, si.format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
        vkCmdBlitImage(cur_->cmd, si.image, slay, di.image, dlay, 1, &b, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    d->drawn = true;
    if (dl == 0) mark_written(c.dst, *d);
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

bool Replayer::present(TextureId id, uint64_t ticket, uint64_t flip, Rect crop) {
    flip_wait_ns_ = 0;
    static int failed = 0;
    end_pass();
    Texture* t = use(id);
    if (!t || !(t->gpu.aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        note(failed, 10, "present of texture %llx: no colour image", static_cast<unsigned long long>(id));
        return false;
    }
    if (trace_on_ && (traced_ < 8 || (presents_seen_ & (presents_seen_ + 1)) == 0))
        std::fprintf(stderr, "render trace: present %llu of texture %llx: %llu draws into it since its last present\n",
                     static_cast<unsigned long long>(presents_seen_ + 1), static_cast<unsigned long long>(id),
                     static_cast<unsigned long long>(t->draws));
    ++presents_seen_;
    jittered_depth_ = 0;
    t->draws = 0;
    if (profile_ns_) log_profile();
    GpuImage& src = t->gpu;
    GpuImage& dst = shown_[shown_next_];
    const VkFormat format = shown_format(src.format);
    // The window's crop (nvnWindowSetCrop), in the game's pixels (the image may be drawn larger: scaled to it) and
    // kept inside the texture: what is shown. None, or nothing left of it: all of it.
    const auto [cx, cy, cw, ch] = scaled_present_crop(crop, t->desc.width, t->desc.height, src.width, src.height);
    if (!dst || dst.width != cw || dst.height != ch || dst.format != format) {
        retire(dst);  // (not the one shown now: that's the other)
        dst = make_image(format, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, cw, ch, 1, 1, 1, false);
        dst.presented = true;
        if (!dst || !(dst.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
            note(failed, 10, "present: the display can't sample VkFormat %d", int(format));
            retire(dst);
            return false;
        }
    }
    barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy r{};
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.srcOffset = {cx, cy, 0};
    r.extent = {cw, ch, 1};
    if (src.samples == VK_SAMPLE_COUNT_1_BIT) {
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
    record_dumps(presents_seen_);  // (this present's number)
    PresentFrame shown{dst.image, dst.view, dst.width, dst.height, format};
    PresentFrame generated{};
    const auto pace = pacing::inputs();
    const float refresh = fsr3_.generation ? display_.refresh_rate() : 0;
    const bool insert_frame = refresh > 0 && pace.frame_rate > 0 && refresh + 0.5f >= 2.0f * float(pace.frame_rate);
    if ((insert_frame || (fsr3_.trace && !display_.sdl_window())) && generate_fsr3_frame(dst)) {
        if (insert_frame) {
            const auto& pic = fsr3_generated_;
            generated = {pic.image, pic.view, pic.width, pic.height, pic.format};
            if (g_present_filter) generated = g_present_filter(cur_->cmd, generated);
        }
    }
    if (g_present_filter) shown = g_present_filter(cur_->cmd, shown);  // (FXAA, the area downscale: runtime/post)
    restore_fsr3_target();
    submit_frame(ticket);
    if (generated.image) {
        const uint64_t half = uint64_t(0.5e9 / pace.frame_rate);
        if (flip > half && steady_ns() < flip - half) pacing::sleep_until(flip - half);
        display_.present_image(generated.image, generated.view, generated.width, generated.height,
                               float(dst.width) / float(dst.height), generated.height);
        if (fsr3_.trace && presents_seen_ % 120 == 1)
            std::fprintf(stderr, "fsr3: presented interpolated frame at base %g FPS on a %g Hz display\n",
                         double(pace.frame_rate), double(refresh));
    }
    // Keep generated and game frames half a period apart even on a faster FIFO swapchain.
    if (flip && (generated.image || inbox().present_at_flip.load(std::memory_order_relaxed))) {
        const uint64_t t0 = steady_ns();
        if (t0 < flip) {
            pacing::sleep_until(flip);
            flip_wait_ns_ = steady_ns() - t0;
        }
    }
    // The frame's shape stays the game's (a filter may shrink each axis on its own: stretch).
    display_.present_image(shown.image, shown.view, shown.width, shown.height, float(dst.width) / float(dst.height),
                           shown.height);
    last_shown_ = shown;
    store_->end_frame();
    const uint64_t count = inbox().presents.fetch_add(1, std::memory_order_release) + 1;
    if (stats_on_ && (count & (count - 1)) == 0) log_stats(count);
    if (memstats_every_ && count % memstats_every_ == 0) log_memstats(count);
    shown_next_ ^= 1;
    marked_.clear();
    inputs_dumped_.clear(), input_draws_ = 0;
    if (!pending_dumps_.empty()) write_dumps();
    return true;
}

Screenshot Replayer::screenshot() const {
    const PresentFrame& frame = last_shown_;
    if (!frame.image) return {};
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

}  // namespace nx::render::detail

namespace nx::render {

using namespace detail;

// ---- the interface ----------------------------------------------------------------------------------------------

void create_texture(TextureId id, const TextureDesc& desc) { post(CreateWork{id, desc}); }
void destroy_texture(TextureId id) { post(DestroyWork{id}); }
void texture_written(TextureId id) { post(WrittenWork{id}); }

void submit(std::span<const std::shared_ptr<const CommandList>> lists) {
    submit(std::vector<std::shared_ptr<const CommandList>>(lists.begin(), lists.end()));
}

void submit(std::vector<std::shared_ptr<const CommandList>>&& lists) {
    post(SubmitWork{std::move(lists)});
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
    const uint32_t ahead = in.frames_ahead;
    if (std::this_thread::get_id() == in.main_thread) return;
    const auto ready = [&] {
        return !in.attached || in.presents_replayed >= mine ||
               mine - in.presents_replayed <= std::max(ahead, in.frames_ahead);
    };
    if (ready()) return;
    const uint64_t t0 = steady_ns();
    in.done.wait(lock, ready);
    in.ahead_ns.fetch_add(steady_ns() - t0, std::memory_order_relaxed);
}

void set_anisotropy(float max_anisotropy) {
    const float value = std::isnan(max_anisotropy) ? 1.0f : std::clamp(max_anisotropy, 1.0f, 16.0f);
    inbox().anisotropy.store(value, std::memory_order_relaxed);
}

void set_present_filter(PresentFilter filter) { g_present_filter = std::move(filter); }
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
    ++in.waiting;
    in.work_ready.notify_one();
    in.done.wait(lock, [&] { return in.completed >= target || !in.attached; });
    --in.waiting;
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

Screenshot screenshot() { return g_replayer ? g_replayer->screenshot() : Screenshot{}; }
void break_timing_interval() { if (g_replayer) g_replayer->break_timing_interval(); }

void attach(qilin::host::Display& display, std::string_view timing) {
    if (g_replayer) detach();
    g_replayer = new Replayer(display, timing);
    Inbox& in = inbox();
    std::lock_guard lock(in.mutex);
    in.main_thread = std::this_thread::get_id();
    in.attached = true;
}

void pump() {
    if (g_replayer) g_replayer->pump();
}

void pump_wait(uint32_t max_wait_us) {
    if (!g_replayer) return;
    Inbox& in = inbox();
    {
        // With GPU work in flight, wake often enough to see it done (finish() callers wait on that), more often while
        // one does.
        std::unique_lock lock(in.mutex);
        const bool already_waiting = in.waiting > 0;
        const uint32_t wait = g_replayer->wait_for_work_us(max_wait_us, already_waiting);
        if (wait)
            in.work_ready.wait_for(lock, std::chrono::microseconds(wait), [&] {
                return !in.work.empty() ||
                       (!already_waiting && in.waiting && (g_replayer->has_unsubmitted_work() || g_replayer->busy()));
            });
    }
    g_replayer->pump();
}

void detach() {
    if (!g_replayer) return;
    delete g_replayer;
    g_replayer = nullptr;
    Inbox& in = inbox();
    {
        std::lock_guard lock(in.mutex);
        in.attached = false;
    }
    in.done.notify_all();
}

uint64_t live_images() {
    uint64_t n = 0;
    for (const auto& [id, t] : textures()) n += t.gpu ? 1 : 0;
    return n;
}

}  // namespace nx::render
