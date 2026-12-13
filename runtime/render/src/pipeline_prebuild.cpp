// Building ahead (pipeline_store.hpp): the pipeline manifest's file format, the prebuild at start on all cores but
// one, recording a run's states into a manifest, and the frame counts.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <unordered_set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "pipeline_store.hpp"
#include "qilin/host/cache_file.hpp"

namespace nx::render::detail {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t ns_since(Clock::time_point t) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
}

// The building ahead's threads below the game's: they take only the time the game's threads leave (on all cores but
// one at normal priority they starved the draw thread through a level load, frames of 100 ms and more).
void lower_this_thread() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#else
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);  // (Linux: a thread's own nice value)
#endif
}

constexpr std::string_view kManifestHeader = "toad-pipelines 1";

struct KeyHasher {
    size_t operator()(const nx::gpu::ShaderKey& k) const { return size_t(hash64(k.data(), k.size())); }
};
struct ProgramHasher {
    size_t operator()(const Manifest::Program& p) const { return size_t(hash64(p.data(), sizeof p)); }
};
struct DescHasher {
    size_t operator()(const PipelineDesc& d) const { return size_t(hash64(&d, sizeof d)); }
};
struct DescEqual {
    bool operator()(const PipelineDesc& a, const PipelineDesc& b) const { return std::memcmp(&a, &b, sizeof a) == 0; }
};

bool is_zero(const nx::gpu::ShaderKey& k) {
    for (uint8_t b : k)
        if (b) return false;
    return true;
}

void hex_append(std::string& s, uint32_t v) {
    char buf[16];
    const auto r = std::to_chars(buf, buf + sizeof buf, v, 16);
    s.append(buf, r.ptr);
}

bool parse_hex(std::string_view s, uint32_t& v) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

bool parse_key(std::string_view s, nx::gpu::ShaderKey& k) {
    k = {};
    if (s == "-") return true;
    if (s.size() != 32) return false;
    for (size_t i = 0; i < 16; ++i) {
        uint32_t b = 0;
        if (!parse_hex(s.substr(2 * i, 2), b)) return false;
        k[i] = uint8_t(b);
    }
    return true;
}

std::vector<std::string_view> split(std::string_view line) {
    std::vector<std::string_view> out;
    size_t at = 0;
    while (at < line.size()) {
        while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) ++at;
        size_t end = at;
        while (end < line.size() && line[end] != ' ' && line[end] != '\t') ++end;
        if (end > at) out.push_back(line.substr(at, end - at));
        at = end;
    }
    return out;
}

// "a,b,c" into `n` hex values.
bool parse_list(std::string_view s, uint32_t* out, size_t n) {
    for (size_t k = 0; k < n; ++k) {
        const size_t comma = k + 1 < n ? s.find(',') : s.size();
        if (comma == std::string_view::npos || !parse_hex(s.substr(0, comma), out[k])) return false;
        s = k + 1 < n ? s.substr(comma + 1) : std::string_view{};
    }
    return true;
}

bool parse_state(const std::vector<std::string_view>& tokens, PipelineDesc& d) {
    d = PipelineDesc{};
    for (size_t t = 1; t < tokens.size(); ++t) {
        const std::string_view tok = tokens[t];
        const size_t eq = tok.find('=');
        if (eq == std::string_view::npos || eq == 0) return false;
        const std::string_view name = tok.substr(0, eq), value = tok.substr(eq + 1);
        uint32_t index = 0;
        auto indexed = [&](char c, uint32_t limit) {  // c then a decimal index below limit
            if (name.size() < 2 || name[0] != c) return false;
            const auto r = std::from_chars(name.data() + 1, name.data() + name.size(), index);
            return r.ec == std::errc{} && r.ptr == name.data() + name.size() && index < limit;
        };
        bool ok = true;
        if (name == "z") ok = parse_hex(value, d.depth_nvn);
        else if (name == "n") ok = parse_hex(value, d.samples);
        else if (name == "t") ok = parse_hex(value, d.topology);
        else if (name == "pm") ok = parse_hex(value, d.polygon_mode);
        else if (name == "a2c") ok = parse_hex(value, d.alpha_to_coverage);
        else if (name == "mw") ok = parse_hex(value, d.minus_w);
        else if (name == "dc") ok = parse_hex(value, d.depth_clamp);
        else if (name == "le") ok = parse_hex(value, d.logic_op_enable);
        else if (name == "lo") ok = parse_hex(value, d.logic_op);
        else if (name == "be") ok = parse_hex(value, d.blend_enable);
        else if (name == "m") ok = parse_hex(value, d.masks);
        else if (name == "i") ok = parse_hex(value, d.instanced);
        else if (indexed('c', 8)) ok = parse_hex(value, d.color_nvn[index]);
        else if (indexed('b', 8)) ok = parse_list(value, &d.blend[index].src_rgb, 6);
        else if (indexed('a', 32)) ok = parse_list(value, &d.attribs[index].nvn_format, 3);
        else ok = false;
        if (!ok) return false;
    }
    return true;
}

