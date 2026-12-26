// NVN command buffers, queues, syncs and windows. Recording turns each command buffer call into an nx::render
// command; nvnCommandBufferEndRecording makes the list an NVNcommandHandle, which the game submits (often many times)
// or calls from other lists. Submits and presents go to the renderer in order; fences pass once the renderer has
// replayed the work before them.
#include <cmath>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <map>
#include <string>
#include <typeinfo>
#include <variant>
#include <atomic>
#include <unordered_map>
#include <utility>

#include <nx/pacing/pacing.hpp>
#include <qilin/rt/long_frame.hpp>
#include <qilin/rt/options.hpp>
#include <nx/render/render.hpp>

#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif

#include "../guest_sched.h"
#include "../kernel.h"
#include "command_buffer.hpp"
#include "command_handles.hpp"
#include "objects.hpp"
#include "scene_capture.hpp"

namespace nx::nvn {

const bool g_count_commands = qilin::rt::env_switch("TOAD_NVN_STATS");

namespace {
std::atomic<uint64_t> g_presents{0};

std::array<std::atomic<uint64_t>, std::variant_size_v<render::Command>> g_recorded{};
std::atomic<uint64_t> g_program_stages{0}, g_program_translated{0}, g_programs{0};
thread_local render::TextureId g_scene_color = 0;
thread_local render::TextureId g_pending_scene_depth = 0;
thread_local uint64_t g_scene_command_buffer = 0;

constexpr const char* kCommandNames[] = {
    "SetRenderTargets", "ClearColor", "ClearDepthStencil", "SetViewport", "SetScissor", "CopyTexture",
    "BindProgram", "BindUniformBuffer", "BindStorageBuffer", "UpdateUniformBuffer", "SetTexturePool",
    "SetSamplerPool", "BindTexture", "BindImage", "BindVertexBuffer", "SetVertexAttribs", "SetVertexStreams",
    "SetBlend", "SetColorState", "SetChannelMasks", "SetDepthStencil", "SetPolygon", "SetMultisample",
    "SetBlendColor", "SetDepthBias", "SetStencilValues", "SetLineWidth", "SetPointSize", "SetDepthRange",
    "SetPrimitiveRestart", "Draw", "DrawIndexed", "DrawIndirect", "DrawIndexedIndirect", "Dispatch",
    "DispatchIndirect", "Barrier", "ClearTexture", "SetDepthClamp", "SetRasterizerDiscard", "SetAlphaRef", "SceneCapture",
    "SceneDepth"};
static_assert(std::size(kCommandNames) == std::variant_size_v<render::Command>);

std::atomic<uint64_t> g_submitted_draws{0}, g_window_draws{0}, g_window_copies{0}, g_window_targets{0};

bool is_window_texture(uint64_t texture) {
    const auto* t = get<Texture>(texture);
    return t && (t->flags & 1);  // NVN_TEXTURE_FLAGS_DISPLAY
}

std::vector<std::span<const render::Command>> stretches_of(
    std::span<const std::shared_ptr<const render::CommandList>> lists) {
    std::vector<std::span<const render::Command>> all;
    for (const auto& l : lists) render::append_stretches(*l, all);
    return all;
}

// The state a window draw sees, once (at the 300th present).
void dump_window_draw(std::span<const std::shared_ptr<const render::CommandList>> lists) {
    static std::atomic<bool> done{false};
    if (g_presents.load() < 300 || done.exchange(true)) return;
    render::SetViewport vp{};
    render::SetScissor sc{};
    render::SetChannelMasks cm{};
    render::SetColorState cs{};
    render::SetBlend bl{};
    render::SetDepthStencil ds{};
    render::SetPolygon po{};
    render::SetMultisample ms{};
    render::SetRenderTargets rt{};
    uint64_t program = 0;
    int textures = 0;
    for (const std::span<const render::Command> stretch : stretches_of(lists))
        for (const render::Command& cmd : stretch) {
            if (auto* x = render::command_if<render::SetViewport>(&cmd)) vp = *x;
            else if (auto* a = render::command_if<render::SetScissor>(&cmd)) sc = *a;
            else if (auto* b = render::command_if<render::SetChannelMasks>(&cmd)) cm = *b;
            else if (auto* d = render::command_if<render::SetColorState>(&cmd)) cs = *d;
            else if (auto* e = render::command_if<render::SetBlend>(&cmd)) { if (e->target == 0) bl = *e; }
            else if (auto* f = render::command_if<render::SetDepthStencil>(&cmd)) ds = *f;
            else if (auto* g = render::command_if<render::SetPolygon>(&cmd)) po = *g;
            else if (auto* h = render::command_if<render::SetMultisample>(&cmd)) ms = *h;
            else if (auto* i = render::command_if<render::SetRenderTargets>(&cmd)) rt = *i, textures = 0;
            else if (auto* j = render::command_if<render::BindProgram>(&cmd)) program = j->program;
            else if (auto* bt = render::command_if<render::BindTexture>(&cmd)) {
                textures++;
                if (std::any_of(rt.colors.begin(), rt.colors.end(), is_window_texture))
                    log("nvn window draw: BindTexture stage %u index %u handle %llx", unsigned(bt->stage), bt->index,
                        static_cast<unsigned long long>(bt->handle));
            }
            if (auto* u = render::command_if<render::BindUniformBuffer>(&cmd); u && u->memory && u->size >= 64 &&
                                                                       std::any_of(rt.colors.begin(), rt.colors.end(), is_window_texture)) {
                const float* f = reinterpret_cast<const float*>(u->memory);
                log("nvn window draw: ubo stage %u index %u size %llu: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g",
                    unsigned(u->stage), u->index, static_cast<unsigned long long>(u->size), double(f[0]), double(f[1]),
                    double(f[2]), double(f[3]), double(f[4]), double(f[5]), double(f[6]), double(f[7]), double(f[8]),
                    double(f[9]), double(f[10]), double(f[11]), double(f[12]), double(f[13]), double(f[14]),
                    double(f[15]));
            }
            const bool window = std::any_of(rt.colors.begin(), rt.colors.end(), is_window_texture);
            const auto* dr = render::command_if<render::Draw>(&cmd);
            const auto* di = render::command_if<render::DrawIndexed>(&cmd);
            if (!window || (!dr && !di)) continue;
            log("nvn window draw: targets %zu (%llx) depth %llx; program %llx; textures bound since %d", rt.colors.size(),
                static_cast<unsigned long long>(rt.colors.empty() ? 0 : rt.colors[0]),
                static_cast<unsigned long long>(rt.depth), static_cast<unsigned long long>(program), textures);
            log("nvn window draw: viewport %g,%g %gx%g scissor %d,%d %ux%u masks %x blend_enable %x logic %d/%u",
                double(vp.x), double(vp.y), double(vp.w), double(vp.h), sc.rect.x, sc.rect.y, sc.rect.w, sc.rect.h,
                cm.masks, cs.blend_enable, int(cs.logic_op_enable), cs.logic_op);
            log("nvn window draw: blend %u/%u %u/%u eq %u/%u; depth test %d write %d func %u stencil %d; cull %u front %u "
                "mode %u; samples %u",
                bl.src_rgb, bl.dst_rgb, bl.src_alpha, bl.dst_alpha, bl.eq_rgb, bl.eq_alpha, int(ds.depth_test),
                int(ds.depth_write), ds.depth_func, int(ds.stencil_test), po.cull, po.front_face, po.mode, ms.samples);
            if (dr) log("nvn window draw: Draw topology %u first %u count %u instances %u", dr->topology, dr->first, dr->count,
                        dr->instances);
            if (di) log("nvn window draw: DrawIndexed topology %u type %u count %u base %d instances %u size %llu",
                        di->topology, di->index_type, di->count, di->base_vertex, di->instances,
                        static_cast<unsigned long long>(di->size));
        }
}

void stat_submitted(std::span<const std::shared_ptr<const render::CommandList>> lists) {
    dump_window_draw(lists);
    uint64_t draws = 0, window_draws = 0, window_targets = 0, window_copies = 0;
    bool window = false;
    for (const std::span<const render::Command> stretch : stretches_of(lists)) {
        for (const render::Command& cmd : stretch) {
            if (const auto* t = render::command_if<render::SetRenderTargets>(&cmd)) {
                window = std::any_of(t->colors.begin(), t->colors.end(), is_window_texture);
                window_targets += window;
            } else if (const auto* cp = render::command_if<render::CopyTexture>(&cmd)) {
                window_copies += is_window_texture(cp->dst);
            } else if (std::holds_alternative<render::Draw>(cmd) || std::holds_alternative<render::DrawIndexed>(cmd)) {
                ++draws;
                window_draws += window;
            }
        }
    }
    g_submitted_draws.fetch_add(draws, std::memory_order_relaxed);
    g_window_draws.fetch_add(window_draws, std::memory_order_relaxed);
    g_window_copies.fetch_add(window_copies, std::memory_order_relaxed);
    g_window_targets.fetch_add(window_targets, std::memory_order_relaxed);
}

void log_count_commands(uint64_t present) {
    log("nvn stats @%llu: submitted draws %llu, to a window %llu; window targets %llu, copies to a window %llu",
        static_cast<unsigned long long>(present), static_cast<unsigned long long>(g_submitted_draws.exchange(0)),
        static_cast<unsigned long long>(g_window_draws.exchange(0)),
        static_cast<unsigned long long>(g_window_targets.exchange(0)),
        static_cast<unsigned long long>(g_window_copies.exchange(0)));
    std::string line;
    for (size_t k = 0; k < g_recorded.size(); k++)
        if (const uint64_t n = g_recorded[k].exchange(0)) {
            char item[64];
            std::snprintf(item, sizeof item, " %s=%llu", kCommandNames[k], static_cast<unsigned long long>(n));
            line += item;
        }
    log("nvn stats @%llu: programs %llu, stages %llu translated of %llu;%s", static_cast<unsigned long long>(present),
        static_cast<unsigned long long>(g_programs.load()), static_cast<unsigned long long>(g_program_translated.load()),
        static_cast<unsigned long long>(g_program_stages.load()), line.c_str());
}


// ---- command buffers --------------------------------------------------------------------------------------------

constexpr uint64_t kCommandBytes = 16, kControlBytes = 4;  // per recorded command

// The command handles and the lists they name (command_handles.hpp).
CommandHandles<render::CommandList> g_handles;

}  // namespace
uint64_t presents_so_far() { return g_presents.load(std::memory_order_relaxed); }
void forget_command_memory(uint64_t gpu, uint64_t size) { g_handles.forget(gpu, gpu + size); }
namespace {

void CommandBufferInitialize(CPU& c) {  // NVNboolean (NVNcommandBuffer*, NVNdevice*)
    forget_buffer(c.x[0]);
    make<CommandBuffer>(c.x[0]);
    c.x[0] = 1;
}

void CommandBufferFinalize(CPU& c) { destroy(c.x[0]); }

void CommandBufferBeginRecording(CPU& c) {
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        cb->recording.commands.clear();
        cb->forget_state();
        cb->recording.calls.clear();
        cb->recording.called = 0;
        cb->set_aside = 0;
        cb->recording.counters.clear();
        cb->recording.kept.clear();
        cb->recording.commands.reserve(cb->usual_commands);
        cb->recording.kept.reserve(cb->usual_kept);
        cb->recording.calls.reserve(cb->usual_calls);
    }
}

// NVNcommandHandle (NVNcommandBuffer*)
void CommandBufferEndRecording(CPU& c) {
    auto* cb = get<CommandBuffer>(c.x[0]);
    if (!cb) {
        c.x[0] = 0;
        return;
    }
    const size_t count = cb->recording.entries(), own = cb->recording.commands.size();
    cb->usual_commands = std::max(own + std::exchange(cb->set_aside, 0), cb->usual_commands - cb->usual_commands / 4);
    const auto usual = [](size_t now, size_t before) { return std::max(now, before - before / 4 - (before % 4 != 0)); };
    cb->usual_kept = usual(cb->recording.kept.size(), cb->usual_kept);
    cb->usual_calls = usual(cb->recording.calls.size(), cb->usual_calls);
    std::shared_ptr<render::CommandList> list;
    if (count) {
        list = std::make_shared<render::CommandList>();
        list->commands.swap(cb->recording.commands);
        // A list the game keeps shouldn't hold room for one much longer.
        if (list->commands.capacity() > 2 * own + 64) list->commands.shrink_to_fit();
        list->calls.swap(cb->recording.calls);
        list->called = std::exchange(cb->recording.called, 0);
        list->counters.swap(cb->recording.counters);
        list->kept.swap(cb->recording.kept);
        if (list->kept.capacity() > 2 * list->kept.size() + 16) list->kept.shrink_to_fit();
        if (list->calls.capacity() > 2 * list->calls.size() + 16) list->calls.shrink_to_fit();
    }
    const uint64_t used = command_memory_used(cb->command_size, cb->command_base, count, kCommandBytes);
    uint64_t start = 0, end = 0;
    if (used <= UINT64_MAX - cb->command_memory) {
        start = cb->command_memory + cb->command_base;
        end = cb->command_memory + used;
    }
    c.x[0] = g_handles.add(std::move(list), start, end);
    cb->command_base = used;
    cb->control_base = command_memory_used(cb->control_size, cb->control_base, count, kControlBytes);
}

void AddCommandMemory(CPU& c) {  // (NVNcommandBuffer*, const NVNmemoryPool*, ptrdiff_t offset, size_t size)
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        const auto* pool = get<MemoryPool>(c.x[1]);
        cb->command_size = c.x[3], cb->command_base = 0;
        cb->command_memory = (pool ? pool->gpu : c.x[1]) + c.x[2];
    }
}

