// The pipeline store against the game's own shaders: pipeline_bench <shaders.pack> [pipelines] (or TOAD_SHADER_PACK).
// pipeline_bench <shaders.pack> --draws <a session's pipelines/*.keys> [--unseen] [--undrawn] [--quietly] [--boot file] [--own file] [--course seconds] [--no-library] [--settle seconds]:
// that session's first draws on a first start instead (first_draws).
// Not a test (it needs the installed game's shader pack, which is never in the repository). On a device of its own:
//  1. the pack indexed by stage hash, and a shader module made for every program (prewarm_modules);
//  2. N pipelines from the pack's vertex and fragment programs, cold (each module given a nonce, so no driver cache
//     has seen it): one at a time on this thread, then N others on the worker threads;
//  3. the cache saved (time, size), read back by a new store (time), and the same N built from it;
//  4. with VK_EXT_graphics_pipeline_library: a program's first pipeline (its libraries and a link), another state of
//     it (a link), the optimized links;
//  5. a first start: a manifest naming N programs (two states each) built ahead on all cores but one, with the
//     device's dynamic states: the time, the cache it leaves, and the draws after it (none may wait).
#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <random>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

#include "nx/gpu/shader.hpp"
#include "own_device.hpp"
#include "qilin/host/display.hpp"
#include "pipeline_store.hpp"

namespace {

using namespace nx::render;
using namespace nx::render::detail;
using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// A ShaderInfo of the pack with its SPIR-V given a nonce (the copy owns it).
struct Owned {
    std::vector<uint32_t> spirv;
    nx::gpu::ShaderInfo info;
};

VkFormat numeric_format(nx::gpu::NumericType t, VkFormat f) {
    switch (t) {
        case nx::gpu::NumericType::sint: return VK_FORMAT_R32G32B32A32_SINT;
        case nx::gpu::NumericType::uint: return VK_FORMAT_R32G32B32A32_UINT;
        default: return f;
    }
}

PipelineKey key_for(const ProgramTemplate& t, uint32_t blend_variant) {
    PipelineKey key;
    std::memset(static_cast<void*>(&key), 0, sizeof key);
    key.program = t.content.lo, key.program_hi = t.content.hi;
    const nx::gpu::ShaderInfo* vs = t.infos[size_t(nx::gpu::Stage::vertex)];
    const nx::gpu::ShaderInfo* fs = t.infos[size_t(nx::gpu::Stage::fragment)];
    for (uint32_t l = 0; l < 32; ++l)
        if (vs->input_mask >> l & 1)
            key.attribs[l] = {uint32_t(numeric_format(vs->input_type(l), VK_FORMAT_R32G32B32A32_SFLOAT)), 0, 16 * l};
    const uint32_t outputs = fs->fragment_output_map ? fs->fragment_output_map : 0xF;
    for (uint32_t k = 0; k < 8; ++k)
        if (outputs >> (4 * k) & 0xF) {
            key.color_formats[k] = uint32_t(numeric_format(fs->output_type(k), VK_FORMAT_R8G8B8A8_UNORM));
            key.blend[k] = {blend_variant ? 1u : 0u, 5, 6, 5, 6, 1, 1, 0xF};
            if (key.color_formats[k] != VK_FORMAT_R8G8B8A8_UNORM) key.blend[k].enable = 0;
        }
    key.depth_format = VK_FORMAT_D32_SFLOAT;
    key.samples = 1;
    key.topology_class = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    key.polygon_mode = VK_POLYGON_MODE_FILL;
    key.depth_remap = 1;  // (a stage without the remap ignores it)
    return key;
}

struct Times {
    std::vector<double> ms;
    void print(const char* what) {
        if (ms.empty()) return;
        std::vector<double> s = ms;
        std::sort(s.begin(), s.end());
        double total = 0;
        for (double m : s) total += m;
        std::printf("bench: %-44s n=%zu total %8.1f ms  avg %6.2f  median %6.2f  p95 %6.2f  max %6.2f\n", what,
                    s.size(), total, total / double(s.size()), s[s.size() / 2], s[s.size() * 95 / 100], s.back());
    }
};

uint64_t private_bytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX c{};
    c.cb = sizeof c;
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c), sizeof c)) return c.PrivateUsage;
#endif
    return 0;
}