std::string encode_state(const PipelineDesc& d) {
    const PipelineDesc def{};
    std::string s = "s";
    auto field = [&](const char* name, uint32_t v, uint32_t dv) {
        if (v == dv) return;
        s += ' ', s += name, s += '=';
        hex_append(s, v);
    };
    for (uint32_t k = 0; k < 8; ++k) field(("c" + std::to_string(k)).c_str(), d.color_nvn[k], 0);
    field("z", d.depth_nvn, def.depth_nvn);
    field("n", d.samples, def.samples);
    field("t", d.topology, def.topology);
    field("pm", d.polygon_mode, def.polygon_mode);
    field("a2c", d.alpha_to_coverage, 0);
    field("mw", d.minus_w, 0);
    field("dc", d.depth_clamp, 0);
    field("le", d.logic_op_enable, 0);
    field("lo", d.logic_op, 0);
    field("be", d.blend_enable, 0);
    field("m", d.masks, 0);
    for (uint32_t k = 0; k < 8; ++k) {
        const PipelineDesc::Blend& b = d.blend[k];
        if (!std::memcmp(&b, &def.blend[k], sizeof b)) continue;
        s += " b" + std::to_string(k) + "=";
        const uint32_t v[6] = {b.src_rgb, b.dst_rgb, b.src_a, b.dst_a, b.eq_rgb, b.eq_a};
        for (int j = 0; j < 6; ++j) {
            if (j) s += ',';
            hex_append(s, v[j]);
        }
    }
    for (uint32_t l = 0; l < 32; ++l) {
        const PipelineDesc::Attrib& a = d.attribs[l];
        if (!a.nvn_format && !a.stream && !a.offset) continue;
        s += " a" + std::to_string(l) + "=";
        hex_append(s, a.nvn_format), s += ',', hex_append(s, a.stream), s += ',', hex_append(s, a.offset);
    }
    field("i", d.instanced, 0);
    return s;
}

}  // namespace

// ---- the manifest's file ----------------------------------------------------------------------------------------

bool parse_manifest(std::string_view text, Manifest& out, std::string& error) {
    out = {};
    size_t line_no = 0;
    bool header = false;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line[0] == '#') continue;
        auto fail = [&](const char* what) {
            error = "line " + std::to_string(line_no) + ": " + what;
            out = {};
            return false;
        };
        if (!header) {
            if (line != kManifestHeader) return fail("not a pipeline manifest (or another version)");
            header = true;
            continue;
        }
        const std::vector<std::string_view> tokens = split(line);
        if (tokens.empty()) continue;
        if (tokens[0] == "p") {
            if (tokens.size() != 6) return fail("a program has 5 stages");
            Manifest::Program p{};
            for (size_t s = 0; s < 5; ++s)
                if (!parse_key(tokens[s + 1], p[s])) return fail("a stage key is 32 hex digits or -");
            out.programs.push_back(p);
        } else if (tokens[0] == "s") {
            PipelineDesc d;
            if (!parse_state(tokens, d)) return fail("a state's member isn't one");
            out.states.push_back(d);
        } else if (tokens[0] == "d") {
            uint32_t p = 0, s = 0;
            if (tokens.size() != 3 || std::from_chars(tokens[1].data(), tokens[1].data() + tokens[1].size(), p).ec !=
                                          std::errc{} ||
                std::from_chars(tokens[2].data(), tokens[2].data() + tokens[2].size(), s).ec != std::errc{} ||
                p >= out.programs.size() || s >= out.states.size())
                return fail("a draw names a program and a state above it");
            out.draws.emplace_back(p, s);
        } else {
            return fail("a line is p, s, d or #");
        }
    }
    if (!header && line_no) {
        error = "not a pipeline manifest";
        return false;
    }
    return true;
}

