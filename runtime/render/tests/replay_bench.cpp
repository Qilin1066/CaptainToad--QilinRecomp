// Plays a recording of the game's frames (recording.hpp) on the renderer without the game or a window, over and over, and
// says what a frame costs the thread that replays it. Two builds of the renderer are compared by their numbers on the same
// file, run in turn (replay_ab.py), and by their pictures' checksums.
//   toad_replay_bench <file> [--rounds n] [--cpu n] [--picture-every n] [--frames n]
// Output, a line a round:  round 1: cycles/frame 1234567  median 1200000  ms 0.512  p95 0.7  pictures 0123456789abcdef
// (Cycles: the processor's own count of what the thread ran, waits left out.) The last line, "best", takes each
// frame at its fewest cycles in any round: some of what else the computer did meanwhile is left out.
// With --count: what a frame asks of the graphics card, in numbers that don't vary with what else the computer does.
// With --passes <frame>: that frame's passes one by one, with their targets, draws, pixels shaded and pixels that passed the tests.
// With --hitches: the dearest frames of the first two rounds (the first: everything new) and what they spent their time on.
// With --fsr3 <mode> [--generate]: as with that setting (frames recorded with it off: without its jitter).
// With --scene, --frame and --window <percent>: as if the game had drawn its 3D scene, its frame buffer (the scene composed,
// and the HUD) or the window's picture at that much of the recorded size (targets, viewports and the sizes its shaders are
// told). For the graphics card's work and a look at the picture; the game itself rounds some sizes otherwise. --smaa, --fsr1, --anisotropy <n>: with those on. --one-step: the picture enlarged in one step (set_one_step). --screen <lines>:
// a 16:9 display of so many, else 1080. --save <file.ppm>: the last picture.
// With --stepped a frame is played for each line read, and its cycles answered: two builds take turns frame by frame. Not a test: it needs a recording.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "nx/fsr3_config.hpp"
#include "nx/pacing/pacing.hpp"
#include "nx/render/pipelines.hpp"
#include "nx/render/present.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "recording.hpp"
#include "render_internal.hpp"
#include "vk_count.hpp"

#if defined(_WIN32)
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#undef near
#undef far
#else
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#endif