void AddControlMemory(CPU& c) {  // (NVNcommandBuffer*, void* memory, size_t size)
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        cb->control_size = c.x[2], cb->control_base = 0;
    }
}

template <bool Command, int What>  // What: 0 used, 1 size, 2 free
void memory_query(CPU& c) {
    auto* cb = get<CommandBuffer>(c.x[0]);
    if (!cb) {
        c.x[0] = 0;
        return;
    }
    const uint64_t size = Command ? cb->command_size : cb->control_size;
    const uint64_t u = command_memory_used(size, Command ? cb->command_base : cb->control_base,
                                           cb->recording.entries(), Command ? kCommandBytes : kControlBytes);
    c.x[0] = What == 0 ? u : What == 1 ? size : size - u;
}

template <class T>
void record(CPU& c, T&& command) {
    nvn::record(c.x[0], std::forward<T>(command));
}

// (cmd, int count, const NVNtexture* const* colors, const NVNtextureView* const* views, const NVNtexture* depth,
// const NVNtextureView* depthView)
// A target in a memory pool the CPU can read (NVNmemoryPoolFlags CPU_UNCACHED 2, CPU_CACHED 4): the game may read
// what the GPU drew there (agl's occlusion renderer reads its visibility that way). The renderer copies a
// single-sampled 2D target of up to kCpuVisibleMaxBytes back at the frame's end, and the window's textures are only
// presented; the others stay on the GPU and are counted by the stub report, by format and size.
void note_cpu_visible_target(uint64_t texture) {
    constexpr uint32_t kTextureFlagDisplay = 0x1;
    const auto* t = get<Texture>(texture);
    const auto* pool = t ? get<MemoryPool>(t->pool) : nullptr;
    if (!pool || !(pool->flags & 6) || (t->flags & kTextureFlagDisplay)) return;
    const bool copied_back = t->layout.size <= render::kCpuVisibleMaxBytes && t->layout.samples <= 1 &&
                             t->layout.depth <= 1;
    if (copied_back) return;
    char name[96];
    std::snprintf(name, sizeof name, "render target in a CPU-visible pool: format %#x %ux%u%s", t->layout.format,
                  t->layout.width, t->layout.height, t->layout.stride ? " linear" : "");
    stub_hit("nvn-state", name);
}