std::string encode_manifest(const Manifest& m) {
    std::string s(kManifestHeader);
    s += "\n# The renderer's pipeline states, built ahead at start (runtime/render/src/pipeline_store.hpp): programs by\n"
         "# their stages' shader keys, states in NVN's terms, and the draws that pair them in the order first drawn.\n";
    for (const Manifest::Program& p : m.programs) {
        s += 'p';
        for (const nx::gpu::ShaderKey& k : p) s += ' ', s += is_zero(k) ? std::string("-") : nx::gpu::to_hex(k);
        s += '\n';
    }
    for (const PipelineDesc& d : m.states) s += encode_state(d) + '\n';
    for (const auto& [p, st] : m.draws) s += "d " + std::to_string(p) + ' ' + std::to_string(st) + '\n';
    return s;
}

void merge_manifest(Manifest& into, const Manifest& more) {
    std::unordered_map<Manifest::Program, uint32_t, ProgramHasher> programs;
    std::unordered_map<PipelineDesc, uint32_t, DescHasher, DescEqual> states;
    std::unordered_set<uint64_t> draws;
    for (uint32_t k = 0; k < into.programs.size(); ++k) programs.emplace(into.programs[k], k);
    for (uint32_t k = 0; k < into.states.size(); ++k) states.emplace(into.states[k], k);
    for (const auto& [p, s] : into.draws) draws.insert(uint64_t(p) << 32 | s);
    std::vector<uint32_t> pmap(more.programs.size()), smap(more.states.size());
    for (size_t k = 0; k < more.programs.size(); ++k) {
        auto [it, fresh] = programs.emplace(more.programs[k], uint32_t(into.programs.size()));
        if (fresh) into.programs.push_back(more.programs[k]);
        pmap[k] = it->second;
    }
    for (size_t k = 0; k < more.states.size(); ++k) {
        auto [it, fresh] = states.emplace(more.states[k], uint32_t(into.states.size()));
        if (fresh) into.states.push_back(more.states[k]);
        smap[k] = it->second;
    }
    for (const auto& [p, s] : more.draws) {
        const uint32_t np = pmap[p], ns = smap[s];
        if (draws.insert(uint64_t(np) << 32 | ns).second) into.draws.emplace_back(np, ns);
    }
}

// ---- building ahead ---------------------------------------------------------------------------------------------

bool PipelineStore::drawable(const ProgramTemplate& t) const {
    using nx::gpu::Stage;
    if (!t.valid || t.compute || !t.infos[size_t(Stage::vertex)]) return false;
    if (t.infos[size_t(Stage::tess_control)] || t.infos[size_t(Stage::tess_eval)]) return false;
    if (t.infos[size_t(Stage::geometry)] && !gpu_.geometry_shader) return false;
    for (const nx::gpu::ShaderInfo* info : t.infos) {
        if (!info) continue;
        if (info->stage == Stage::fragment ? gpu_.fragment_stores : gpu_.vertex_stores) continue;
        for (const auto& sb : info->storage_buffers)
            if (sb.flags & 1) return false;
        for (const auto& im : info->images)
            if (im.flags & (1u << 10)) return false;
    }
    return true;
}

uint64_t PipelineStore::shape(const ProgramTemplate& t, bool with_inputs) {
    using nx::gpu::Stage;
    const nx::gpu::ShaderInfo* fs = t.infos[size_t(Stage::fragment)];
    const nx::gpu::ShaderInfo* vs = t.infos[size_t(Stage::vertex)];
    const uint64_t outputs = fs ? fs->fragment_output_map : 0;
    return with_inputs ? outputs << 32 | (vs ? vs->input_mask : 0) : outputs;
}