namespace {

using namespace nx::render;
using namespace nx::render::detail;

struct Step {
    Recorded kind = Recorded::present;
    uint64_t at = 0;                  // page: its address
    const uint8_t* bytes = nullptr;   // page: the content; else null
    std::shared_ptr<const CommandList> list;
    TextureId texture = 0;
    uint64_t pool = 0;
    uint32_t index = 0;
    TextureDesc desc;
    TextureView view;
    SamplerDesc sampler;
    std::vector<ShaderStage> stages;
    Rect crop;
    const uint8_t* memory = nullptr;
};

std::map<uint64_t, const uint8_t*> g_resolved;

// The thread's own processor time: cycles where the system counts them, else nanoseconds.
uint64_t thread_cycles() {
#if defined(_WIN32)
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return uint64_t(t.tv_sec) * 1'000'000'000u + uint64_t(t.tv_nsec);
#endif
}

// The recorded pages at the addresses they had. False: something of this program's own lies there.
bool take_memory(const std::vector<uint64_t>& pages) {
    constexpr uint64_t kGrain = 65536;
    for (size_t k = 0; k < pages.size();) {
        const uint64_t from = pages[k] / kGrain * kGrain;
        uint64_t to = from + kGrain;
        for (; k < pages.size() && pages[k] < to + kGrain; ++k) to = std::max(to, pages[k] / kGrain * kGrain + kGrain);
#if defined(_WIN32)
        void* const got = VirtualAlloc(reinterpret_cast<void*>(uintptr_t(from)), size_t(to - from), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        void* const got = mmap(reinterpret_cast<void*>(uintptr_t(from)), size_t(to - from), PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
        if (reinterpret_cast<uintptr_t>(got) != from) return false;
    }
    return true;
}

uint64_t checksum(const std::vector<uint8_t>& bytes, uint64_t h) {
    for (size_t k = 0; k + 8 <= bytes.size(); k += 8) {
        uint64_t v;
        std::memcpy(&v, bytes.data() + k, 8);
        h = mixed(h, v);
    }
    return h;
}

void print_counts(const vk_count::Counts& c, size_t frames) {
    const double n = double(frames);
    const auto each = [&](uint64_t v) { return double(v) / n; };
    const auto mib = [&](uint64_t v) { return double(v) / n / 1048576.0; };
    const vk_count::Attachments all = c.all_targets();
    std::printf("count a frame: passes %.2f (nothing drawn %.2f)  draws %.1f  pipeline binds %.1f  set binds %.1f  descriptors written %.1f\n",
                each(c.passes), each(c.empty_passes), each(c.draws), each(c.pipeline_binds), each(c.set_binds), each(c.descriptor_writes));
    std::printf("count a frame: states %.1f  barriers %.2f (images %.2f)  copies %.2f (%.2f MiB)  dispatches %.2f\n", each(c.states),
                each(c.barriers), each(c.image_barriers), each(c.copies), mib(c.copied_bytes), each(c.dispatches));
    std::printf("count a frame: targets loaded %.2f (%.2f MiB)  cleared %.2f  stored %.2f (%.2f MiB)\n", each(all.loaded), mib(all.loaded_bytes),
                each(all.cleared), each(all.stored), mib(all.stored_bytes));
    if (c.unstored) std::printf("count a frame: depth not stored %.2f\n", each(c.unstored));
    if (c.unstored_colors + c.hidden)
        std::printf("count a frame: colour targets not stored %.2f, hidden and not loaded %.2f\n", each(c.unstored_colors), each(c.hidden));
    if (c.lost_writes) std::printf("%llu DRAWS WROTE WHAT THEIR PASS DOESN'T STORE\n", static_cast<unsigned long long>(c.lost_writes));
    std::printf("count a frame: vertices %.0f  pixels shaded %.0f  compute %.0f\n", each(c.vertices), each(c.fragments), each(c.computed));
    for (const auto& [format, t] : c.targets)
        std::printf("  VkFormat %d: loaded %.2f (%.2f MiB)  cleared %.2f  stored %.2f (%.2f MiB)\n", int(format), each(t.loaded), mib(t.loaded_bytes),
                    each(t.cleared), each(t.stored), mib(t.stored_bytes));
}

// Pages the system gave this process, or gave back to it, so far (0: not told).
uint64_t page_faults() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS m{};
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m) ? m.PageFaultCount : 0;
#else
    rusage u{};
    return getrusage(RUSAGE_SELF, &u) == 0 ? uint64_t(u.ru_minflt) + uint64_t(u.ru_majflt) : 0;
#endif
}

struct PlayedFrame {
    size_t frame = 0;
    double ms = 0;
    uint64_t cycles = 0;
    vk_count::Counts counts;
    uint32_t textures = 0, programs = 0;
    uint64_t faults = 0;
};

void print_hitches(std::vector<PlayedFrame> costs, int round) {
    std::vector<double> times, pace;
    for (const PlayedFrame& f : costs) times.push_back(f.ms), pace.push_back(double(f.cycles) / f.ms);
    std::ranges::sort(times), std::ranges::sort(pace);
    // Time in which the thread neither ran nor was in the driver: another program had the processor, or it waited for the
    // renderer's own workers. (The pace of a frame in which it ran all the time: near the fastest.)
    const double running = pace[pace.size() * 9 / 10];
    const auto held = [](const PlayedFrame& f) {
        double ms = 0;
        for (const double h : f.counts.held_ms) ms += h;
        return ms;
    };
    const auto own = [&](const PlayedFrame& f) { return std::min(f.ms, std::max(double(f.cycles) / running, held(f))); };
    std::printf("hitches, round %d: median %.2f ms, 99 %% %.2f ms, worst %.2f ms\n", round, times[times.size() / 2],
                times[times.size() * 99 / 100], times.back());
    std::ranges::sort(costs, std::greater(), own);  // (what else the computer did isn't the renderer's hitch)
    for (size_t k = 0; k < std::min(costs.size(), std::max<size_t>(costs.size() / 100, 5)); ++k) {
        const PlayedFrame& f = costs[k];
        std::printf("  frame %zu: %.2f ms, %.2f of them the thread's own;", f.frame, f.ms, own(f));
        for (uint32_t h = 0; h < vk_count::kHeldCount; ++h) {
            if (f.counts.held_ms[h] >= 0.05) std::printf("  %s %.2f (%llu)", vk_count::kHeldNames[h], f.counts.held_ms[h], static_cast<unsigned long long>(f.counts.held[h]));
        }
        std::printf("  the rest %.2f;  textures handed over %u, programs %u, copied %.1f MiB, allocated %.1f MiB, page faults %llu, cycles %.1f million\n", own(f) - held(f), f.textures,
                    f.programs, double(f.counts.copied_bytes) / 1048576.0, double(f.counts.allocated_bytes) / 1048576.0,
                    static_cast<unsigned long long>(f.faults), double(f.cycles) / 1e6);
    }
}

// What the game's hooks add to its commands with FSR 3 on, for frames recorded with it off: the scene's depth named before
// its first pass, and the scene captured once it is composed. The camera is made up and stands still: the pictures are
// good for comparing two builds, not for looking at. Returns the scenes added.
size_t capture_scenes(std::vector<std::vector<Step>>& frames, bool scaled) {
    std::map<TextureId, TextureDesc> made;
    size_t added = 0;
    for (auto& frame : frames) {
        TextureId depth = 0, scene = 0;
        bool done = false;
        for (Step& s : frame) {
            if (s.kind == Recorded::create) made[s.texture] = s.desc;
            if (s.kind != Recorded::submit || done) continue;
            auto with = std::make_shared<CommandList>();
            std::vector<std::span<const Command>> parts;  // (valid as long as the recording's stretches: to the end)
            append_stretches(*s.list, parts);
            for (const auto part : parts)
                for (const Command& c : part) {
                    if (const auto* const t = std::get_if<Boxed<SetRenderTargets>>(&c)) {
                        const SetRenderTargets& to = **t;
                        if (!depth && to.colors.size() == 4 && to.depth) with->commands.push_back(SceneDepth{depth = to.depth});
                        scene = depth && to.colors.size() == 1 && !to.depth && made[to.colors[0]].nvn_format == 0x3d ? to.colors[0] : 0;
                    }
                    with->commands.push_back(c);
                    const bool drew = std::holds_alternative<Draw>(c) || std::holds_alternative<DrawIndexed>(c);
                    if (!drew || !scene || done) continue;
                    nx::SceneCapture capture;
                    capture.color = scene, capture.depth = depth;
                    capture.output_width = scaled ? 1920 : made[scene].width, capture.output_height = scaled ? 1080 : made[scene].height;
                    capture.camera = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, -100};
                    capture.near_plane = 1, capture.far_plane = 10000, capture.fov_y = 0.8f;
                    const float f = 1 / std::tan(capture.fov_y / 2);
                    capture.projection = {f * 9 / 16, 0, 0, 0, 0, f, 0, 0, 0, 0, -10001.0f / 9999, -20000.0f / 9999, 0, 0, -1, 0};
                    with->commands.push_back(with->keep(std::move(capture)));
                    done = true, ++added;
                }
            s.list = std::move(with);
        }
    }
    return added;
}