void SetRenderTargets(CPU& c) {
    render::SetRenderTargets t;
    auto where = [&](uint64_t view) {
        const render::TextureView v = read_view(c, view);
        return render::TargetView{v.base_level, v.base_layer, v.nvn_format};
    };
    const auto count = std::clamp(int32_t(c.x[1]), 0, 8);
    for (uint32_t k = 0; k < static_cast<uint32_t>(count); ++k) {
        t.colors.push_back(c.x[2] ? render_texture(ld<uint64_t>(c.x[2] + 8 * k)) : 0);
        if (c.x[3]) t.views[k] = where(ld<uint64_t>(c.x[3] + 8 * k));
    }
    t.depth = render_texture(c.x[4]);
    t.views[8] = where(c.x[5]);
    if (g_pending_scene_depth && t.depth == g_pending_scene_depth)
        record(c, render::SceneDepth{std::exchange(g_pending_scene_depth, 0)});
    if (g_scene_color && !t.colors.empty() && t.colors[0] == g_scene_color)
        g_scene_command_buffer = c.x[0];
    static std::atomic<int> logged{0};
    for (size_t k = 0; k < t.views.size(); k++)
        if ((t.views[k].level || t.views[k].layer) && logged.fetch_add(1) < 8)
            log("nvn: render target %zu drawn at level %u layer %u (a view)", k, t.views[k].level, t.views[k].layer);
    if (stub_report_enabled()) {
        for (const uint64_t color : t.colors) note_cpu_visible_target(color);
        note_cpu_visible_target(t.depth);
    }
    record(c, std::move(t));
}