bool PipelineStore::likeliest(const ProgramTemplate& t, PipelineDesc& out) const {
    for (int w = 0; w < 2; ++w)
        if (auto it = likeliest_[w].find(shape(t, w == 0)); it != likeliest_[w].end()) {
            out = it->second;
            return true;
        }
    if (!have_likeliest_) return false;
    out = likeliest_any_;
    return true;
}

PipelineKey PipelineStore::key_for(const ProgramTemplate& t, const PipelineDesc& d) const {
    const nx::gpu::ShaderInfo* vs = t.infos[size_t(nx::gpu::Stage::vertex)];
    const KeyResult r = make_key(d, predict_targets(d, gpu_), t.content.lo, t.content.hi, vs ? vs->input_mask : 0, gpu_);
    return canonical(r.key, caps_);
}

void PipelineStore::use_pack(const nx::gpu::ShaderPack* pack) {
    pack_started_ = true;
    if (!pack || shut_ || prebuild_.joinable()) return;
    if (!options_.prewarm && !options_.prewarm_modules && !recording_) return;
    prebuilding_.store(true, std::memory_order_release);
    if (options_.prewarm) boot_.store(true, std::memory_order_release);
    try {
        prebuild_ = std::thread([this, pack] { prebuild(pack); });
    } catch (const std::exception& e) {
        boot_.store(false, std::memory_order_release);
        prebuilding_.store(false, std::memory_order_release);
        std::fprintf(stderr, "render: pipeline prebuild could not start: %s\n", e.what());
    }
}

void PipelineStore::prebuild(const nx::gpu::ShaderPack* pack) {
    std::vector<KeyedStage> stages;
    for (const nx::gpu::ShaderKey& k : pack->keys()) {
        if (shut_ && !recording_) break;  // (a manifest being recorded needs every key, however short the run)
        if (auto info = pack->find(k); info && *info) stages.emplace_back(k, *info);
    }
    prebuild_stages(stages);
}

void PipelineStore::prebuild_now(std::span<const KeyedStage> stages) {
    if (shut_ || prebuild_.joinable()) return;
    pack_started_ = true;
    prebuilding_.store(true, std::memory_order_release);
    if (options_.prewarm) boot_.store(true, std::memory_order_release);
    prebuild_stages(stages);
}