// --scene, --frame, --window: how large each target is, in shares of what was recorded.
struct Sizes {
    double scene = 1, frame = 1, window = 1;
    using Both = std::pair<double, double>;        // of the width and of the height, whole pixels
    using Extent = std::pair<uint32_t, uint32_t>;
    std::map<TextureId, Both> share;               // now, by texture
    std::map<Extent, Extent> known;                // sizes the targets have, levels too, and what they become
    std::vector<std::vector<uint8_t>> pages;
    std::set<TextureId> buffers;                   // the frame buffer: 10 bits a colour, drawn into alone and without depth

    static uint32_t scaled(uint32_t n, double by) { return std::max(1u, uint32_t(std::lround(n * by))); }
    Both both(TextureId id, const TextureDesc& d) const {
        const double by = of(id, d);
        return {double(scaled(d.width, by)) / d.width, double(scaled(d.height, by)) / d.height};
    }
    bool any() const { return scene != 1 || frame != 1 || window != 1; }
    double of(TextureId id, const TextureDesc& d) const {
        if (!d.render_target && !d.window) return 1;
        if (d.window) return window;
        if (buffers.contains(id)) return frame;
        const double shape = double(d.width) / d.height;  // (the shadow map is square, the exposure's targets are a few pixels)
        return shape > 1.3 && shape < 1.9 && d.height >= 8 ? scene : 1;
    }
    static Rect rect(Rect r, Both by) {
        const auto x1 = int32_t(std::lround((r.x + double(r.w)) * by.first)), y1 = int32_t(std::lround((r.y + double(r.h)) * by.second));
        r.x = int32_t(std::lround(r.x * by.first)), r.y = int32_t(std::lround(r.y * by.second));
        r.w = uint32_t(x1 - r.x), r.h = uint32_t(y1 - r.y);
        return r;
    }
    // Sizes among a shader's constants: (width, height) and (1 / width, 1 / height) side by side.
    void constants(uint8_t* bytes, size_t size) const {
        const auto near = [](double a, double b) { return std::abs(a - b) <= b * 1e-6; };
        for (size_t at = 0; at + 8 <= size; at += 4) {
            float v[2];
            std::memcpy(v, bytes + at, 8);
            if (!(v[0] > 0) || !(v[1] > 0) || (v[0] < 8 && v[0] > 0.125f)) continue;
            for (const auto& [wh, now] : known) {
                const auto [w, h] = wh;
                const bool sizes = near(v[0], w) && near(v[1], h), texels = near(v[0], 1.0 / w) && near(v[1], 1.0 / h);
                if (!sizes && !texels) continue;
                v[0] = float(now.first), v[1] = float(now.second);
                if (texels) v[0] = 1 / v[0], v[1] = 1 / v[1];
                std::memcpy(bytes + at, v, 8), at += 4;
                break;
            }
        }
    }
    void apply(std::vector<std::vector<Step>>& frames) {
        std::map<TextureId, TextureDesc> made;
        for (auto& f : frames)
            for (Step& s : f) {
                if (s.kind == Recorded::create) made[s.texture] = s.desc;
                if (s.kind != Recorded::submit) continue;
                std::vector<std::span<const Command>> parts;
                append_stretches(*s.list, parts);
                for (const auto part : parts)
                    for (const Command& c : part)
                        if (const auto* const t = std::get_if<Boxed<SetRenderTargets>>(&c); t && (*t)->colors.size() == 1 && !(*t)->depth && made[(*t)->colors[0]].nvn_format == 0x3d)
                            buffers.insert((*t)->colors[0]);
            }
        for (auto& f : frames)
            for (Step& s : f)
                if (const double by = s.kind == Recorded::create ? of(s.texture, s.desc) : 1; by != 1)
                    for (uint32_t l = 0; l < 6 && s.desc.height >> l >= 8; ++l)
                        known[{s.desc.width >> l, s.desc.height >> l}] = {std::max(1u, scaled(s.desc.width, by) >> l), std::max(1u, scaled(s.desc.height, by) >> l)};
        std::map<const uint8_t*, const uint8_t*> done;
        Both by{1, 1};
        SetViewport viewport;
        SetScissor scissor;
        const auto share_of = [&](TextureId id) { return share.contains(id) ? share[id] : Both{1, 1}; };
        for (auto& f : frames)
            for (Step& s : f) {
                if (s.bytes) {
                    const uint8_t*& now = done[s.bytes];
                    if (!now) {
                        std::vector<uint8_t> page(s.bytes, s.bytes + kRecordedPage);
                        constants(page.data(), page.size());
                        pages.push_back(std::move(page)), now = pages.back().data();
                    }
                    s.bytes = now;
                }
                if (s.kind == Recorded::create) {
                    share[s.texture] = both(s.texture, s.desc);
                    if (const auto [x, y] = share[s.texture]; x != 1 || y != 1) {
                        s.desc.width = scaled(s.desc.width, x), s.desc.height = scaled(s.desc.height, y);
                        s.desc.memory = nullptr, s.desc.storage_size = 0, s.desc.cpu_visible = false;
                    }
                }
                if (s.kind == Recorded::present) s.crop = rect(s.crop, share_of(s.texture));
                if (s.kind != Recorded::submit) continue;
                auto with = std::make_shared<CommandList>();
                std::vector<std::span<const Command>> parts;  // (valid as long as the recording's stretches: to the end)
                append_stretches(*s.list, parts);
                const auto shape = [&] {
                    with->commands.push_back(SetViewport{float(viewport.x * by.first), float(viewport.y * by.second), float(viewport.w * by.first), float(viewport.h * by.second)});
                    with->commands.push_back(SetScissor{rect(scissor.rect, by)});
                };
                for (const auto part : parts)
                    for (const Command& c : part) {
                        if (const auto* const v = std::get_if<SetViewport>(&c)) {
                            viewport = *v, shape();
                        } else if (const auto* const r = std::get_if<SetScissor>(&c)) {
                            scissor = *r, shape();
                        } else if (const auto* const copy = std::get_if<Boxed<CopyTexture>>(&c)) {
                            CopyTexture to = **copy;
                            to.src_rect = rect(to.src_rect, share_of(to.src)), to.dst_rect = rect(to.dst_rect, share_of(to.dst));
                            with->commands.push_back(with->keep(std::move(to)));
                        } else if (const auto* const clear = std::get_if<Boxed<ClearTexture>>(&c)) {
                            ClearTexture to = **clear;
                            to.rect = rect(to.rect, share_of(to.texture));
                            with->commands.push_back(with->keep(std::move(to)));
                        } else if (const auto* const update = std::get_if<Boxed<UpdateUniformBuffer>>(&c)) {
                            UpdateUniformBuffer to = **update;
                            constants(to.data.data(), to.data.size());
                            with->commands.push_back(with->keep(std::move(to)));
                        } else {
                            with->commands.push_back(c);
                            const auto* const t = std::get_if<Boxed<SetRenderTargets>>(&c);
                            if (!t) continue;
                            const SetRenderTargets& to = **t;
                            const Both was = by;
                            by = share_of(to.colors.size() && to.colors[0] ? to.colors[0] : to.depth);
                            if (by != was) shape();
                        }
                    }
                s.list = std::move(with);
            }
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::string path, save;
    bool one_step = false;
    uint32_t screen_lines = 1080;
    Sizes sizes;
    qilin::host::Picture picture;
    float anisotropy = 0;
    int rounds = 5, cpu = -1, picture_every = 25;
    nx::Fsr3Mode fsr3 = nx::Fsr3Mode::off;
    bool generate = false;
    bool stepped = false, count = false, hitches = false;
    size_t most = SIZE_MAX, traced = 0;
    for (int k = 1; k < argc; ++k) {
        const std::string a = argv[k];
        const auto number = [&] { return k + 1 < argc ? std::atoi(argv[++k]) : 0; };
        if (a == "--rounds") rounds = number();
        else if (a == "--cpu") cpu = number();
        else if (a == "--picture-every") picture_every = number();
        else if (a == "--frames") most = size_t(std::max(number(), 1));
        else if (a == "--stepped") stepped = true;
        else if (a == "--count") count = true;
        else if (a == "--passes") traced = size_t(std::max(number(), 0));
        else if (a == "--fsr3" && k + 1 < argc && nx::parse_fsr3_mode(argv[k + 1], fsr3)) ++k;
        else if (a == "--generate") generate = true;
        else if (a == "--hitches") hitches = true;
        else if (a == "--scene" && k + 1 < argc) sizes.scene = std::atof(argv[++k]) / 100;
        else if (a == "--frame" && k + 1 < argc) sizes.frame = std::atof(argv[++k]) / 100;
        else if (a == "--window" && k + 1 < argc) sizes.window = std::atof(argv[++k]) / 100;
        else if (a == "--smaa") picture.smaa = true;
        else if (a == "--fsr1") picture.fsr = true;
        else if (a == "--anisotropy") anisotropy = float(number());
        else if (a == "--one-step") one_step = true;
        else if (a == "--screen") screen_lines = uint32_t(number());
        else if (a == "--save" && k + 1 < argc) save = argv[++k];
        else path = a;
    }
    if (path.empty()) return std::puts("toad_replay_bench <recording> [--rounds n] [--cpu n] [--picture-every n] [--frames n]"), 2;
    std::vector<uint8_t> file;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::error_code ec;
        file.resize(size_t(std::filesystem::file_size(path, ec)));
        file.resize(std::fread(file.data(), 1, file.size(), f));
        std::fclose(f);
    }
    RecordReader in(file.data(), file.data() + file.size());
    const auto head = in.get<RecordingHead>();
    if (!in.good() || std::memcmp(head.magic, RecordingHead{}.magic, sizeof head.magic) != 0)
        return std::printf("%s: not a recording\n", path.c_str()), 1;
    if (head.layout != recording_layout()) return std::printf("%s: made by a build with other structures\n", path.c_str()), 1;