void ClearColor(CPU& c) {  // (cmd, int index, const float* rgba, int channelMask)
    render::ClearColor clear;
    clear.index = uint32_t(c.x[1]);
    if (c.x[2])
        for (int k = 0; k < 4; k++) clear.rgba[k] = ld<float>(c.x[2] + 4 * k);
    clear.mask = uint32_t(c.x[3]) & 0xF;
    record(c, clear);
}

void ClearDepthStencil(CPU& c) {  // (cmd, float depth, NVNboolean depthMask, int stencil, int stencilMask)
    render::ClearDepthStencil clear;
    clear.depth = c.v[0].f32[0];
    clear.clear_depth = (c.x[1] & 1) != 0;
    clear.stencil = uint32_t(c.x[2]) & 0xFF;
    clear.stencil_mask = uint32_t(c.x[3]) & 0xFF;
    record(c, clear);
}

thread_local float t_fit_scale = 1, t_fit_side = 0;  // fit_viewports
render::SetViewport fitted(float x, float y, float w, float h) {
    return {x * t_fit_scale + t_fit_side, y * t_fit_scale, w * t_fit_scale, h * t_fit_scale};
}
render::SetScissor fitted(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    if (t_fit_scale == 1 && t_fit_side == 0) return {{x, y, w, h}};
    return {{int32_t(std::lround(float(x) * t_fit_scale + t_fit_side)), int32_t(std::lround(float(y) * t_fit_scale)),
             uint32_t(std::lround(float(w) * t_fit_scale)), uint32_t(std::lround(float(h) * t_fit_scale))}};
}

void SetViewport(CPU& c) {  // (cmd, int x, int y, int w, int h)
    record(c, fitted(float(int32_t(c.x[1])), float(int32_t(c.x[2])), float(int32_t(c.x[3])), float(int32_t(c.x[4]))));
}

void SetViewports(CPU& c) {  // (cmd, int first, int count, const float* xywh): viewport 0 only for now
    if (int32_t(c.x[1]) == 0 && int32_t(c.x[2]) > 0 && c.x[3])  // (int first: x1's upper half isn't it)
        record(c, fitted(ld<float>(c.x[3]), ld<float>(c.x[3] + 4), ld<float>(c.x[3] + 8), ld<float>(c.x[3] + 12)));
}

void SetScissor(CPU& c) {  // (cmd, int x, int y, int w, int h)
    record(c, fitted(int32_t(c.x[1]), int32_t(c.x[2]), uint32_t(c.x[3]), uint32_t(c.x[4])));
}

void SetScissors(CPU& c) {  // (cmd, int first, int count, const int* xywh)
    if (int32_t(c.x[1]) == 0 && int32_t(c.x[2]) > 0 && c.x[3])  // (int first: x1's upper half isn't it)
        record(c, fitted(ld<int32_t>(c.x[3]), ld<int32_t>(c.x[3] + 4), ld<uint32_t>(c.x[3] + 8), ld<uint32_t>(c.x[3] + 12)));
}

// (cmd, const NVNtexture* src, const NVNtextureView* srcView, const NVNcopyRegion* srcRegion, const NVNtexture* dst,
// const NVNtextureView* dstView, const NVNcopyRegion* dstRegion, int flags). NVNcopyRegion: {int x, y, z, w, h, d}.
void CopyTextureToTexture(CPU& c) {
    const auto region = [](uint64_t r) {
        return render::Rect{ld<int32_t>(r), ld<int32_t>(r + 4), ld<uint32_t>(r + 12), ld<uint32_t>(r + 16)};
    };
    if (!c.x[3] || !c.x[6]) return;
    const render::TextureView from = read_view(c, c.x[2]), to = read_view(c, c.x[5]);
    render::CopyTexture copy{render_texture(c.x[1]), render_texture(c.x[4]), from.base_level,
                             to.base_level, region(c.x[3]), region(c.x[6]), 0, 1, 0, 1, 0};
    // The regions' z ranges (layers, counted from the view's first, or slices) and the flags. The view's layer was
    // left out: a copy into one layer of an array through a view of it went to layer 0.
    const auto z_range = [](uint64_t r, uint32_t base, uint32_t& z, uint32_t& depth) {
        z = base + uint32_t(std::max(ld<int32_t>(r + 8), 0));
        depth = uint32_t(std::max(ld<int32_t>(r + 20), 1));
    };
    z_range(c.x[3], from.base_layer, copy.src_z, copy.src_depth);
    z_range(c.x[6], to.base_layer, copy.dst_z, copy.dst_depth);
    copy.flags = uint32_t(c.x[7]);
    record(c, copy);
}