void PipelineStore::prebuild_stages(std::span<const KeyedStage> stages) {
    using nx::gpu::Stage;
    const auto t0 = Clock::now();
    struct Done {  // prebuilding_ false however this returns
        PipelineStore& s;
        Clock::time_point t0;
        ~Done() {
            s.prebuild_ns_ = ns_since(t0);
            s.boot_.store(false, std::memory_order_release);
            s.prebuilding_.store(false, std::memory_order_release);
        }
    } done{*this, t0};

    // Every stage of the pack: by stage hash (the journal's), by the game's key (the manifest's), and the way back.
    std::vector<std::pair<Hash128, const nx::gpu::ShaderInfo*>> found;
    std::unordered_map<nx::gpu::ShaderKey, const nx::gpu::ShaderInfo*, KeyHasher> by_key;
    for (const auto& [k, info] : stages) {
        if (shut_ && !recording_) return;
        found.emplace_back(stage_hash(*info), info);
        by_key.emplace(k, info);
    }
    {
        std::lock_guard lock(mutex_);
        for (const auto& [h, info] : found) pack_index_.emplace(h, info);
        for (const auto& [k, info] : by_key) pack_keys_.emplace(info, k);
    }
    pack_indexed_.n += found.size();
    pack_indexed_.ns += ns_since(t0);
    if (options_.prewarm_modules) {
        const auto t1 = Clock::now();
        for (const auto& [h, info] : found) {
            if (shut_) return;
            module(*info, h);
        }
        modules_prewarmed_.n += found.size();
        modules_prewarmed_.ns += ns_since(t1);
    }
    if (!options_.prewarm) return;

    // The jobs, in the order they're wanted: compute programs, the manifest's draws (in the order the game first drew
    // them), this machine's recorded states, then the manifest's programs nobody drew.
    struct Job {
        enum Kind : uint8_t { graphics_job, compute_job, shaders_job } kind = graphics_job;
        const ProgramTemplate* t = nullptr;
        GraphicsEntry* e = nullptr;
        PipelineKey key{};
    };
    std::vector<Job> jobs;
    uint64_t from_manifest = 0, from_record = 0, computes = 0, unseen = 0;
    auto add_graphics = [&](const ProgramTemplate* t, const PipelineKey& key) {
        bool created = false;
        GraphicsEntry* e = entry(*t, key, created);
        if (created) jobs.push_back({Job::graphics_job, t, e, key});
        return created;
    };
    std::unordered_set<const ProgramTemplate*> compute_seen;
    for (const auto& [h, info] : found) {
        if (info->stage != Stage::compute) continue;
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
        infos[size_t(Stage::compute)] = info;
        const ProgramTemplate* t = program_from(infos);
        if (t->valid && compute_seen.insert(t).second) jobs.push_back({Job::compute_job, t, nullptr, {}}), ++computes;
    }

    Manifest m;
    std::string error;
    if (manifest_overridden_) {
        m = std::move(manifest_override_);
    } else if (!options_.manifest_file.empty()) {
        std::vector<uint8_t> bytes;
        if (!read_file(options_.manifest_file, bytes))
            std::fprintf(stderr, "render: no pipeline manifest at %s\n", options_.manifest_file.c_str());
        else if (!parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, m, error))
            std::fprintf(stderr, "render: pipeline manifest %s: %s\n", options_.manifest_file.c_str(), error.c_str());
    } else if (options_.manifest && !parse_manifest(builtin_manifest(), m, error)) {
        std::fprintf(stderr, "render: the built-in pipeline manifest: %s\n", error.c_str());
    }
    // Its programs, those the pack has every stage of (and that are drawn here at all).
    std::vector<const ProgramTemplate*> programs(m.programs.size());
    for (size_t k = 0; k < m.programs.size() && !shut_; ++k) {
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
        bool all = true, any = false;
        for (size_t s = 0; s < 5 && all; ++s) {
            if (is_zero(m.programs[k][s])) continue;
            auto it = by_key.find(m.programs[k][s]);
            all = it != by_key.end();
            if (all) infos[s] = it->second, any = true;
        }
        if (!all || !any) continue;
        const ProgramTemplate* t = program_from(infos);
        if (drawable(*t)) programs[k] = t;
    }
    std::vector<bool> drawn(m.programs.size());
    uint64_t resolved = 0;
    for (const auto& [p, s] : m.draws) {
        drawn[p] = true;
        if (!programs[p]) continue;
        ++resolved;
        from_manifest += add_graphics(programs[p], key_for(*programs[p], m.states[s]));
    }

    // The journal's states (made under the same DynamicCaps), whose stages the pack has.
    std::unordered_map<Hash128, std::vector<KeyRecord>, Hash128Hasher> records;
    {
        std::lock_guard lock(mutex_);
        records.swap(recorded_);  // (announce() has nothing left to do)
    }
    for (const auto& [content, recs] : records) {
        if (recs.empty() || shut_) continue;
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
        bool all = true;
        {
            std::lock_guard lock(mutex_);
            for (uint32_t s = 0; s < 6 && all; ++s) {
                if (!(recs.front().stage_mask >> s & 1)) continue;
                auto it = pack_index_.find(recs.front().stages[s]);
                all = it != pack_index_.end();
                if (all) infos[s] = it->second;
            }
        }
        if (!all) continue;
        const ProgramTemplate* t = program_from(infos);
        if (!t->valid) continue;
        for (const KeyRecord& r : recs) {
            if (r.compute) {
                if (compute_seen.insert(t).second) jobs.push_back({Job::compute_job, t, nullptr, {}}), ++computes;
            } else if (drawable(*t)) {
                from_record += add_graphics(t, r.key);
            }
        }
    }

    // The state each kind of program is likeliest drawn in (shape()), for programs no replay drew: with `unseen` every
    // one the manifest names, now (after the rest, at a low priority).
    {
        std::unordered_map<uint64_t, std::unordered_map<uint32_t, uint32_t>> counts[2];  // shape: state: draws
        std::unordered_map<uint32_t, uint32_t> all;
        for (const auto& [p, st] : m.draws)
            if (programs[p]) {
                for (int w = 0; w < 2; ++w) ++counts[w][shape(*programs[p], w == 0)][st];
                ++all[st];
            }
        auto best = [](const std::unordered_map<uint32_t, uint32_t>& c) {
            uint32_t b = 0, n = 0;
            for (const auto& [st, k] : c)
                if (k > n || (k == n && st < b)) b = st, n = k;
            return b;
        };
        std::lock_guard lock(mutex_);
        for (int w = 0; w < 2; ++w)
            for (const auto& [sh, c] : counts[w]) likeliest_[w][sh] = m.states[best(c)];
        if (!all.empty()) likeliest_any_ = m.states[best(all)], have_likeliest_ = true;
    }
    const size_t first_unseen = jobs.size();
    if (options_.unseen) {
        for (size_t k = 0; k < m.programs.size() && !shut_; ++k) {
            if (drawn[k] || !programs[k]) continue;
            PipelineDesc d;
            {
                std::lock_guard lock(mutex_);
                if (!likeliest(*programs[k], d)) continue;
            }
            const PipelineKey key = key_for(*programs[k], d);
            if (library_) jobs.push_back({Job::shaders_job, programs[k], nullptr, key}), ++unseen;
            else unseen += add_graphics(programs[k], key);
        }
    }
    {
        std::lock_guard lock(mutex_);
        manifest_states_ = m.draws.size(), manifest_resolved_ = resolved, unseen_built_ = unseen;
    }
    prebuild_total_ = jobs.size();

    // On all cores but one (the game's), each thread taking the next job.
    unsigned n = options_.prebuild_threads;
    if (!n) n = std::max(std::thread::hardware_concurrency(), 2u) - 1;
    n = std::clamp<unsigned>(n, 1, 64);
    // The start's own states (what the game draws first) at the game's priority, while it boots: loading() holds its
    // draws for them. The rest (unseen) below the game's threads, which they'd starve through a level load.
    std::atomic<size_t> next{0}, boot_left{first_unseen};
    if (!first_unseen) boot_.store(false, std::memory_order_release);
    auto work = [&] {
        bool lowered = false;
        for (;;) {
            if (shut_) return;
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs.size()) return;
            if (i >= first_unseen && !lowered) lower_this_thread(), lowered = true;
            const Job& j = jobs[i];
            switch (j.kind) {
                case Job::graphics_job:
                    if (claim_and_build(*j.e)) prewarmed_.fetch_add(1, std::memory_order_relaxed);
                    break;
                case Job::compute_job:
                    compute(*j.t);
                    prewarmed_.fetch_add(1, std::memory_order_relaxed);
                    break;
                case Job::shaders_job:
                    if (library_part(1, *j.t, j.key) && library_part(2, *j.t, j.key))
                        prewarmed_.fetch_add(1, std::memory_order_relaxed);
                    break;
            }
            prebuild_done_.fetch_add(1, std::memory_order_relaxed);
            if (i < first_unseen && boot_left.fetch_sub(1, std::memory_order_acq_rel) == 1)
                boot_.store(false, std::memory_order_release);
        }
    };
    std::vector<std::thread> threads;
    for (unsigned k = 1; k < n; ++k) {
        try {
            threads.emplace_back(work);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "render: using %u pipeline prebuild workers: %s\n", k, e.what());
            n = k;
            break;
        }
    }
    prebuild_threads_used_ = n;
    work();
    for (std::thread& t : threads) t.join();
    cache_dirty_.store(true, std::memory_order_relaxed);
    if (!jobs.empty())
        std::fprintf(stderr,
                     "render: built ahead %llu of %llu (%llu of the manifest's %llu states, %llu recorded, %llu unseen "
                     "programs, %llu compute) in %.2f s on %u threads\n",
                     static_cast<unsigned long long>(prebuild_done_.load()), static_cast<unsigned long long>(jobs.size()),
                     static_cast<unsigned long long>(from_manifest), static_cast<unsigned long long>(m.draws.size()),
                     static_cast<unsigned long long>(from_record), static_cast<unsigned long long>(unseen),
                     static_cast<unsigned long long>(computes), double(ns_since(t0)) / 1e9, n);
}

