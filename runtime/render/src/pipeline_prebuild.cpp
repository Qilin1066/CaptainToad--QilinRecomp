// Building ahead (pipeline_store.hpp): the pipeline manifest's file format, the prebuild at start on all cores but
// one, recording a run's states into a manifest, and the frame counts.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <unordered_set>
#include "qilin/rt/file.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#include <pthread.h>
#include <pthread/qos.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "pipeline_store.hpp"
#include "qilin/host/cache_file.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/big_read.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/text.hpp"

namespace nx::render::detail {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t ns_since(Clock::time_point t) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
}

}  // namespace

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

namespace {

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
bool parse_list(std::string_view s, std::span<uint32_t> out) {
    for (size_t k = 0; k < out.size(); ++k) {
        const bool last = k + 1 == out.size();
        const size_t comma = last ? s.size() : s.find(',');
        if (comma == std::string_view::npos || !parse_hex(s.substr(0, comma), out[k])) return false;
        if (!last) s.remove_prefix(comma + 1);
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
        else if (name == "lt") ok = parse_hex(value, d.late_tests) && d.late_tests <= 1;
        else if (name == "le") ok = parse_hex(value, d.logic_op_enable);
        else if (name == "lo") ok = parse_hex(value, d.logic_op);
        else if (name == "be") ok = parse_hex(value, d.blend_enable);
        else if (name == "m") ok = parse_hex(value, d.masks);
        else if (name == "i") ok = parse_hex(value, d.instanced);
        else if (indexed('c', 8)) ok = parse_hex(value, d.color_nvn[index]);
        else if (indexed('b', 8)) {
            uint32_t b[6]{};
            if (!parse_list(value, b)) return false;
            d.blend[index] = {b[0], b[1], b[2], b[3], b[4], b[5]};
        } else if (indexed('a', 32)) {
            uint32_t a[3]{};
            if (!parse_list(value, a)) return false;
            d.attribs[index] = {a[0], a[1], a[2]};
        } else ok = false;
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
    field("lt", d.late_tests, 0);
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
    error.clear();
    qilin::rt::skip_utf8_bom(text);
    size_t line_no = 0;
    bool header = false;
    while (!text.empty()) {
        const auto line = qilin::rt::trim_number(qilin::rt::take_line(text));
        ++line_no;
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
            if (tokens.size() != 3) return fail("a draw names a program and a state above it");
            const auto p = qilin::rt::parse_integer<uint32_t>(tokens[1]);
            const auto s = qilin::rt::parse_integer<uint32_t>(tokens[2]);
            if (!p || !s || *p >= out.programs.size() || *s >= out.states.size())
                return fail("a draw names a program and a state above it");
            out.draws.emplace_back(*p, *s);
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

std::string encode_drawn(const Manifest& m) {
    std::string s = encode_manifest(m);
    const uint64_t sum = hash64(s.data(), s.size());
    s += "# whole ";
    hex_append(s, uint32_t(sum >> 32)), s += ' ', hex_append(s, uint32_t(sum)), s += '\n';
    return s;
}

bool parse_drawn(std::string_view text, Manifest& out) {
    out = {};
    const size_t at = text.rfind("# whole ");
    if (at == std::string_view::npos) return false;
    const uint64_t sum = hash64(text.data(), at);
    std::string expected;
    hex_append(expected, uint32_t(sum >> 32)), expected += ' ', hex_append(expected, uint32_t(sum)), expected += '\n';
    std::string error;
    return text.substr(at + 8) == expected && parse_manifest(text.substr(0, at), out, error);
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

CheckedCode checked_code(const nx::gpu::ShaderInfo& info) {
    using State = CheckedCode::State;
    CheckedCode out{State::good, info.code()};
    Hash128 known;
    if (!info.late || !info.kept_hash.get(known.lo, known.hi)) return out;
    static std::atomic<int> told{0};
    if (out.code.words.empty()) {
        out.state = State::unreadable;
        if (told.fetch_add(1) < 10) qilin::host::note("render: a shader can't be read from shaders.pack (its drive is gone?); tried again when it is needed");
    } else if (!(stage_hash(info, out.code.words) == known)) {
        out.state = State::damaged;
        if (told.fetch_add(1) < 10)
            qilin::host::note("render: a shader in shaders.pack is damaged and left out (it was whole when the pack was first read): "
                              "make shaders.pack again, or copy it anew");
    }
    return out;
}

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
    const nx::gpu::ShaderInfo* fs = t.infos[size_t(nx::gpu::Stage::fragment)];
    const TargetFormats targets = predict_targets(d, gpu_);
    const KeyResult r = make_key(d, targets, t.content.lo, t.content.hi, vs ? vs->input_mask : 0,
                                 fs ? fs->fragment_output_map : 0, gpu_);
    PipelineKey key = canonical(r.key, caps_);
    // As the draw will say (draw_tests_late); the state may be another program's, with an alpha test this one hasn't.
    key.late_tests = (t.own_depth && targets.samples > VK_SAMPLE_COUNT_1_BIT) || (t.alpha_tested && d.late_tests);
    return key;
}

void PipelineStore::use_pack(const nx::gpu::ShaderPack* pack) {
    pack_started_ = true;
    if (!pack || shut_ || prebuild_.joinable()) return;
    if (!options_.prewarm && !options_.prewarm_modules && !recording_) return;
    prebuilding_.store(true, std::memory_order_release);
    if (options_.prewarm) boot_.store(true, std::memory_order_release);
    try {
        prebuild_ = std::thread([this, pack] {
            // Only a head start: without the memory for it the pipelines are built as the game draws, and it goes on.
            try {
                prebuild(pack);
            } catch (const std::exception& e) {
                qilin::host::note("render: pipeline prebuild stopped: %s", e.what());
            }
            prebuild_ended_.store(true, std::memory_order_release);
        });
    } catch (const std::exception& e) {
        boot_.store(false, std::memory_order_release);
        prebuilding_.store(false, std::memory_order_release);
        qilin::host::note("render: pipeline prebuild could not start: %s", e.what());
    }
}

void PipelineStore::prebuild(const nx::gpu::ShaderPack* pack) {
    std::vector<KeyedStage> stages;
    const auto keys = pack->keys();
    stages.reserve(keys.size());
    // At the first start with a pack every record is looked at, by this thread and in the game's own order by the game's:
    // the file from front to back first, so that neither waits for the disk at each.
    if (!pack->from_kept()) {
        const qilin::rt::BigRead turn;
        const auto t0 = Clock::now();
        const uint64_t bytes = pack->read_ahead(keys, shut_);
        qilin::host::note("render: shaders.pack is new here: %.1f MB read in %.2f s", double(bytes) / 1e6, double(ns_since(t0)) / 1e9);
    }
    for (const nx::gpu::ShaderKey& k : keys) {
        if (shut_ && !recording_) break;  // (a manifest being recorded needs every key, however short the run)
        if (auto info = pack->find(k); info && *info) stages.emplace_back(k, *info);
    }
    prebuild_stages(stages, pack->from_kept() ? pack : nullptr);
    // (Every record was read for this: from the next start on they are read as they are needed.)
    if (!pack->from_kept() && pack->keep()) qilin::host::note("render: what shaders.pack holds is noted for the next start");
}

void PipelineStore::prebuild_now(std::span<const KeyedStage> stages) {
    if (shut_ || prebuild_.joinable()) return;
    pack_started_ = true;
    prebuilding_.store(true, std::memory_order_release);
    if (options_.prewarm) boot_.store(true, std::memory_order_release);
    prebuild_stages(stages);
}

void PipelineStore::prebuild_stages(std::span<const KeyedStage> stages, const nx::gpu::ShaderPack* pack) {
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
    struct IndexedStage {
        const KeyedStage* source;
        Hash128 hash;
    };
    std::vector<IndexedStage> found;
    std::unordered_map<nx::gpu::ShaderKey, const nx::gpu::ShaderInfo*, KeyHasher> by_key;
    found.reserve(stages.size());
    by_key.reserve(stages.size());
    for (const KeyedStage& stage : stages) {
        if (shut_ && !recording_) return;
        const auto& [k, info] = stage;
        if (!info) continue;
        found.push_back({&stage, stage_hash(*info)});
        by_key.emplace(k, info);
    }
    {
        std::lock_guard lock(mutex_);
        for (const auto& [source, hash] : found) pack_index_.emplace(hash, source->second);
        for (const auto& [k, info] : by_key) pack_keys_.emplace(info, k);
    }
    pack_indexed_.n += found.size();
    pack_indexed_.ns += ns_since(t0);
    if (options_.prewarm_modules) {
        const auto t1 = Clock::now();
        for (const auto& [source, hash] : found) {
            if (shut_) return;
            module(*source->second, hash);
        }
        modules_prewarmed_.n += found.size();
        modules_prewarmed_.ns += ns_since(t1);
    }
    if (!options_.prewarm) return;

    // The jobs, in the order they're wanted: compute programs, the manifest's draws (in the order the game first drew
    // them), this machine's recorded states, then the manifest's programs nobody drew.
    struct Job {
        enum Kind : uint8_t { graphics_job, compute_job, unseen_job } kind = graphics_job;
        const ProgramTemplate* t = nullptr;
        GraphicsEntry* e = nullptr;
        size_t program = 0;  // (the manifest's, for unseen_job)
    };
    std::vector<Job> jobs;
    uint64_t from_manifest = 0, from_record = 0, computes = 0;
    auto add_graphics = [&](const ProgramTemplate* t, const PipelineKey& key) {
        bool created = false;
        GraphicsEntry* e = entry(*t, key, created);
        if (created) jobs.push_back({Job::graphics_job, nullptr, e});
        return created;
    };
    Manifest m;
    std::string error;
    if (manifest_overridden_) {
        m = std::move(manifest_override_);
    } else if (!options_.manifest_file.empty()) {
        std::vector<uint8_t> bytes;
        if (!read_file(qilin::native_path(options_.manifest_file), bytes))
            qilin::host::note("render: no pipeline manifest at %s", options_.manifest_file.c_str());
        else if (!parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, m, error))
            qilin::host::note("render: pipeline manifest %s: %s", options_.manifest_file.c_str(), error.c_str());
    } else if (options_.manifest && !parse_manifest(builtin_manifest(), m, error)) {
        qilin::host::note("render: the built-in pipeline manifest: %s", error.c_str());
    }
    // What was drawn on this machine beside those, whichever version of the program or its driver that was with.
    if (keep_drawn_) {
        std::vector<uint8_t> bytes;
        Manifest mine;
        if (read_file(drawn_path_, bytes) && !parse_drawn({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, mine))
            qilin::host::note("render: drawn.manifest is damaged: started again");
        merge_manifest(m, mine);
        std::lock_guard lock(mutex_);
        drawn_ = std::move(mine);
    }
    std::vector<bool> drawn(m.programs.size());
    for (const auto& [p, s] : m.draws)
        if (p < drawn.size() && s < m.states.size()) drawn[p] = true;

    // The code all that takes, where it isn't read yet: once through the file, before the threads ask for it here and there.
    if (pack) {
        std::unordered_set<Hash128, Hash128Hasher> recorded;
        {
            std::lock_guard lock(mutex_);
            for (const auto& [content, recs] : recorded_)
                if (!recs.empty())
                    for (uint32_t s = 0; s < 6; ++s)
                        if (recs.front().stage_mask >> s & 1) recorded.insert(recs.front().stages[s]);
        }
        std::vector<nx::gpu::ShaderKey> wanted;
        for (const auto& [source, hash] : found)
            if (source->second->stage == Stage::compute || recorded.contains(hash)) wanted.push_back(source->first);
        for (size_t p = 0; p < drawn.size(); ++p)
            if (drawn[p])
                for (const nx::gpu::ShaderKey& k : m.programs[p])
                    if (!is_zero(k)) wanted.push_back(k);
        const qilin::rt::BigRead turn;
        const auto t1 = Clock::now();
        const uint64_t bytes = pack->read_ahead(wanted, shut_);
        qilin::host::note("render: %.1f MB of shaders.pack read ahead in %.2f s", double(bytes) / 1e6, double(ns_since(t1)) / 1e9);
    }

    std::unordered_set<const ProgramTemplate*> compute_seen;
    for (const IndexedStage& stage : found) {
        const auto* info = stage.source->second;
        if (info->stage != Stage::compute) continue;
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
        infos[size_t(Stage::compute)] = info;
        const ProgramTemplate* t = program_from(infos);
        if (t->valid && compute_seen.insert(t).second) jobs.push_back({Job::compute_job, t}), ++computes;
    }

    // The manifest's programs, those the pack has every stage of (and that are drawn here at all). Those nobody drew only
    // if they are to be built too, and then on the workers: they are two thirds of the pack's code.
    const auto manifest_infos = [&](size_t k) -> std::optional<std::array<const nx::gpu::ShaderInfo*, 6>> {
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
        for (size_t s = 0; s < 5; ++s) {
            if (is_zero(m.programs[k][s])) continue;
            const auto it = by_key.find(m.programs[k][s]);
            if (it == by_key.end() || size_t(it->second->stage) != s) return std::nullopt;
            infos[s] = it->second;
        }
        return infos;
    };
    const auto program_at = [&](size_t k) -> const ProgramTemplate* {
        const auto infos = manifest_infos(k);
        if (!infos || !(*infos)[size_t(Stage::vertex)]) return nullptr;
        const ProgramTemplate* t = program_from(*infos);
        return drawable(*t) ? t : nullptr;
    };
    std::vector<const ProgramTemplate*> programs(m.programs.size());
    for (size_t k = 0; k < m.programs.size() && !shut_; ++k)
        if (drawn[k]) programs[k] = program_at(k);
    uint64_t resolved = 0;
    for (const auto& [p, s] : m.draws) {
        if (shut_) return;
        if (p >= programs.size() || s >= m.states.size() || !programs[p]) continue;
        ++resolved;
        const PipelineKey key = key_for(*programs[p], m.states[s]);
        from_manifest += add_graphics(programs[p], key);
        if (keep_drawn_) {
            std::lock_guard lock(mutex_);
            manifest_keys_.insert(key);
        }
    }
    {
        std::lock_guard lock(mutex_);
        manifest_known_ = true;
    }

    // Take journal states only after the pack provided a working program. The game can announce missing stages later.
    struct JournalProgram {
        ProgramIdentity identity;
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
    };
    std::vector<JournalProgram> available;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [content, recs] : recorded_) {
            if (shut_) return;
            if (recs.empty()) continue;
            const KeyRecord& first = recs.front();
            JournalProgram candidate{{content, first.stage_mask, first.stages}};
            bool all = true;
            for (size_t s = 0; s < candidate.infos.size(); ++s) {
                if (!(first.stage_mask >> s & 1)) continue;
                const auto it = pack_index_.find(first.stages[s]);
                if (it == pack_index_.end() || size_t(it->second->stage) != s) {
                    all = false;
                    break;
                }
                candidate.infos[s] = it->second;
            }
            if (all) available.push_back(candidate);
        }
    }
    for (const JournalProgram& candidate : available) {
        if (shut_) return;
        const ProgramTemplate* t = program_from(candidate.infos, candidate.identity);
        if (!t->valid) continue;
        for (const KeyRecord& r : take_recorded(candidate.identity.content)) {
            if (r.compute) {
                if (compute_seen.insert(t).second) jobs.push_back({Job::compute_job, t}), ++computes;
            } else if (drawable(*t)) {
                from_record += add_graphics(t, r.key);
            }
        }
    }

    // The state each kind of program is likeliest drawn in (shape()), for programs no replay drew: with `unseen` every
    // one the manifest names, now (after the rest, at a low priority).
    {
        std::array<std::unordered_map<uint64_t, std::unordered_map<uint32_t, uint32_t>>, 2> counts;
        std::unordered_map<uint32_t, uint32_t> all;
        std::vector<std::array<uint64_t, 2>> shapes(programs.size());
        for (size_t p = 0; p < programs.size(); ++p)
            if (programs[p] && drawn[p]) shapes[p] = {shape(*programs[p], true), shape(*programs[p], false)};
        for (const auto& [p, st] : m.draws)
            if (p < programs.size() && st < m.states.size() && programs[p]) {
                for (size_t w = 0; w < counts.size(); ++w) ++counts[w][shapes[p][w]][st];
                ++all[st];
            }
        auto best = [](const std::unordered_map<uint32_t, uint32_t>& c) {
            uint32_t b = 0, n = 0;
            for (const auto& [st, k] : c)
                if (k > n || (k == n && st < b)) b = st, n = k;
            return b;
        };
        decltype(likeliest_) likely;
        for (size_t w = 0; w < counts.size(); ++w) {
            likely[w].reserve(counts[w].size());
            for (const auto& [sh, c] : counts[w]) likely[w].emplace(sh, m.states[best(c)]);
        }
        const uint32_t overall = best(all);
        std::lock_guard lock(mutex_);
        for (size_t w = 0; w < counts.size(); ++w) likeliest_[w].swap(likely[w]);
        have_likeliest_ = !all.empty();
        if (have_likeliest_) likeliest_any_ = m.states[overall];
    }
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
    constexpr bool here = false;  // (minutes of compiling: a phone's battery is worth more)
#else
    constexpr bool here = true;
#endif
    if (here && library_ && options_.quietly && !options_.unseen) {
        std::vector<std::array<const nx::gpu::ShaderInfo*, 6>> left;
        for (size_t k = 0; k < m.programs.size(); ++k) {
            if (drawn[k]) continue;
            const auto infos = manifest_infos(k);
            if (infos && (*infos)[size_t(Stage::vertex)]) left.push_back(*infos);
        }
        std::lock_guard lock(mutex_);
        undrawn_ = std::move(left);
    }
    const size_t first_unseen = jobs.size();
    if (options_.unseen) {
        for (size_t k = 0; k < m.programs.size(); ++k)
            if (!drawn[k]) jobs.push_back({Job::unseen_job, nullptr, nullptr, k});
    }
    std::atomic<uint64_t> unseen{0};
    const auto build_unseen = [&](size_t k) {
        const ProgramTemplate* const t = program_at(k);
        if (!t) return;
        bool built = false;
        if (library_) {
            built = build_parts(*t);
            ++unseen;
        } else {
            PipelineDesc d;
            {
                std::lock_guard lock(mutex_);
                if (!likeliest(*t, d)) return;
            }
            const PipelineKey key = key_for(*t, d);
            bool created = false;
            GraphicsEntry* const e = entry(*t, key, created);
            if (!created) return;
            built = claim_and_build(*e) && e->pipeline;
            ++unseen;
        }
        if (built) prewarmed_.fetch_add(1, std::memory_order_relaxed);
    };
    {
        std::lock_guard lock(mutex_);
        manifest_states_ = m.draws.size(), manifest_resolved_ = resolved, unseen_built_ = 0;
    }
    prebuild_total_ = jobs.size();
    prebuild_done_ = 0;
    prebuild_threads_used_ = 0;
    if (jobs.empty() || shut_) return;

    // On all cores but one (the game's), each thread taking the next job.
    unsigned n = options_.prebuild_threads;
    if (!n) n = std::max(std::thread::hardware_concurrency(), 2u) - 1;
    n = static_cast<unsigned>(std::min<size_t>(std::clamp(n, 1u, 64u), jobs.size()));
    // The start's own states (what the game draws first) at the game's priority, while it boots: loading() holds its
    // draws for them. The rest (unseen) below the game's threads, which they'd starve through a level load.
    std::atomic<size_t> next{0}, boot_left{first_unseen};
    if (!first_unseen) boot_.store(false, std::memory_order_release);
    // Those are thousands, a quarter of a minute's work for every core: on a few cores only, or the game's frames come
    // late for as long as it takes (99th percentile 25 ms instead of 20 with all of them).
    const unsigned for_unseen = std::max(1u, n / 4);
    auto work = [&](unsigned worker) {
        bool lowered = false;
        for (;;) {
            if (shut_) return;
            size_t i = next.load(std::memory_order_relaxed);
            do {
                if (i >= jobs.size() || (i >= first_unseen && worker >= for_unseen)) return;
            } while (!next.compare_exchange_weak(i, i + 1, std::memory_order_relaxed));
            if (i >= first_unseen && !lowered) lower_this_thread(), lowered = true;
            const Job& j = jobs[i];
            switch (j.kind) {
                case Job::graphics_job:
                    if (claim_and_build(*j.e) && j.e->pipeline) prewarmed_.fetch_add(1, std::memory_order_relaxed);
                    break;
                case Job::compute_job:
                    if (compute(*j.t)) prewarmed_.fetch_add(1, std::memory_order_relaxed);
                    break;
                case Job::unseen_job:
                    build_unseen(j.program);
                    break;
            }
            prebuild_done_.fetch_add(1, std::memory_order_relaxed);
            if (i < first_unseen && boot_left.fetch_sub(1, std::memory_order_acq_rel) == 1)
                boot_.store(false, std::memory_order_release);
        }
    };
    const auto guarded = [&work](unsigned worker) {  // (out of memory: this thread's part isn't built ahead, the others go on)
        try {
            work(worker);
        } catch (const std::exception& e) {
            qilin::host::note("render: a pipeline prebuild worker stopped: %s", e.what());
        }
    };
    std::vector<std::thread> threads;
    for (unsigned k = 1; k < n; ++k) {
        try {
            threads.emplace_back(guarded, k);
        } catch (const std::exception& e) {
            qilin::host::note("render: using %u pipeline prebuild workers: %s", k, e.what());
            n = k;
            break;
        }
    }
    prebuild_threads_used_ = n;
    guarded(0);
    for (std::thread& t : threads) t.join();
    {
        std::lock_guard lock(mutex_);
        unseen_built_ = unseen;
    }
    qilin::host::note("render: built ahead %llu of %llu (%llu of the manifest's %llu states, %llu recorded, %llu unseen "
                 "programs, %llu compute) in %.2f s on %u threads",
                 static_cast<unsigned long long>(prebuild_done_.load()), static_cast<unsigned long long>(jobs.size()),
                 static_cast<unsigned long long>(from_manifest), static_cast<unsigned long long>(m.draws.size()),
                 static_cast<unsigned long long>(from_record), static_cast<unsigned long long>(unseen.load()),
                 static_cast<unsigned long long>(computes), double(ns_since(t0)) / 1e9, n);
}

bool PipelineStore::build_parts(const ProgramTemplate& t) {
    PipelineDesc d;
    {
        std::lock_guard lock(mutex_);
        if (!likeliest(t, d)) return false;
    }
    const PipelineKey key = key_for(t, d);
    return library_part(1, t, key) && library_part(2, t, key);
}

bool PipelineStore::warm(const std::array<const nx::gpu::ShaderInfo*, 6>& infos, const ProgramIdentity& identity) {
    std::unique_ptr<ProgramTemplate> t;
    if (!program_from(infos, identity, &t)) return false;  // (the game made it: built at its draws, or as its course loaded)
    bool built = false;
    PipelineDesc d;
    bool known = false;
    if (drawable(*t)) {
        std::lock_guard lock(mutex_);
        known = likeliest(*t, d);
    }
    if (known) {
        const PipelineKey key = key_for(*t, d);
        // (The vertex module as the program has it: an integer attribute's variant isn't known before the draw.)
        const VkShaderModule vertex = t->modules[size_t(nx::gpu::Stage::vertex)];
        const VkShaderModule fragment = t->modules[size_t(nx::gpu::Stage::fragment)];
        const std::array parts{make_part(1, *t, key, vertex, fragment), make_part(2, *t, key, vertex, fragment)};
        built = parts[0] && parts[1];
        for (const VkPipeline p : parts)
            if (p) vkDestroyPipeline(gpu_.device, p, nullptr);
    }
    for (const VkShaderModule m : t->modules)
        if (m) vkDestroyShaderModule(gpu_.device, m, nullptr);
    return built;
}

void PipelineStore::build_quietly(const std::unordered_set<Hash128, Hash128Hasher>& made) {
    lower_this_thread();
    std::vector<std::array<const nx::gpu::ShaderInfo*, 6>> programs;
    {
        std::lock_guard lock(mutex_);
        programs.swap(undrawn_);
    }
    const auto t0 = Clock::now();
    uint64_t built = 0;
    struct Dirty {  // the driver's cache is saved once for all of it, not over and over as it grows
        std::atomic<bool>& dirty;
        uint64_t& built;
        ~Dirty() {
            if (built) dirty.store(true, std::memory_order_relaxed);
        }
    } dirty{cache_dirty_, built};
    for (const auto& infos : programs) {
        while (hold_quiet_.load(std::memory_order_relaxed) && !shut_) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (shut_) return;
        const auto t1 = Clock::now();
        // (The manifest pairs up more than the game makes: of 2,626 programs no run drew, 943 are made at every boot, a
        // course adds up to 41, and 1,616 were in none of four recorded courses.)
        const ProgramIdentity identity = identify(infos);
        if (!made.contains(identity.content)) continue;
        if (warm(infos, identity.retry ? identify(infos) : identity)) ++built, parts_ahead_.fetch_add(1, std::memory_order_relaxed);
        // As long a rest as the work took: half a core at most, and that only where the game leaves it.
        const auto took = std::chrono::nanoseconds(ns_since(t1));
        std::this_thread::sleep_for(std::min<std::chrono::nanoseconds>(took, std::chrono::milliseconds(100)));
    }
    if (built)
        qilin::host::note("render: the shaders of %llu programs no recorded run drew made ready in %.1f s",
                     static_cast<unsigned long long>(built), double(ns_since(t0)) / 1e9);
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

void PipelineStore::note_drawn(const ProgramTemplate& t, const PipelineDesc& desc, const PipelineKey& key) {
    if (!keep_drawn_ || drawn_seen_.size() >= kMostDrawn || !drawn_seen_.insert(key).second) return;
    std::lock_guard lock(mutex_);
    if (!manifest_known_ || !manifest_keys_.contains(key)) drawn_new_.emplace_back(key, Noted{t.infos, desc});
}

bool PipelineStore::take_drawn() {
    std::lock_guard lock(mutex_);
    if (!manifest_known_ || drawn_new_.empty()) return false;
    Manifest fresh;
    for (const auto& [key, n] : drawn_new_) {
        if (drawn_.draws.size() + fresh.draws.size() >= kMostDrawn) break;
        if (!manifest_keys_.insert(key).second) continue;
        Manifest::Program p{};
        bool all = true;
        for (size_t s = 0; s < 5 && all; ++s) {
            if (!n.infos[s]) continue;
            const auto it = pack_keys_.find(n.infos[s]);
            all = it != pack_keys_.end();
            if (all) p[s] = it->second;
        }
        if (!all) continue;  // (a shader the pack hasn't: nothing to build it from at a start)
        fresh.programs.push_back(p), fresh.states.push_back(n.desc);
        fresh.draws.emplace_back(uint32_t(fresh.programs.size() - 1), uint32_t(fresh.states.size() - 1));
    }
    drawn_new_.clear();
    const size_t before = drawn_.draws.size();
    merge_manifest(drawn_, fresh);
    return drawn_.draws.size() != before;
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
    const auto path = qilin::native_path(options_.manifest_out);
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if ((ec && ec != std::errc::no_such_file_or_directory) ||
        (std::filesystem::exists(status) && !read_file(path, bytes))) {
        qilin::host::note("render: pipeline manifest %s: cannot read the existing file", options_.manifest_out.c_str());
        return false;
    }
    if (!bytes.empty() && !parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, file, error)) {
        qilin::host::note("render: pipeline manifest %s: %s (not written)", options_.manifest_out.c_str(),
                     error.c_str());
        return false;
    }
    const size_t before = file.draws.size();
    merge_manifest(file, run);
    const bool ok = qilin::host::cache_file::write(path, encode_manifest(file));
    qilin::host::note("render: pipeline manifest %s%s: %zu programs, %zu states, %zu draws (%zu new)",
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
        if (!loading_now && !last_frame_loading_ && ms > worst_gameplay_frame_ms_) worst_gameplay_frame_ms_ = ms, worst_gameplay_frame_ = frames_;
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

namespace nx::render {

namespace {

std::expected<detail::Manifest, std::string> read_manifest_file(const std::filesystem::path& path) {
    std::string text, error;
    const auto label = qilin::utf8_path(path);
    if (!qilin::rt::read_file(path, text)) return std::unexpected("cannot read pipeline manifest " + label);
    detail::Manifest manifest;
    if (!detail::parse_manifest(text, manifest, error)) return std::unexpected(label + ": " + error);
    return manifest;
}

PipelineManifestInfo manifest_counts(const detail::Manifest& manifest, const nx::gpu::ShaderPack* pack) {
    PipelineManifestInfo result{manifest.programs.size(), manifest.states.size(), manifest.draws.size()};
    std::vector<bool> drawn(result.programs), used(result.states);
    for (const auto& [program, state] : manifest.draws) drawn[program] = used[state] = true;
    result.undrawn_programs = static_cast<size_t>(std::ranges::count(drawn, false));
    result.unused_states = static_cast<size_t>(std::ranges::count(used, false));
    std::map<nx::gpu::ShaderKey, std::expected<nx::gpu::Stage, nx::gpu::ShaderError>> known;
    for (const auto& program : manifest.programs) {
        bool incomplete = false;
        for (size_t slot = 0; slot < program.size(); ++slot) {
            const auto& key = program[slot];
            if (detail::is_zero(key)) continue;
            ++result.shader_references;
            if (!pack) continue;
            auto [it, fresh] = known.try_emplace(key);
            if (fresh) it->second = pack->record_stage(key);
            const auto& stage = it->second;
            if (!stage) {
                if (stage.error() == nx::gpu::ShaderError::not_in_pack) ++result.missing_shaders;
                else ++result.unreadable_shaders;
                incomplete = true;
            } else if (static_cast<size_t>(*stage) != slot) {
                ++result.mismatched_stages;
                incomplete = true;
            }
        }
        if (incomplete) ++result.incomplete_programs;
    }
    return result;
}

}  // namespace

std::expected<PipelineManifestInfo, std::string> inspect_pipeline_manifest(const std::filesystem::path& path,
                                                                           const nx::gpu::ShaderPack* pack) {
    auto manifest = read_manifest_file(path);
    if (!manifest) return std::unexpected(manifest.error());
    auto result = manifest_counts(*manifest, pack);
    detail::Manifest distinct;
    detail::merge_manifest(distinct, *manifest);
    result.duplicate_programs = result.programs - distinct.programs.size();
    result.duplicate_states = result.states - distinct.states.size();
    result.duplicate_draws = result.draws - distinct.draws.size();
    return result;
}

std::expected<PipelineManifestInfo, std::string> combine_pipeline_manifests(
    std::span<const std::filesystem::path> sources, const std::filesystem::path& destination) {
    if (sources.empty()) return std::unexpected("no pipeline manifests to merge");
    detail::Manifest combined;
    for (const auto& path : sources) {
        auto manifest = read_manifest_file(path);
        if (!manifest) return std::unexpected(manifest.error());
        detail::merge_manifest(combined, *manifest);
    }
    const auto result = manifest_counts(combined, nullptr);
    std::error_code error;
    if (!qilin::rt::write_new_file_atomically(destination, detail::encode_manifest(combined), &error))
        return std::unexpected("cannot write pipeline manifest " + qilin::utf8_path(destination) + " (" + error.message() + ")");
    return result;
}

}  // namespace nx::render