// nvnCommandBufferClearTexture / ClearTexturei / ClearTextureui (cmd, const NVNtexture*, const NVNtextureView*,
// const NVNcopyRegion*, const float/int/uint* color, int clearColorMask): a region of one level, outside any pass.
template <uint32_t Kind>
void ClearTexture(CPU& c) {
    if (!c.x[1] || !c.x[3] || !c.x[4]) return;
    render::ClearTexture clear;
    clear.texture = render_texture(c.x[1]);
    const render::TextureView view = read_view(c, c.x[2]);
    clear.level = view.base_level;
    const uint64_t r = c.x[3];
    clear.rect = render::Rect{ld<int32_t>(r), ld<int32_t>(r + 4), ld<uint32_t>(r + 12), ld<uint32_t>(r + 16)};
    clear.layer = view.base_layer + ld<uint32_t>(r + 8);
    clear.layers = std::max<uint32_t>(ld<uint32_t>(r + 20), 1);
    clear.kind = Kind;
    for (int k = 0; k < 4; k++) clear.value[k] = ld<uint32_t>(c.x[4] + 4 * k);
    clear.mask = uint32_t(c.x[5]) & 0xF;
    record(c, clear);
}

void CallCommands(CPU& c) {  // (cmd, int count, const NVNcommandHandle*): the lists' commands, in place
    const int32_t count = int32_t(c.x[1]);
    if (count <= 0 || !c.x[2]) return;
    auto* cb = get<CommandBuffer>(c.x[0]);
    if (!cb) return;
    auto& into = cb->recording;
    g_handles.each(size_t(count), [&](size_t i) { return ld<uint64_t>(c.x[2] + sizeof(uint64_t) * i); }, [](uint64_t) {},
                   [&](const std::shared_ptr<const render::CommandList>& l, uint32_t length, uint32_t counters) {
                       // (thousands a frame, few of them in the processor's cache: no look into the list itself)
                       if (counters) into.counters.insert(into.counters.end(), l->counters.begin(), l->counters.end());
                       if (!length) return;
                       into.calls.push_back({into.commands.size(), l});
                       into.called += length;
                   });
    cb->forget_state();
}

// The counter reports of the lists submitted, in order: NVNcounterData {counter, GPU timestamp}, the timestamp in
// the GPU's 614.4 MHz ticks (32 a system tick) at the submit. On the console the GPU writes them as it reaches them;
// the game reads them after a sync, by which time these are written. Counters the renderer doesn't count (samples
// passed, primitives...) read 0, and the stub report names them.
void write_counters(std::span<const std::shared_ptr<const render::CommandList>> lists) {
    uint64_t gpu_time = 0;
    for (const auto& l : lists)
        for (const render::CounterReport& r : l->counters) {
            if (!gpu_time) gpu_time = system_tick() * 32;
            const bool timestamp = r.type == 0 || r.type == 16;  // NVN_COUNTER_TYPE_TIMESTAMP, _TIMESTAMP_TOP
            if (!timestamp && stub_report_enabled()) stub_hit("nvn-counter", "counter type " + std::to_string(r.type));
            st<uint64_t>(reinterpret_cast<uint64_t>(r.data), 0);
            st<uint64_t>(reinterpret_cast<uint64_t>(r.data) + 8, gpu_time);
        }
}

// ---- syncs and queues -------------------------------------------------------------------------------------------

// A sync's fence: the point in the renderer's work (render::fence) where the queue fenced it last. A wait goes on
// once the work before that point is done on the GPU, not everything submitted since (the game fences a frame and
// waits for it a frame or two later: the GPU keeps the newer frames). A sync never fenced by its queue (a command
// buffer's fence, not recorded here) waits for everything, as before.
std::mutex g_syncs_lock;
std::unordered_map<uint64_t, uint64_t> g_syncs;  // NVNsync* -> render::fence()

void forget_sync(uint64_t sync) {
    std::lock_guard lk(g_syncs_lock);
    g_syncs.erase(sync);
}

void SyncInitialize(CPU& c) {  // NVNboolean (NVNsync*, NVNdevice*)
    forget_sync(c.x[0]);
    c.x[0] = 1;
}
void SyncFinalize(CPU& c) { forget_sync(c.x[0]); }

// NVNsyncWaitResult (const NVNsync*, u64 timeout): 0, already signaled, once the work before its fence ran. (The
// timeout is not taken: the wait's result doesn't hang on the host's speed, so replays repeat.)
void SyncWait(CPU& c) {
    uint64_t point = UINT64_MAX;
    {
        std::lock_guard lk(g_syncs_lock);
        if (const auto it = g_syncs.find(c.x[0]); it != g_syncs.end()) point = it->second;
    }
    if (point == UINT64_MAX) render::finish();
    else render::finish_to(point);
    c.x[0] = 0;
}

void QueueInitialize(CPU& c) { c.x[0] = 1; }  // NVNboolean (NVNqueue*, const NVNqueueBuilder*)
void QueueFinalize(CPU&) {}

void QueueSubmitCommands(CPU& c) {  // (NVNqueue*, int count, const NVNcommandHandle*)
    const int32_t count = int32_t(c.x[1]);
    if (count <= 0 || !c.x[2]) return;
    static std::atomic<uint64_t> unknown{0};
    std::array<uint64_t, 5> missing{};
    size_t reported = 0;
    auto lists = g_handles.resolve(size_t(count),
                                   [&](size_t i) { return ld<uint64_t>(c.x[2] + sizeof(uint64_t) * i); },
                                   [&](uint64_t handle) {
                                       if (unknown.fetch_add(1, std::memory_order_relaxed) < missing.size())
                                           missing[reported++] = handle;
                                   });
    for (size_t i = 0; i < reported; ++i)
        log("nvn: submitted handle %llx is unknown", static_cast<unsigned long long>(missing[i]));
    if (g_count_commands) stat_submitted(lists);
    write_counters(lists);
    if (!lists.empty()) render::submit(std::move(lists));
}