// The first draws of a play session (its record, a pipelines/*.keys file) on a first start: which of its states the
// building ahead didn't know, why, and how long each draw waits that finds its pipeline missing. Every shader has a nonce,
// so no driver has seen it.
int first_draws(const nx::gpu::ShaderPack& pack, const char* journal, int argc, char** argv) {
    // The device as the game has it, with every dynamic state it uses: the record's keys hold for no other.
    qilin::host::Display::Options headless;
    headless.headless = true;
    headless.width = headless.height = 64;
    qilin::host::Display display(headless);
    qilin::host::Gpu& gpu = display.gpu();
    PipelineOptions o;
    o.disk_cache = false;
    o.prebuild_threads = 4, o.threads = 4;
    int library = -1;
    const int frame_ms = 4;
    double settle_s = 0, course_s = 0;
    o.undrawn = o.quietly = false;
    std::vector<size_t> boot, own;  // the manifest's programs (their numbers) the game makes at boot, and a course as it loads
    const auto numbers = [](const char* path) {
        std::vector<size_t> list;
        std::ifstream in(path);
        for (size_t n; in >> n;) list.push_back(n);
        return list;
    };
    bool only_new = false;
    for (int k = 0; k < argc; ++k) {
        const std::string_view a(argv[k]);
        if (a == "--unseen") o.unseen = true;
        else if (a == "--no-library") library = 0;
        else if (a == "--undrawn") o.undrawn = true;
        else if (a == "--quietly") o.quietly = true;
        else if (a == "--boot" && k + 1 < argc) boot = numbers(argv[++k]);
        else if (a == "--own" && k + 1 < argc) own = numbers(argv[++k]);
        else if (a == "--course" && k + 1 < argc) course_s = std::atof(argv[++k]);
        else if (a == "--only-missing") only_new = true;
        else if (a == "--settle" && k + 1 < argc) settle_s = std::atof(argv[++k]);
    }
    std::vector<uint8_t> file;
    if (!read_file(journal, file) || file.size() < 32) return std::puts("bench: no such record"), 1;
    uint32_t caps = 0;
    std::memcpy(&caps, file.data() + 24, 4);
    std::vector<KeyRecord> records;
    if (!decode_journal(file, caps, records).header_ok) return std::puts("bench: not a record, or another version's"), 1;

    const uint32_t nonce = uint32_t(std::random_device{}());
    std::vector<std::unique_ptr<Owned>> owned;
    std::vector<PipelineStore::KeyedStage> keyed;
    std::unordered_map<Hash128, std::pair<nx::gpu::ShaderKey, const nx::gpu::ShaderInfo*>, Hash128Hasher> by_hash;
    for (const auto& k : pack.keys())
        if (auto i = pack.find(k); i && *i) {
            const nx::gpu::ShaderCode code = (*i)->code();
            auto c = std::make_unique<Owned>();
            c->spirv = toad_test::with_nonce(code.words.data(), code.words.size(), nonce);
            by_hash.emplace(stage_hash(**i, code.words), std::pair{k, &c->info});
            c->info = **i;
            c->info.spirv = c->spirv, c->info.late = nullptr, c->info.kept_hash = {};
            keyed.emplace_back(k, &c->info);
            owned.push_back(std::move(c));
        }

    Manifest m;
    std::string error;
    parse_manifest(builtin_manifest(), m, error);
    std::vector<bool> drawn(m.programs.size());
    for (const auto& d : m.draws) drawn[d.first] = true;
    std::map<Manifest::Program, bool> known;  // and whether a recorded run drew it
    for (size_t p = 0; p < m.programs.size(); ++p) known[m.programs[p]] = drawn[p];

    PipelineStore store(gpu, o, library);
    attach_store(&store);
    if (store.caps().bits() != caps) std::puts("bench: the record is of a device with other dynamic states: more is missing than would be");
    const uint64_t before = private_bytes();
    const auto t0 = Clock::now();
    std::atomic<bool> ended{false};
    std::thread prebuild([&] {
        store.prebuild_now(keyed);
        ended = true;
    });
    while (!store.in_boot() && !ended) std::this_thread::yield();
    // The game's boot; what is left of the building ahead goes on beside its frames.
    double boot_ms = 0;
    while (store.in_boot()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    boot_ms = ms_since(t0);
    const auto stages_of = [&](const KeyRecord& r) {
        std::vector<ShaderStage> stages;
        for (uint32_t s = 0; s < 5; ++s)
            if (r.stage_mask >> s & 1)
                if (const auto it = by_hash.find(r.stages[s]); it != by_hash.end()) stages.push_back({it->second.second, nullptr});
        return stages;
    };
    const auto frames = [&](double seconds) {
        for (const auto t1 = Clock::now(); ms_since(t1) < seconds * 1e3;) {
            store.end_frame();
            store.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    };
    // The time since the start (some program was made in it), then a course's programs made and its loading screen.
    std::map<nx::gpu::ShaderKey, const nx::gpu::ShaderInfo*> by_key;
    for (const auto& [k, info] : keyed) by_key.emplace(k, info);
    const auto made = [&](std::span<const size_t> list) {
        for (const size_t n : list) {
            if (n >= m.programs.size()) continue;
            std::vector<ShaderStage> stages;
            for (const auto& k : m.programs[n])
                if (const auto it = by_key.find(k); it != by_key.end()) stages.push_back({it->second, nullptr});
            store.announce(stages);
        }
    };
    if (!records.empty()) store.announce(stages_of(records.front()));
    made(boot);
    if (settle_s > 0) frames(settle_s);
    if (course_s > 0) {
        for (int k = 0; k < 130; ++k) store.end_frame();
        made(own);
        if (own.empty())
            for (const KeyRecord& r : records)
                if (!r.compute) store.announce(stages_of(r));
        frames(course_s);
    }

    size_t states = 0, no_shader = 0, unknown = 0, never = 0, elsewhere = 0;
    Times waits, all;
    for (const KeyRecord& r : records) {
        if (r.compute) continue;
        ++states;
        std::vector<ShaderStage> stages;
        Manifest::Program p{};
        bool whole = true;
        for (uint32_t s = 0; s < 5; ++s) {
            if (!(r.stage_mask >> s & 1)) continue;
            const auto it = by_hash.find(r.stages[s]);
            if (it == by_hash.end()) { whole = false; break; }
            p[s] = it->second.first;
            stages.push_back({it->second.second, nullptr});
        }
        if (!whole) { ++no_shader; continue; }
        const ProgramTemplate* t = store.program(stages);
        if (!t->valid) continue;
        PipelineKey key = r.key;
        key.program = t->content.lo, key.program_hi = t->content.hi;
        const uint64_t missing_before = store.stats().waited + store.stats().inline_links;
        bool waiting = false;
        VkPipeline retired = VK_NULL_HANDLE;
        const auto t1 = Clock::now();
        store.graphics(*t, key, waiting, retired);
        const double ms = ms_since(t1);
        if (store.stats().waited + store.stats().inline_links != missing_before) {
            waits.ms.push_back(ms);
            const auto k = known.find(p);
            if (k == known.end()) ++unknown;
            else if (!k->second) ++never;
            else ++elsewhere;
        }
        all.ms.push_back(ms);
        if (!only_new || waits.ms.size()) std::this_thread::sleep_for(std::chrono::milliseconds(frame_ms));
    }
    const PipelineStats s = store.stats();
    std::printf("bench: %zu states drawn, %zu with shaders this pack hasn't; not built ahead: %zu (%zu of programs the manifest "
                "doesn't have, %zu of programs no recorded run drew, %zu of drawn programs in another state)\n",
                states, no_shader, waits.ms.size(), unknown, never, elsewhere);
    waits.print("the draws that found theirs missing");
    std::printf("bench: waits for a compile %llu (%.1f ms), links at the draw %llu (%.2f ms); the start's own build %.2f s on 4 threads\n",
                static_cast<unsigned long long>(s.waited), s.waited_ms, static_cast<unsigned long long>(s.inline_links),
                s.inline_links_ms, boot_ms / 1e3);
    prebuild.join();
    store.wait_idle();
    const auto c = store.object_counts();
    std::printf("bench: undrawn programs made ready until then %llu\n", static_cast<unsigned long long>(s.undrawn_built));
    std::printf("bench: all built after %.1f s; %llu programs no run drew; %zu modules, %zu libraries, %zu pipelines; %.0f MB more memory\n",
                ms_since(t0) / 1e3, static_cast<unsigned long long>(store.stats().unseen_built), c.modules, c.libraries, c.graphics,
                double(private_bytes() - before) / 1e6);
    size_t bytes = 0;
    vkGetPipelineCacheData(gpu.device, store.cache(), &bytes, nullptr);
    std::printf("bench: the driver's cache %.1f MB\n", double(bytes) / 1e6);
    store.shutdown(false);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : std::getenv("TOAD_SHADER_PACK");
    if (!path) {
        std::puts("usage: pipeline_bench <shaders.pack> [pipelines]");
        return 2;
    }
    const size_t want = argc > 2 ? size_t(std::atoi(argv[2])) : 300;
    auto t0 = Clock::now();
    auto pack = nx::gpu::ShaderPack::open(path);
    if (!pack) {
        std::printf("bench: %s\n", pack.error().c_str());
        return 1;
    }
    std::printf("bench: pack opened (%zu programs) in %.1f ms\n", pack->size(), ms_since(t0));
    for (int k = 2; k + 1 < argc; ++k)
        if (std::string_view(argv[k]) == "--draws") return first_draws(*pack, argv[k + 1], argc, argv);
    toad_test::OwnDevice dev;
    if (!dev.create(true, true)) {
        std::puts("bench: no Vulkan 1.3 device");
        return 77;
    }
    std::printf("bench: %s, graphics pipeline library %s, %u cores\n", dev.gpu.name.c_str(), dev.library ? "yes" : "no",
                std::thread::hardware_concurrency());
    const auto folder = std::filesystem::temp_directory_path() / ("toad_pipeline_bench_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);

    // 1. Index and modules.
    {
        PipelineOptions o;
        o.disk_cache = false, o.prewarm = false, o.prewarm_modules = true;
        PipelineStore store(dev.gpu, o, 0);
        store.use_pack(&*pack);
        store.wait_idle();
        const PipelineStats s = store.stats();
        std::printf("bench: pack indexed: %llu programs in %.1f ms (reading every record); shader modules for all: "
                    "%llu in %.1f ms (%.3f ms each), on one worker\n",
                    static_cast<unsigned long long>(s.pack_indexed), s.pack_index_ms,
                    static_cast<unsigned long long>(s.modules_prewarmed), s.modules_ms,
                    s.modules_prewarmed ? s.modules_ms / double(s.modules_prewarmed) : 0.0);
    }

    // The programs: vertex and fragment ones of the pack, paired, each module with a nonce.
    std::vector<const nx::gpu::ShaderInfo*> vertex, fragment;
    for (const auto& k : pack->keys())
        if (auto i = pack->find(k); i && *i) {
            if ((*i)->stage == nx::gpu::Stage::vertex) vertex.push_back(*i);
            if ((*i)->stage == nx::gpu::Stage::fragment) fragment.push_back(*i);
        }
    const uint32_t nonce = uint32_t(std::random_device{}());
    std::vector<std::unique_ptr<Owned>> owned;
    auto own = [&](const nx::gpu::ShaderInfo* i) {
        auto o = std::make_unique<Owned>();
        o->spirv = toad_test::with_nonce(i->spirv.data(), i->spirv.size(), nonce);
        o->info = *i;
        o->info.spirv = o->spirv;
        owned.push_back(std::move(o));
        return &owned.back()->info;
    };
    const size_t n = std::min({want, vertex.size(), fragment.size()});
    std::vector<std::array<ShaderStage, 2>> programs;
    for (size_t k = 0; k < 2 * n; ++k)
        programs.push_back({ShaderStage{own(vertex[k % vertex.size()]), nullptr},
                            ShaderStage{own(fragment[(k * 7) % fragment.size()]), nullptr}});

    PipelineOptions disk;
    disk.folder = folder.string();
    disk.prewarm = false;
    disk.missing = MissingPipeline::wait;  // a compile measured where the draw waits for it
    Times cold, warm, parallel_each;
    double parallel_ms = 0, save_ms = 0, load_ms = 0;
    uint64_t cache_bytes = 0;
    // 2. Cold.
    {
        PipelineStore store(dev.gpu, disk, 0);
        for (size_t k = 0; k < n; ++k) {
            const ProgramTemplate* t = store.program(programs[k]);
            if (!t->valid) continue;
            bool waiting = false;
            VkPipeline retired = VK_NULL_HANDLE;
            const auto t1 = Clock::now();
            store.graphics(*t, key_for(*t, 0), waiting, retired);
            cold.ms.push_back(ms_since(t1));
        }
        // N more on the workers (skip mode: handed over, then waited for).
        PipelineOptions skip = disk;
        skip.missing = MissingPipeline::skip;
        skip.disk_cache = false;
        PipelineStore workers(dev.gpu, skip, 0);
        const auto t1 = Clock::now();
        for (size_t k = n; k < 2 * n; ++k) {
            const ProgramTemplate* t = workers.program(programs[k]);
            if (!t->valid) continue;
            bool waiting = false;
            VkPipeline retired = VK_NULL_HANDLE;
            workers.graphics(*t, key_for(*t, 0), waiting, retired);
        }
        workers.wait_idle();
        parallel_ms = ms_since(t1);
        const PipelineStats ws = workers.stats();
        std::printf("bench: %llu cold pipelines on %u worker threads: %.1f ms wall (%.2f ms each on a worker)\n",
                    static_cast<unsigned long long>(ws.graphics), ws.threads, parallel_ms,
                    ws.graphics ? ws.graphics_ms / double(ws.graphics) : 0.0);
        const auto t2 = Clock::now();
        store.save_now();
        save_ms = ms_since(t2);
        cache_bytes = store.stats().cache_saved_bytes;
    }
    cold.print("cold, one at a time (draw thread)");
    std::printf("bench: cache saved: %llu bytes in %.1f ms (%zu pipelines)\n",
                static_cast<unsigned long long>(cache_bytes), save_ms, cold.ms.size());
    // 3. Warm, from the file.
    {
        PipelineStore store(dev.gpu, disk, 0);
        const PipelineStats s = store.stats();
        load_ms = s.cache_load_ms;
        std::printf("bench: cache read: %llu bytes, %llu records in %.1f ms (with the VkPipelineCache made from it)\n",
                    static_cast<unsigned long long>(s.cache_loaded_bytes),
                    static_cast<unsigned long long>(s.record_loaded), load_ms);
        for (size_t k = 0; k < n; ++k) {
            const ProgramTemplate* t = store.program(programs[k]);
            if (!t->valid) continue;
            bool waiting = false;
            VkPipeline retired = VK_NULL_HANDLE;
            const auto t1 = Clock::now();
            store.graphics(*t, key_for(*t, 0), waiting, retired);
            warm.ms.push_back(ms_since(t1));
        }
    }
    warm.print("from the disk cache, one at a time");

    // 4. The library.
    if (dev.library) {
        PipelineOptions lo;
        lo.disk_cache = false, lo.prewarm = false, lo.missing = MissingPipeline::wait;
        // Fresh modules (another nonce) for a cold library build.
        const uint32_t nonce2 = nonce + 1;
        std::vector<std::unique_ptr<Owned>> owned2;
        auto own2 = [&](const nx::gpu::ShaderInfo* i) {
            auto o = std::make_unique<Owned>();
            o->spirv = toad_test::with_nonce(i->spirv.data(), i->spirv.size(), nonce2);
            o->info = *i;
            o->info.spirv = o->spirv;
            owned2.push_back(std::move(o));
            return &owned2.back()->info;
        };
        PipelineStore store(dev.gpu, lo, 1);
        Times first, second;
        for (size_t k = 0; k < n; ++k) {
            const ShaderStage stages[] = {{own2(programs[k][0].info), nullptr}, {own2(programs[k][1].info), nullptr}};
            const ProgramTemplate* t = store.program(stages);
            if (!t->valid) continue;
            bool waiting = false;
            VkPipeline retired = VK_NULL_HANDLE;
            auto t1 = Clock::now();
            store.graphics(*t, key_for(*t, 0), waiting, retired);
            first.ms.push_back(ms_since(t1));
            t1 = Clock::now();
            store.graphics(*t, key_for(*t, 1), waiting, retired);  // another blend state
            second.ms.push_back(ms_since(t1));
        }
        first.print("library: a program's first (libraries + link)");
        second.print("library: another state of it (link)");
        store.wait_idle();
        const PipelineStats s = store.stats();
        std::printf("bench: library: %llu libraries (%.2f ms avg), %llu fast links (%.3f ms avg), %llu optimized "
                    "links on the workers (%.2f ms avg)\n",
                    static_cast<unsigned long long>(s.libraries), s.libraries ? s.libraries_ms / double(s.libraries) : 0,
                    static_cast<unsigned long long>(s.links), s.links ? s.links_ms / double(s.links) : 0,
                    static_cast<unsigned long long>(s.optimized), s.optimized ? s.optimized_ms / double(s.optimized) : 0);
    }
    // 5. A first start with a manifest of the N programs (another nonce: cold).
    {
        const uint32_t nonce3 = nonce + 2;
        std::vector<std::unique_ptr<Owned>> owned3;
        std::vector<PipelineStore::KeyedStage> keyed;
        Manifest m;
        for (size_t k = 0; k < n; ++k) {
            Manifest::Program p{};
            for (int s2 = 0; s2 < 2; ++s2) {
                auto o = std::make_unique<Owned>();
                o->spirv = toad_test::with_nonce(programs[k][s2].info->spirv.data(), programs[k][s2].info->spirv.size(),
                                                 nonce3);
                o->info = *programs[k][s2].info;
                o->info.spirv = o->spirv;
                nx::gpu::ShaderKey key{};
                std::memcpy(key.data(), &k, sizeof k);
                key[15] = uint8_t(s2 + 1);
                p[s2 ? 4 : 0] = key;
                keyed.emplace_back(key, &o->info);
                owned3.push_back(std::move(o));
            }
            m.programs.push_back(p);
        }
        PipelineDesc a, b;
        a.color_nvn[0] = 0x25, a.depth_nvn = 0x3c, a.topology = 4, a.masks = 0xF;
        a.attribs[0] = {0x2e, 0, 0};
        b = a;
        b.blend_enable = 1, b.blend[0] = {5, 6, 5, 6, 1, 1};
        m.states = {a, b};
        for (uint32_t k = 0; k < m.programs.size(); ++k) m.draws.insert(m.draws.end(), {{k, 0}, {k, 1}});
        const size_t manifest_bytes = encode_manifest(m).size();
        // (the nonce'd stages handed over as a pack's would be)
        PipelineOptions po;
        po.folder = (folder / "first-start").string();
        PipelineStore store(dev.gpu, po, dev.library);
        store.use_manifest(std::move(m));
        // A stand-in for the game's draw thread meanwhile: 2 ms of work a frame; its worst frame shows what the build
        // ahead takes from it.
        std::atomic<bool> building{true};
        double worst = 0, sum = 0;
        int frames = 0;
        std::thread draw([&] {
            volatile uint64_t x = 0;
            while (building.load()) {
                const auto f0 = Clock::now();
                while (ms_since(f0) < 2.0) x = x + 1;
                const double f = ms_since(f0);
                worst = std::max(worst, f), sum += f, ++frames;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        const auto t5 = Clock::now();
        std::thread prebuild([&] { store.prebuild_now(keyed); });
        prebuild.join();
        store.wait_idle();
        const double ms = ms_since(t5);
        building = false;
        draw.join();
        std::printf("bench: first start: a 2 ms frame on another thread meanwhile: %d frames, avg %.2f ms, worst %.2f ms\n",
                    frames, frames ? sum / frames : 0.0, worst);
        store.save_now();
        const PipelineStats s = store.stats();
        std::printf("bench: first start: %llu programs x 2 states built ahead in %.1f ms on %u threads (%.2f ms per "
                    "pipeline), %llu pipelines, dynamic states %#x; cache %llu bytes (%.1f KB per pipeline); manifest "
                    "%zu bytes\n",
                    static_cast<unsigned long long>(n), ms, s.prebuild_threads,
                    s.graphics ? ms / double(s.graphics) : 0.0, static_cast<unsigned long long>(s.graphics),
                    s.dynamic_caps, static_cast<unsigned long long>(s.cache_saved_bytes),
                    s.graphics ? double(s.cache_saved_bytes) / 1024.0 / double(s.graphics) : 0.0, manifest_bytes);
    }
    dev.destroy();
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    return 0;
}