    // Everything read and made ready before anything is timed.
    std::vector<const uint8_t*> contents;
    std::vector<uint64_t> pages;
    std::vector<std::unique_ptr<RecordedShader>> shaders;
    std::vector<std::shared_ptr<const CommandList>> stretches;
    std::vector<std::vector<Step>> frames(1);  // [0]: what they start with
    while (in.more()) {
        Step s;
        s.kind = in.get<Recorded>();
        switch (s.kind) {
            case Recorded::page:
            case Recorded::page_again: {
                s.at = in.get<uint64_t>();
                if (s.kind == Recorded::page) contents.push_back(in.raw(kRecordedPage)), s.bytes = contents.back();
                else if (const uint32_t n = in.get<uint32_t>(); n < contents.size()) s.bytes = contents[n];
                pages.push_back(s.at);
                break;
            }
            case Recorded::shader: shaders.push_back(get_shader(in)); continue;
            case Recorded::stretch: {
                auto l = std::make_shared<CommandList>();
                const uint32_t n = in.get<uint32_t>();
                for (uint32_t k = 0; k < n; ++k)
                    if (!get_command(in, *l)) return std::printf("%s: damaged\n", path.c_str()), 1;
                stretches.push_back(std::move(l));
                continue;
            }
            case Recorded::resolved: s.at = in.get<uint64_t>(), s.memory = in.get<const uint8_t*>(); break;
            case Recorded::create: s.texture = in.get<TextureId>(), s.desc = in.get<TextureDesc>(); break;
            case Recorded::destroy:
            case Recorded::written: s.texture = in.get<TextureId>(); break;
            case Recorded::program: {
                s.at = in.get<uint64_t>();
                const uint32_t n = in.get<uint32_t>();
                for (uint32_t k = 0; k < n && in.good(); ++k) {
                    const auto number = in.get<uint32_t>();
                    const auto code = in.get<const uint8_t*>();
                    s.stages.push_back({number < shaders.size() ? &shaders[number]->info : nullptr, code});
                }
                break;
            }
            case Recorded::texture_entry:
                s.pool = in.get<uint64_t>(), s.index = in.get<uint32_t>(), s.texture = in.get<TextureId>(), s.view = in.get<TextureView>();
                break;
            case Recorded::sampler_entry: s.pool = in.get<uint64_t>(), s.index = in.get<uint32_t>(), s.sampler = in.get<SamplerDesc>(); break;
            case Recorded::submit: {
                auto l = std::make_shared<CommandList>();
                const uint32_t n = in.get<uint32_t>();
                for (uint32_t k = 0; k < n && in.good(); ++k)
                    if (const uint32_t number = in.get<uint32_t>(); number < stretches.size()) l->call(stretches[number]);
                s.list = std::move(l);
                break;
            }
            case Recorded::present: s.texture = in.get<TextureId>(), s.crop = in.get<Rect>(); break;
            case Recorded::playing: break;
            default: return std::printf("%s: damaged\n", path.c_str()), 1;
        }
        const Recorded kind = s.kind;
        if (kind != Recorded::playing) frames.back().push_back(std::move(s));
        if (kind == Recorded::playing || (kind == Recorded::present && in.more())) frames.emplace_back();
    }
    // (A recording cut short: up to its last whole frame.)
    while (frames.size() > 1 && (frames.back().empty() || frames.back().back().kind != Recorded::present)) frames.pop_back();
    if (frames.size() < 2) return std::printf("%s: no whole frame\n", path.c_str()), 1;
    if (frames.size() - 1 > most) frames.resize(most + 1);
    std::ranges::sort(pages);
    pages.erase(std::ranges::unique(pages).begin(), pages.end());
    if (!take_memory(pages)) return std::puts("the recorded addresses aren't free in this program"), 1;
    // A texture whose texels weren't recorded wasn't used: nobody is to read ahead from where they were.
    const auto recorded = [&](const uint8_t* memory, uint64_t size) {
        const uint64_t from = reinterpret_cast<uintptr_t>(memory) / kRecordedPage * kRecordedPage;
        const uint64_t n = (reinterpret_cast<uintptr_t>(memory) + size - from + kRecordedPage - 1) / kRecordedPage;
        const auto it = std::ranges::lower_bound(pages, from);
        return uint64_t(pages.end() - it) >= n && n && it[std::ptrdiff_t(n - 1)] == from + (n - 1) * kRecordedPage;
    };
    for (auto& f : frames)
        for (Step& s : f)
            if (s.kind == Recorded::create && s.desc.memory && !recorded(s.desc.memory, s.desc.storage_size)) s.desc.memory = nullptr;
    if (sizes.any()) sizes.apply(frames);

#if defined(_WIN32)
    if (cpu >= 0) SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#else
    (void)cpu;
#endif
    PipelineOptions pipelines;
    pipelines.missing = MissingPipeline::wait;
    pipelines.disk_cache = pipelines.prewarm = pipelines.manifest = pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = screen_lines * 16 / 9, options.height = screen_lines;
    if (count || traced) vk_count::set_environment("TOAD_VK_STATISTICS", "1");
    qilin::host::Display display(options);
    if (picture.smaa || picture.fsr) display.set_picture(picture);
    if (fsr3 != nx::Fsr3Mode::off) {
        size_t captures = 0;
        for (const auto& l : stretches)
            for (const Command& c : l->commands) captures += std::holds_alternative<Boxed<nx::SceneCapture>>(c);
        if (generate) vk_count::set_environment("TOAD_FSR3_TRACE", "1");  // (made without a screen fast enough to show it)
        nx::configure_fsr3(fsr3, generate, display.gpu().fsr3_storage_images);
        nx::pacing::set_fixed_time(true);
        std::printf("FSR 3 with %zu scenes captured in the recording, %zu made up\n", captures,
                    captures ? 0 : capture_scenes(frames, fsr3 != nx::Fsr3Mode::native));
    }
    if (count) {  // (what a device without a format has to decode: texture_data.cpp)
        std::map<uint32_t, std::pair<size_t, uint64_t>> formats;
        std::set<TextureId> seen;
        for (const auto& frame : frames)
            for (const Step& s : frame)
                if (s.kind == Recorded::create && !s.desc.render_target && !s.desc.window && s.desc.memory && seen.insert(s.texture).second)
                    ++formats[s.desc.nvn_format].first, formats[s.desc.nvn_format].second += s.desc.storage_size;
        for (const auto& [format, held] : formats)
            std::printf("count: textures of NVN format 0x%x: %zu, %.2f MiB as the game holds them\n", format, held.first, double(held.second) / (1 << 20));
    }
    if (count || hitches || traced) vk_count::watch(display.gpu().device, count);
    set_one_step(one_step);
    set_window_origin(head.window_origin), set_depth_mode(head.depth_mode), set_anisotropy(anisotropy > 0 ? anisotropy : head.anisotropy);
    set_address_resolver([](uint64_t gpu) -> const uint8_t* {
        const auto it = g_resolved.find(gpu);
        return it == g_resolved.end() ? nullptr : it->second;
    });
    const char* const keep = std::getenv("TOAD_KEEP_BUFFERS");
    if (head.keep_to && !(keep && *keep == '0'))
        set_keep_buffers(reinterpret_cast<const void*>(uintptr_t(head.keep_from)), reinterpret_cast<const void*>(uintptr_t(head.keep_to)));
    attach(display);