void QueueFlush(CPU&) {}
void QueueFinish(CPU&) { render::finish(); }
void QueueFenceSync(CPU& c) {  // (NVNqueue*, NVNsync*, NVNsyncCondition, int flags)
    const uint64_t point = render::fence();
    std::lock_guard lk(g_syncs_lock);
    g_syncs[c.x[1]] = point;
}
void QueueWaitSync(CPU& c) { c.x[0] = 1; }  // NVNboolean (NVNqueue*, const NVNsync*): one queue, in order

// ---- TOAD_VK_MEMSTATS -------------------------------------------------------------------------------------------

// The renderer's line has the device's side; this one the objects the NVN layer and the kernel keep for the game,
// every n presents too. A count that only grows over a long run is a leak.
// Read as the renderer reads it (a whole number; 1: every 600): "on" turned this line on and the renderer's off.
const uint64_t g_memstats_every = [] {
    const uint64_t n = qilin::rt::env_integer<uint64_t>("TOAD_VK_MEMSTATS").value_or(0);
    return n == 1 ? uint64_t{600} : n;
}();

// An object's kind from its type's name: the last name of a mangled nested name (N2nx3nvn...7TextureE -> Texture).
std::string kind_of(const Object& o) {
    const char* p = typeid(o).name();
    std::string last;
    while (*p) {
        if (*p >= '0' && *p <= '9') {
            const unsigned long n = std::strtoul(p, const_cast<char**>(&p), 10);
            last.assign(p, std::min<size_t>(n, std::strlen(p)));
            p += last.size();
        } else {
            ++p;
        }
    }
    return last.empty() ? typeid(o).name() : last;
}

void log_memstats(uint64_t present) {
    std::map<std::string, uint64_t> kinds;
    size_t objects_total = 0;
    {
        std::shared_lock lk(objects_lock());
        objects_total = objects().size();
        for (const auto& [guest, object] : objects()) kinds[kind_of(*object)]++;
    }
    std::string line;
    for (const auto& [kind, n] : kinds) line += " " + kind + " " + std::to_string(n);
    size_t syncs = 0;
    const auto hc = g_handles.counts();
    const size_t handles = hc.handles, regions = hc.regions, list_commands = hc.commands;
    {
        std::lock_guard lk(g_syncs_lock);
        syncs = g_syncs.size();
    }
    const KernelCounts k = kernel_counts();
    const BufferCounts buffers = buffer_counts();
    log("nvn memstats @%llu: objects %zu:%s | command handles %zu regions %zu commands %zu | syncs %zu | buffers %zu of "
        "%zu | texture keys %zu | guest heap %.2f GiB | GPU addresses %.1f GiB | kernel region %.1f MiB, threads %llu live of %llu made, handles %llu",
        static_cast<unsigned long long>(present), objects_total, line.c_str(), handles, regions, list_commands, syncs,
        buffers.used, buffers.places, texture_key_count(), double(heap_size()) / double(1ull << 30),
        double(gpu_addresses_given()) / double(1ull << 30), double(k.region_bytes) / (1024.0 * 1024.0),
        static_cast<unsigned long long>(k.threads_live), static_cast<unsigned long long>(k.threads_made),
        static_cast<unsigned long long>(k.handles));
}

// ---- windows ----------------------------------------------------------------------------------------------------

struct Window : Object {
    std::vector<uint64_t> textures;
    int active = 0, next = 0, interval = 1;
    int32_t crop[4]{};
};

void WindowInitialize(CPU& c) {  // NVNboolean (NVNwindow*, const NVNwindowBuilder*)
    const uint64_t guest = c.x[0], builder = c.x[1];
    auto& w = make<Window>(guest);
    const int n = int(driver(c, "nvnWindowBuilderGetNumTextures", {builder}));
    for (int k = 0; k < n; k++) w.textures.push_back(object_id(driver(c, "nvnWindowBuilderGetTexture", {builder, uint64_t(k)})));
    w.active = int(driver(c, "nvnWindowBuilderGetNumActiveTextures", {builder}));
    if (w.active <= 0 || w.active > n) w.active = n;
    w.interval = int(driver(c, "nvnWindowBuilderGetPresentInterval", {builder}));
    // The crop starts as the whole texture (what nvnWindowGetCrop answers before any SetCrop).
    if (n > 0)
        if (const auto* t = get<Texture>(w.textures[0]))
            w.crop[2] = int32_t(t->layout.width), w.crop[3] = int32_t(t->layout.height);
    pacing::set_present_interval(w.interval);
    window_textures(w.textures);
    log("nvn: window %llx: %d textures (%d active), present interval %d", static_cast<unsigned long long>(guest), n,
        w.active, w.interval);
    c.x[0] = 1;
}

void WindowFinalize(CPU& c) { destroy(c.x[0]); }

int next_texture(Window* w) {
    if (!w || w->active <= 0) return 0;
    const int index = w->next;
    w->next = (w->next + 1) % w->active;
    return index;
}