PipelinePrebuild PipelineStore::prebuild_progress() const {
    PipelinePrebuild p;
    p.running = prebuilding_.load(std::memory_order_acquire);
    p.done = prebuild_done_.load(std::memory_order_relaxed);
    p.total = prebuild_total_.load(std::memory_order_relaxed);
    return p;
}

// ---- recording a manifest ---------------------------------------------------------------------------------------

void PipelineStore::note_draw(const ProgramTemplate& t, const PipelineDesc& desc) {
    Hasher h;
    h.value(t.content);
    h.value(desc);
    if (!noted_seen_.emplace(h.done(), true).second) return;
    noted_.push_back({t.infos, desc});
}

bool PipelineStore::write_manifest() {
    if (options_.manifest_out.empty()) return true;
    Manifest run;
    {
        std::lock_guard lock(mutex_);
        for (const Noted& n : noted_) {
            Manifest::Program p{};
            bool all = true;
            for (size_t s = 0; s < 5 && all; ++s) {
                if (!n.infos[s]) continue;
                auto it = pack_keys_.find(n.infos[s]);
                all = it != pack_keys_.end();
                if (all) p[s] = it->second;
            }
            if (!all) continue;
            run.programs.push_back(p);
            run.states.push_back(n.desc);
            run.draws.emplace_back(uint32_t(run.programs.size() - 1), uint32_t(run.states.size() - 1));
        }
    }
    Manifest file;
    std::vector<uint8_t> bytes;
    std::string error;
    if (read_file(options_.manifest_out, bytes) && !bytes.empty() &&
        !parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, file, error)) {
        std::fprintf(stderr, "render: pipeline manifest %s: %s (not written)\n", options_.manifest_out.c_str(),
                     error.c_str());
        return false;
    }
    const size_t before = file.draws.size();
    merge_manifest(file, run);
    const bool ok = qilin::host::cache_file::write(options_.manifest_out, encode_manifest(file));
    std::fprintf(stderr, "render: pipeline manifest %s%s: %zu programs, %zu states, %zu draws (%zu new)\n",
                 options_.manifest_out.c_str(), ok ? "" : " NOT written", file.programs.size(), file.states.size(),
                 file.draws.size(), file.draws.size() - before);
    return ok;
}