    // The game's side of a frame: not timed.
    std::map<TextureId, TextureDesc> alive;
    const auto hand_over = [&](const Step& s) {
        switch (s.kind) {
            case Recorded::page:
            case Recorded::page_again:
                if (std::memcmp(reinterpret_cast<const void*>(uintptr_t(s.at)), s.bytes, kRecordedPage) != 0)
                    std::memcpy(reinterpret_cast<void*>(uintptr_t(s.at)), s.bytes, kRecordedPage);
                break;
            case Recorded::resolved: g_resolved[s.at] = s.memory; break;
            case Recorded::create: create_texture(s.texture, s.desc), alive[s.texture] = s.desc; break;
            case Recorded::destroy: destroy_texture(s.texture), alive.erase(s.texture); break;
            case Recorded::written: texture_written(s.texture); break;
            case Recorded::program:
                if (s.stages.empty()) destroy_program(s.at);
                else create_program(s.at, s.stages);
                break;
            case Recorded::texture_entry: register_texture(s.pool, s.index, s.texture, s.view); break;
            case Recorded::sampler_entry: register_sampler(s.pool, s.index, s.sampler); break;
            case Recorded::submit: submit({&s.list, 1}); break;
            case Recorded::present: present(s.texture, 0, s.crop); break;
            default: break;
        }
    };
    const auto play = [&](size_t n, uint64_t& cycles, double& ms) {
        cycles = 0, ms = 0;
        const auto timed = [&] {
            const uint64_t c = thread_cycles();
            const auto t = std::chrono::steady_clock::now();
            pump();
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
            cycles += thread_cycles() - c;
        };
        // (Each submission replayed with memory as it was then: what comes after may write over it.)
        for (const Step& s : frames[n]) {
            hand_over(s);
            if (s.kind == Recorded::submit || s.kind == Recorded::present) timed();
        }
    };
    uint64_t cycles = 0;
    size_t pictures_between = 0;
    double ms = 0;
    for (const Step& s : frames[0]) hand_over(s);
    pump();
    for (int k = 0; k < 300; ++k) pump_wait(1000);  // (a course loads for seconds before its first picture)
    std::printf("%zu frames, %zu pages of %zu contents, %zu stretches, %zu shaders\n", frames.size() - 1, pages.size(), contents.size(),
                stretches.size(), shaders.size());
    const std::map<TextureId, TextureDesc> first = alive;
    // Programs and pool entries the frames change, and how each was at first (null: not there).
    using Place = std::tuple<Recorded, uint64_t, uint32_t>;
    const auto place = [](const Step& s) {
        return s.kind == Recorded::program ? Place{s.kind, s.at, 0} : Place{s.kind, s.pool, s.index};
    };
    std::map<Place, const Step*> places, changed;
    for (const Step& s : frames[0]) places[place(s)] = &s;
    std::map<TextureId, bool> rewritten;
    for (size_t n = 1; n < frames.size(); ++n)
        for (const Step& s : frames[n])
            if (s.kind == Recorded::written) rewritten[s.texture] = true;
            else if (s.kind == Recorded::program || s.kind == Recorded::texture_entry || s.kind == Recorded::sampler_entry) {
                const auto it = places.find(place(s));
                changed[place(s)] = it == places.end() ? nullptr : it->second;
            }
    std::vector<uint64_t> best(frames.size(), UINT64_MAX);  // each frame's fewest cycles
    for (int round = 0; round <= rounds; ++round) {  // (round 0: pipelines, uploads and caches; not counted)
        std::vector<uint64_t> all;
        std::vector<double> times;
        std::vector<PlayedFrame> costs;
        uint64_t pictures = 1, sum = 0;
        if (count && round == 1) finish(), vk_count::counts(true), vk_count::reset();
        for (size_t n = 1; n < frames.size(); ++n) {
            if (stepped && round)
                if (const int c = std::getchar(); c == EOF) return 0;
            if (hitches && !count) vk_count::reset();
            if (traced == n && round == 1) finish(), vk_count::trace_start(true);
            const uint64_t faults = hitches ? page_faults() : 0;
            play(n, cycles, ms);
            if (traced == n && round == 1) {
                finish();
                for (const std::string& line : vk_count::trace_end()) std::printf("trace %s\n", line.c_str());
            }
            if (hitches && !count && round < 2) {
                costs.push_back({n, ms, cycles, vk_count::counts()});
                costs.back().faults = page_faults() - faults;
                for (const Step& s : frames[n]) costs.back().textures += s.kind == Recorded::create || s.kind == Recorded::written,
                                                costs.back().programs += s.kind == Recorded::program;
            }
            if (stepped && round) std::printf("frame %llu\n", static_cast<unsigned long long>(cycles)), std::fflush(stdout);
            all.push_back(cycles), times.push_back(ms), sum += cycles;
            if (round) best[n] = std::min(best[n], cycles);
            if (picture_every && n % size_t(picture_every) == 0) {
                finish();
                pictures = checksum(screenshot().rgba, pictures);
                if (generate) {
                    const auto between = picture_between();
                    pictures = checksum(between.rgba, pictures), pictures_between += !between.rgba.empty();
                    if (std::getenv("TOAD_PICTURES")) std::printf("p %d %zu %016llx %016llx\n", round, n, (unsigned long long)checksum(screenshot().rgba, 0), (unsigned long long)checksum(between.rgba, 0));
                }
            }
        }
        if (count && round == 1) finish(), print_counts(vk_count::counts(true), frames.size() - 1);
        if (!costs.empty()) print_hitches(costs, round);
        std::ranges::sort(all), std::ranges::sort(times);
        double total = 0;
        for (const double t : times) total += t;
        std::printf("round %d: cycles/frame %llu  median %llu  ms %.3f  p95 %.3f  pictures %016llx\n", round,
                    static_cast<unsigned long long>(sum / all.size()), static_cast<unsigned long long>(all[all.size() / 2]),
                    total / double(times.size()), times[times.size() * 95 / 100], static_cast<unsigned long long>(pictures));
        std::fflush(stdout);
        // Back to the start: the textures as they were, their memory comes with the first frames' pages.
        for (const auto& [id, d] : std::map(alive))
            if (!first.contains(id)) destroy_texture(id), alive.erase(id);
        for (const auto& [id, d] : first)
            if (const auto it = alive.find(id); it == alive.end() || it->second.memory != d.memory || it->second.nvn_format != d.nvn_format)
                create_texture(id, d), alive[id] = d;
        for (const auto& [id, _] : rewritten) texture_written(id);  // (its first texels are in memory again by its first use)
        for (const auto& [at, step] : changed)
            if (step) hand_over(*step);
            else if (std::get<0>(at) == Recorded::program) destroy_program(std::get<1>(at));
    }
    if (rounds > 0) {
        uint64_t sum = 0;
        for (size_t n = 1; n < frames.size(); ++n) sum += best[n];
        std::printf("best: cycles/frame %llu\n", static_cast<unsigned long long>(sum / (frames.size() - 1)));
    }
    finish();
    if (!save.empty()) {
        const auto shown = display.read_back();
        std::FILE* const f = std::fopen(save.c_str(), "wb");
        if (!f || shown.size() < size_t(options.width) * size_t(options.height) * 4) return std::puts("no picture saved"), 1;
        std::fprintf(f, "P6\n%d %d\n255\n", int(options.width), int(options.height));
        for (size_t at = 0; at + 4 <= shown.size(); at += 4) std::fwrite(&shown[at], 1, 3, f);
        std::fclose(f);
    }
    if (generate) std::printf("%zu pictures between frames compared\n", pictures_between);
    if (count || hitches || traced) vk_count::unwatch();
    detach();
    return 0;
}