// NVNwindowAcquireTextureResult (NVNwindow*, NVNsync* textureAvailableSync, int* textureIndex): 0, success
void WindowAcquireTexture(CPU& c) {
    const int index = next_texture(get<Window>(c.x[0]));
    if (c.x[2]) st<int32_t>(c.x[2], index);
    c.x[0] = 0;
}

// NVNqueueAcquireTextureResult (NVNqueue*, NVNwindow*, int* textureIndex): 0, success
void QueueAcquireTexture(CPU& c) {
    const int index = next_texture(get<Window>(c.x[1]));
    if (c.x[2]) st<int32_t>(c.x[2], index);
    c.x[0] = 0;
}

void WindowGetNumTextures(CPU& c) {
    const auto* w = get<Window>(c.x[0]);
    c.x[0] = w ? w->textures.size() : 0;
}

void WindowGetNumActiveTextures(CPU& c) {
    const auto* w = get<Window>(c.x[0]);
    c.x[0] = w ? uint64_t(w->active) : 0;
}

void WindowSetNumActiveTextures(CPU& c) {
    if (auto* w = get<Window>(c.x[0])) {
        const auto count = int(w->textures.size());
        w->active = count ? std::clamp(int32_t(c.x[1]), 1, count) : 0;
        w->next = w->active ? w->next % w->active : 0;
    }
}

void WindowGetPresentInterval(CPU& c) {
    const auto* w = get<Window>(c.x[0]);
    c.x[0] = w ? uint64_t(w->interval) : 1;
}

void WindowSetPresentInterval(CPU& c) {
    if (auto* w = get<Window>(c.x[0])) {
        w->interval = int(c.x[1]);
        pacing::set_present_interval(w->interval);
    }
}

// The part of the window's texture shown: the renderer copies only it to the display (render::present's crop).
void WindowSetCrop(CPU& c) {  // (NVNwindow*, int x, int y, int width, int height)
    auto* w = get<Window>(c.x[0]);
    if (!w) return;
    int32_t crop[4];
    for (int k = 0; k < 4; k++) crop[k] = int32_t(c.x[1 + k]);
    if (std::memcmp(crop, w->crop, sizeof crop) != 0)
        log("nvn: window crop %d,%d %dx%d", crop[0], crop[1], crop[2], crop[3]);
    std::memcpy(w->crop, crop, sizeof crop);
}

void WindowGetCrop(CPU& c) {  // (const NVNwindow*, NVNrectangle* crop)
    if (const auto* w = get<Window>(c.x[0]); w && c.x[1])
        for (int k = 0; k < 4; k++) st<int32_t>(c.x[1] + 4 * k, w->crop[k]);
}



void QueuePresentTexture(CPU& c) {  // (NVNqueue*, NVNwindow*, int textureIndex)
    const auto* w = get<Window>(c.x[1]);
    const int32_t index = int32_t(c.x[2]);
    if (!w || index < 0 || static_cast<std::size_t>(index) >= w->textures.size()) return;
    const uint64_t texture = w->textures[static_cast<std::size_t>(index)];
    if (!texture) return;
    // The display's flip: the game goes on once its frame would be shown (on the console, it waits for the next
    // texture or the vsync event), at 60 Hz over the present interval, or at the player's frame cap. The renderer
    // gets the flip's time with the frame, to show it then.
    qilin::rt::game_frame_ends();
    const uint64_t flip = pacing::schedule_present();
    static const bool red = [] {  // TOAD_DEBUG_PRESENT_RED=1: a red window texture, to test the present path
        const char* v = std::getenv("TOAD_DEBUG_PRESENT_RED");
        return v && *v == '1';
    }();
    const render::Rect crop{w->crop[0], w->crop[1], uint32_t(std::max(w->crop[2], 0)), uint32_t(std::max(w->crop[3], 0))};
    render::present(texture, flip, crop);
    if (red) {  // after the present: the game's next frames draw over it
        auto list = std::make_shared<render::CommandList>();
        for (uint64_t t : w->textures) {
            list->commands.push_back(list->keep(render::SetRenderTargets{{t}, 0, {}}));
            list->commands.push_back(render::ClearColor{0, {1, 0, 0, 1}, 0xF});
        }
        const std::shared_ptr<const render::CommandList> lists[] = {list};
        render::submit(lists);
    }
#if TOAD_REPLAY
    replay::on_present();  // a capture waits here until the main thread has the picture
#endif
    if (flip) {
        const qilin::rt::Waiting waiting(qilin::rt::WaitFor::pace);
        pacing::sleep_until(pacing::next_start(flip));  // (its flip, or as late as the next frame can begin)
    }
    render::flipped(pacing::now_ns());
    // A replay whose threads take turns: all the GPU work so far is done first, so what its shaders wrote back to
    // guest memory (a luminance the game reads for its exposure) is there from the next frame on, never sooner or
    // later. Then the others have the rest of the frame's time (the game's own loop may wait for the GPU on the host
    // and never in the kernel).
    if (KThread* self = self_thread(); self && sched::on()) {
        render::finish();
        sched::presented(*self);
    }
    const uint64_t n = ++g_presents;
    g_frame.store(n, std::memory_order_relaxed);
    if ((n & (n - 1)) == 0) {
        log("nvn: present #%llu", static_cast<unsigned long long>(n));
        if (g_count_commands) log_count_commands(n);
    }
    if (g_memstats_every && n % g_memstats_every == 0) log_memstats(n);
}

}  // namespace

void fit_viewports(float scale, float side) { t_fit_scale = scale, t_fit_side = side; }