// ---- frames -----------------------------------------------------------------------------------------------------

void PipelineStore::end_frame() {
    const auto now = Clock::now();
    const bool loading_now = loading();
    if (frames_++ > 0) {
        const double ms = std::chrono::duration<double, std::milli>(now - last_frame_).count();
        worst_frame_ms_ = std::max(worst_frame_ms_, ms);
        if (!loading_now && !last_frame_loading_) worst_gameplay_frame_ms_ = std::max(worst_gameplay_frame_ms_, ms);
    }
    last_frame_ = now;
    last_frame_loading_ = loading_now;
    const uint64_t waited = waited_.n.load(std::memory_order_relaxed);
    if (waited != last_waited_) ++waited_frames_, last_waited_ = waited;
    const uint64_t gameplay = gameplay_waited_.n.load(std::memory_order_relaxed);
    if (gameplay != last_gameplay_waited_) ++gameplay_waited_frames_, last_gameplay_waited_ = gameplay;
    const uint64_t gameplay_ns = gameplay_waited_.ns.load(std::memory_order_relaxed);
    worst_gameplay_stall_ms_ = std::max(worst_gameplay_stall_ms_, double(gameplay_ns - last_gameplay_ns_) / 1e6);
    last_gameplay_ns_ = gameplay_ns;
    const uint64_t incomplete = skipped_.load(std::memory_order_relaxed) + substituted_.load(std::memory_order_relaxed);
    if (incomplete != last_incomplete_) ++incomplete_frames_, last_incomplete_ = incomplete;
    const uint64_t stall = waited_.ns.load(std::memory_order_relaxed) + inline_links_.ns.load(std::memory_order_relaxed);
    worst_stall_ms_ = std::max(worst_stall_ms_, double(stall - last_stall_ns_) / 1e6);
    last_stall_ns_ = stall;
}

}  // namespace nx::render::detail