void capture_scene(const SceneCapture& scene, ScenePhase phase) {
    if (phase == ScenePhase::depth) {
        g_pending_scene_depth = render_texture(scene.depth);
        return;
    }
    if (phase == ScenePhase::begin_composite) {
        g_scene_color = render_texture(scene.color);
        g_scene_command_buffer = 0;
        return;
    }
    const uint64_t command_buffer = std::exchange(g_scene_command_buffer, 0);
    const auto color = std::exchange(g_scene_color, 0);
    SceneCapture captured = scene;
    captured.color = color;
    captured.depth = render_texture(scene.depth);
    if (command_buffer && get<Texture>(color) && get<Texture>(captured.depth)) {
        record(command_buffer, std::move(captured));
    } else {
        static std::atomic<int> misses{0};
        if (misses.fetch_add(1, std::memory_order_relaxed) < 4)
            log("fsr3: scene capture missed view %u (command buffer %llx, colour %llx, depth %llx)", scene.view,
                static_cast<unsigned long long>(command_buffer), static_cast<unsigned long long>(color),
                static_cast<unsigned long long>(captured.depth));
    }
}

void stat_program(uint32_t stages, uint32_t translated) {
    if (!g_count_commands) return;
    g_programs++;
    g_program_stages += stages;
    g_program_translated += translated;
}

void count_command(size_t index) { g_recorded[index]++; }

void record_counter(uint64_t command_buffer, render::CounterReport report) {
    if (auto* cb = get<CommandBuffer>(command_buffer)) {
        cb->recording.counters.push_back(report);
    }
}

void record_stencil(uint64_t command_buffer, uint32_t faces, uint32_t render::StencilValues::* field, uint32_t value) {
    if (auto* cb = get<CommandBuffer>(command_buffer)) {
        if (faces & 1) cb->stencil.front.*field = value;
        if (faces & 2) cb->stencil.back.*field = value;
        cb->add(cb->stencil);
    }
}

NX_HLE("nvnCommandBufferInitialize", CommandBufferInitialize);
NX_HLE("nvnCommandBufferFinalize", CommandBufferFinalize);
NX_HLE("nvnCommandBufferBeginRecording", CommandBufferBeginRecording);
NX_HLE("nvnCommandBufferEndRecording", CommandBufferEndRecording);
NX_HLE("nvnCommandBufferAddCommandMemory", AddCommandMemory);
NX_HLE("nvnCommandBufferAddControlMemory", AddControlMemory);
NX_HLE("nvnCommandBufferGetCommandMemoryUsed", (memory_query<true, 0>));
NX_HLE("nvnCommandBufferGetCommandMemorySize", (memory_query<true, 1>));
NX_HLE("nvnCommandBufferGetCommandMemoryFree", (memory_query<true, 2>));
NX_HLE("nvnCommandBufferGetControlMemoryUsed", (memory_query<false, 0>));
NX_HLE("nvnCommandBufferGetControlMemorySize", (memory_query<false, 1>));
NX_HLE("nvnCommandBufferGetControlMemoryFree", (memory_query<false, 2>));
NX_HLE("nvnCommandBufferSetRenderTargets", SetRenderTargets);
NX_HLE("nvnCommandBufferClearColor", ClearColor);
NX_HLE("nvnCommandBufferClearDepthStencil", ClearDepthStencil);
NX_HLE("nvnCommandBufferSetViewport", SetViewport);
NX_HLE("nvnCommandBufferSetViewports", SetViewports);
NX_HLE("nvnCommandBufferSetScissor", SetScissor);
NX_HLE("nvnCommandBufferSetScissors", SetScissors);
NX_HLE("nvnCommandBufferCopyTextureToTexture", CopyTextureToTexture);
NX_HLE("nvnCommandBufferCallCommands", CallCommands);
NX_HLE("nvnSyncInitialize", SyncInitialize);
NX_HLE("nvnSyncFinalize", SyncFinalize);
NX_HLE("nvnSyncWait", SyncWait);
NX_HLE("nvnQueueInitialize", QueueInitialize);
NX_HLE("nvnQueueFinalize", QueueFinalize);
NX_HLE("nvnQueueSubmitCommands", QueueSubmitCommands);
NX_HLE("nvnQueueFlush", QueueFlush);
NX_HLE("nvnQueueFinish", QueueFinish);
NX_HLE("nvnQueueFenceSync", QueueFenceSync);
NX_HLE("nvnQueueWaitSync", QueueWaitSync);
NX_HLE("nvnCommandBufferClearTexture", ClearTexture<0>);
NX_HLE("nvnCommandBufferClearTexturei", ClearTexture<1>);
NX_HLE("nvnCommandBufferClearTextureui", ClearTexture<2>);
NX_HLE("nvnQueuePresentTexture", QueuePresentTexture);
NX_HLE("nvnQueueAcquireTexture", QueueAcquireTexture);
NX_HLE("nvnWindowInitialize", WindowInitialize);
NX_HLE("nvnWindowFinalize", WindowFinalize);
NX_HLE("nvnWindowAcquireTexture", WindowAcquireTexture);
NX_HLE("nvnWindowGetNumTextures", WindowGetNumTextures);
NX_HLE("nvnWindowGetNumActiveTextures", WindowGetNumActiveTextures);
NX_HLE("nvnWindowSetNumActiveTextures", WindowSetNumActiveTextures);
NX_HLE("nvnWindowGetPresentInterval", WindowGetPresentInterval);
NX_HLE("nvnWindowSetPresentInterval", WindowSetPresentInterval);
NX_HLE("nvnWindowSetCrop", WindowSetCrop);
NX_HLE("nvnWindowGetCrop", WindowGetCrop);

}  // namespace nx::nvn
