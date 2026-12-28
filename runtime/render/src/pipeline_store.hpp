#pragma once
// The renderer's pipelines and what they are made from: shader modules, program layouts, graphics and compute
// pipelines, and (with VK_EXT_graphics_pipeline_library) their stage libraries. One store per attached renderer; it
// owns all of them until detach, so a program created again with the same code finds its pipelines built.
//
// The aim: the draw thread never waits for a compile, on any device.
// - Fewer pipelines. What the device sets per draw (DynamicCaps: blend, logic op, polygon mode, coverage, clip depth,
//   topology, vertex input) stays out of the key (canonical(), pipeline_key.hpp): with all of them, a program has
//   about one pipeline per set of target formats.
// - Everything built before it is needed (pipeline_prebuild.cpp). At start, on all cores but one: every compute
//   program of the shader pack; the states of the pipeline manifest (runtime/render/data/pipelines.manifest: the
//   states the game draws with, from replays across the game, as NVN state and shader keys: the same on every device);
//   the states this machine recorded before (the journal); and with `unseen`, for each program the manifest names
//   but never saw drawn, its likeliest state. The disk cache keeps the result, so a second start takes a fraction of
//   the time.
// - Never blocking on what's still missing (MissingPipeline::closest, the default). With the library, a program whose
//   shader stages are built links any state at once (no compile). Otherwise a draw takes a pipeline built for the
//   same program and targets that differs only in blend state (closest()), or is skipped; either way the exact one is
//   queued first on the workers and used from the next draw it's ready for.
//
// - What this machine drew beyond the manifest, in the manifest's own terms (<folder>/drawn.manifest). The journal's keys hold
//   for one translation of the shaders, one device and one set of dynamic states: a new shader pack, renderer or driver
//   drops it. These don't, so what was once seen on this machine is built ahead after an update as well.
//
// - Content keys. A stage is known by a 128-bit hash of its SPIR-V and bindings, a program by the hash of its stages'
//   (PipelineKey::program, program_hi). Unlike the program's address they are the same from run to run.
// - The disk cache (pipeline_cache.cpp): the VkPipelineCache in <folder>/<device UUID>.cache under a header that names
//   the device, the driver and the file's version; and the record of every pipeline state used,
//   <folder>/<device UUID>.keys, a journal of checksummed records. A file that is another driver's, another version
//   or damaged is set aside (the cache) or kept up to the first bad record (the journal) and written whole again.
// - Building (pipeline_async.cpp): a build is claimed by one thread only; workers take `now` jobs (a draw is missing
//   it) before `later` ones.
// - With the graphics pipeline library: a program's pre-rasterization and fragment shader stages are compiled once
//   each as libraries, the vertex input and the fragment output as small libraries per state; a pipeline is a fast
//   link of the four (well under a millisecond), and an optimized link replaces it later from a worker.
//
// Threads: everything public here is the main thread's except where said. Workers make Vulkan objects (modules,
// layouts, pipelines) and never destroy any that a command buffer could use; the store destroys everything on the
// main thread, after the workers have stopped.
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nx/render/pipelines.hpp"
#include "pipeline_key.hpp"
#include "replayer.hpp"
#include "spirv_patch.hpp"

namespace nx::render::detail {

// ---- content hashes ---------------------------------------------------------------------------------------------

struct Hash128 {
    uint64_t lo = 0, hi = 0;
    bool operator==(const Hash128&) const = default;
    explicit operator bool() const { return lo || hi; }
};
struct Hash128Hasher {
    size_t operator()(const Hash128& h) const { return size_t(h.lo ^ (h.hi * 0x9e3779b97f4a7c15ull)); }
};

// Two independent 64-bit lanes over the bytes, 8 at a time.
class Hasher {
public:
    void bytes(const void* p, size_t n);
    template <class T>
    void value(const T& v) {
        bytes(&v, sizeof v);
    }
    template <class T>
    void span(std::span<const T> s) {
        value(uint64_t(s.size()));
        bytes(s.data(), s.size_bytes());
    }
    Hash128 done() const;

private:
    uint64_t a_ = 0x243f6a8885a308d3ull, b_ = 0x13198a2e03707344ull, n_ = 0;
};
uint64_t hash64(const void* p, size_t n);
void lower_this_thread();  // below the game's threads

// A stage: its kind, SPIR-V and bindings (everything a module and a layout are made from).
Hash128 stage_hash(const nx::gpu::ShaderInfo& info);
Hash128 stage_hash(const nx::gpu::ShaderInfo& info, std::span<const uint32_t> code);  // of this code, whatever it kept
// A stage's SPIR-V for the driver: code read only now (ShaderInfo::late) is first compared with the hash it had when the
// whole pack was read. Any thread; pipeline_prebuild.cpp.
struct CheckedCode {
    enum class State : uint8_t { good, unreadable, damaged } state = State::good;
    nx::gpu::ShaderCode code;
};
CheckedCode checked_code(const nx::gpu::ShaderInfo& info);

// ---- the files (pipeline_cache.cpp; no Vulkan, for the tests) ---------------------------------------------------

// What the cache file's data must have been made by.
struct DeviceIds {
    uint32_t vendor = 0, device = 0, driver_version = 0;
    std::array<uint8_t, 16> device_uuid{}, driver_uuid{}, cache_uuid{};
    bool operator==(const DeviceIds&) const = default;
};
enum class CacheRead : uint8_t { ok, missing, other_device, old_version, damaged };
const char* to_string(CacheRead r);
// The file's bytes: a header naming the device, driver and version, the size and a checksum, then the driver's data.
std::string encode_cache(const DeviceIds& ids, std::span<const uint8_t> data);
CacheRead decode_cache(std::span<const uint8_t> file, const DeviceIds& ids, std::vector<uint8_t>& data);

// One state the game used: its program's stages and the pipeline key (graphics: canonical), or the program alone.
struct KeyRecord {
    uint32_t compute = 0;
    uint32_t stage_mask = 0;            // bit per Stage
    std::array<Hash128, 6> stages{};    // by Stage
    PipelineKey key{};                  // program/program_hi: the program's content hash
};
// The journal: a header (with the DynamicCaps' bits the keys were made under), then records each with its checksum.
std::string encode_journal_header(uint32_t caps);
std::string encode_record(const KeyRecord& r);
struct JournalRead {
    bool header_ok = false;   // false: a missing, foreign or older file, or other caps (start again)
    size_t good = 0;          // bytes up to the end of the last good record
    size_t dropped = 0;       // records after it (damaged, or cut short)
};
JournalRead decode_journal(std::span<const uint8_t> file, uint32_t caps, std::vector<KeyRecord>& out);
Hash128 program_hash(const KeyRecord& r);  // from the stages, as ProgramTemplate::content

bool read_file(const std::filesystem::path& path, std::vector<uint8_t>& out);

// ---- the pipeline manifest (pipeline_prebuild.cpp; no Vulkan, for the tests) ------------------------------------

// The states the game draws with, by program: shader keys (nx::gpu::ShaderKey, the game's code blocks' hashes) and
// NVN state. A text file, one line each:
//   toad-pipelines 1                         the first line
//   # ...                                    a comment
//   p <vertex> <tess control> <tess eval> <geometry> <fragment>     a program: 32 hex digits a stage, - for none
//   s <name>=<value> ...                     a state: PipelineDesc's members that aren't 0 (hex)
//   d <program> <state>                      a draw: indices of the p and s lines, in the order first drawn
// Programs no d line names are known to exist (the game's shader archives pair their stages) but not drawn yet.
struct Manifest {
    using Program = std::array<nx::gpu::ShaderKey, 5>;  // by Stage, vertex to fragment; all zero: none
    std::vector<Program> programs;
    std::vector<PipelineDesc> states;
    std::vector<std::pair<uint32_t, uint32_t>> draws;  // (program, state)
    bool empty() const { return programs.empty(); }
};
bool parse_manifest(std::string_view text, Manifest& out, std::string& error);
std::string encode_manifest(const Manifest& m);
// The same with a last line that proves it whole (a machine's own file: its states go to the driver unseen by anyone).
std::string encode_drawn(const Manifest& m);
bool parse_drawn(std::string_view text, Manifest& out);
// Adds what `more` has that `into` hasn't (programs, states and draws; the order kept, `more`'s new ones after).
void merge_manifest(Manifest& into, const Manifest& more);
// The manifest built into the program (runtime/render/data/pipelines.manifest; empty if there was none).
std::string_view builtin_manifest();

// ---- the worker queue (pipeline_async.cpp; no Vulkan, for the tests) --------------------------------------------

// Jobs on worker threads: `now` ones (a draw is waiting or skipped) before `later` ones (prewarming). Any thread may
// push. stop() lets running jobs finish, drops the queued ones and joins the threads.
class CompileQueue {
public:
    enum class Priority : uint8_t { now, later };
    explicit CompileQueue(unsigned threads);
    ~CompileQueue();
    CompileQueue(const CompileQueue&) = delete;
    CompileQueue& operator=(const CompileQueue&) = delete;

    // False if the queue stopped or could not allocate storage for this job.
    template <class Job>
    bool push(Job&& job, Priority priority) {
        try {
            return enqueue(std::function<void()>(std::forward<Job>(job)), priority);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    void wait_idle();                                          // nothing queued and nothing running
    void stop();
    unsigned threads() const { return unsigned(threads_.size()); }
    uint64_t done() const { return done_.load(std::memory_order_relaxed); }
    size_t queued() const;

private:
    bool enqueue(std::function<void()> job, Priority priority);
    void work();
    mutable std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<std::function<void()>> now_, later_;
    unsigned running_ = 0;
    bool stopping_ = false;
    std::atomic<uint64_t> done_{0};
    std::vector<std::thread> threads_;
};

// ---- programs and pipelines -------------------------------------------------------------------------------------

// TextureBinding::flags of a shader made by PipelineStore::in_place(): the texture is an input attachment.
inline constexpr uint32_t kReadInPlace = 1u << 31;

inline constexpr bool is_buffer_texture(uint32_t sampler_type) {
    return (sampler_type & nx::gpu::kSamplerDimMask) == nx::gpu::kSamplerBuffer;
}

inline constexpr VkDescriptorType texture_descriptor_type(const nx::gpu::TextureBinding& binding, bool storage) {
    if (is_buffer_texture(binding.sampler_type))
        return storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    if (storage) return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    return binding.flags & kReadInPlace ? VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

// What a program's draws need from Vulkan: modules and layouts, shared by every program with the same code.
struct ProgramTemplate {
    Hash128 content;
    uint32_t stage_mask = 0;
    std::array<Hash128, 6> stage_hashes{};
    std::array<const nx::gpu::ShaderInfo*, 6> infos{};
    bool valid = false, compute = false;
    bool unsupported_graphics_stores = false;  // a graphics stage writes without the required device feature
    bool compute_writes_buffer = false;        // SSBO or storage texel buffer
    bool discards = false;  // its fragment module, without the alpha test, may leave samples out all the same
    bool alpha_tested = false, own_depth = false;  // what its fragment module lacks (PipelineKey::late_tests: has)
    bool samples_only = false;  // its fragment stage reads textures by their samplers alone
    bool in_place = false;      // its fragment stage is in_place()'s: no shader of the pack's, so not one to be recorded
    uint32_t unwritten_inputs = 0;                 // of the fragment stage
    bool again = false;  // refused for want of memory: worth asking for again later
    std::array<VkShaderModule, 6> modules{};  // the store's (shared with other templates by stage)
    std::array<std::vector<SetBinding>, 4> sets;
    std::array<SetKind, 4> set_kinds{};
    std::array<std::vector<UniformReach>, 6> reach;  // by stage: how far it reads into its uniform buffers
    // The store's too: programs whose sets hold the same share them, so that going from one to the next leaves bound
    // what both read.
    std::array<VkDescriptorSetLayout, 4> set_layouts{};
    VkPipelineLayout layout = VK_NULL_HANDLE;
};

class PipelineStore {
public:
    struct GraphicsEntry {
        PipelineKey key{};
        const ProgramTemplate* program = nullptr;
        std::atomic<int> state{0};                  // 0 not claimed, 1 building, 2 done
        VkPipeline pipeline = VK_NULL_HANDLE;       // when done (null: failed); main thread after
        std::atomic<VkPipeline> optimized{VK_NULL_HANDLE};  // an optimized link waiting to replace it
        bool linked = false;                        // a fast link (an optimized one is to come)
        bool queued = false;                        // a `now` job was pushed for this attempt (main thread)
        bool optimize_queued = false;               // its optimized link was asked for (main thread)
        bool no_memory = false;                     // when done: failed only for want of memory
        bool retrying = false;                      // being built again: no draw waits for it (main thread)
        unsigned retries = 0;                       // (main thread)
        uint64_t retry_frame = 0;                   // (main thread)
    };

    // force_library: -1 as the device and options say, 0 never, 1 always (a test's own device that enabled it).
    PipelineStore(qilin::host::Gpu& gpu, const PipelineOptions& options, int force_library = -1);
    ~PipelineStore();  // shutdown() if not yet
    PipelineStore(const PipelineStore&) = delete;
    PipelineStore& operator=(const PipelineStore&) = delete;

    VkPipelineCache cache() const { return cache_; }
    const PipelineOptions& options() const { return options_; }
    bool library() const { return library_; }
    const DynamicCaps& caps() const { return caps_; }

    // A program's objects for these stages (made once per content; null stages give an invalid one). Any thread.
    const ProgramTemplate* program(std::span<const ShaderStage> stages);
    // A fragment shader's variant that reads its one texture as the pass's target `attachment` (read_in_place()), for a
    // program of its own. A null result with retry set means the code is temporarily unavailable.
    struct InPlace {
        nx::gpu::ShaderInfo info;
        InPlaceRead read;
        std::vector<nx::gpu::TextureBinding> textures;
    };
    const InPlace* in_place(const nx::gpu::ShaderInfo& fragment, uint32_t attachment, bool& retry);
    // Whether this pipeline is built; if not, a worker is asked to (main thread).
    bool ready(const ProgramTemplate& t, const PipelineKey& key);
    // The game created a program: the recorded states of its code are queued for building (without a shader pack).
    void announce(std::span<const ShaderStage> stages);

    // The pipeline for a draw (main thread; `key` canonical). VK_NULL_HANDLE: failed, or none to draw with yet
    // (`waiting`). `retired`: a pipeline this call replaced (an optimized link), to be destroyed once the GPU is done
    // with it. `must`: built (or waited for) whatever MissingPipeline says, for a draw that won't come again.
    VkPipeline graphics(const ProgramTemplate& t, const PipelineKey& key, bool& waiting, VkPipeline& retired,
                        bool must = false, GraphicsEntry** known = nullptr);
    // (known: where the caller keeps what the key was found as, null until it is; asked with it, nothing is looked up)
    // A draw soon to come wants this pipeline: a worker builds it unless it's built or being built (main thread).
    void expect(const ProgramTemplate& t, const PipelineKey& key);
    // Called (main thread) each time a draw finds its pipeline missing, before the draw waits for it.
    void on_missing(std::function<void()> f) { on_missing_ = std::move(f); }
    // `draw`: for a dispatch (the draw thread), which counts as a wait when it isn't built yet.
    VkPipeline compute(const ProgramTemplate& t, bool draw = false);

    // Once a frame (main thread): the shader pack's prebuild when it is set, the periodic save.
    void tick();
    void check_device() const;  // renderer thread: reports a loss observed by a compiler
    // A frame was presented (main thread): the frame counts.
    void end_frame();
    // Waits for every queued build and the prebuild (tests, benchmarks).
    void wait_idle();
    // Stops the workers, saves, destroys everything (main thread, the GPU idle).
    void shutdown(bool save = true);  // `save` false: the device is gone, and its driver isn't asked for the cache
    // Writes the cache and the new records now (the saver's work; tests and benchmarks).
    bool save_now();
    // From here on nothing is saved, and shutdown() deletes the cache and the recorded states of this device.
    void forget_files() { forget_.store(true); }
    // The start's own states aren't all built yet (any thread).
    bool in_boot() const { return boot_.load(std::memory_order_acquire); }
    // Tests: the nth layout (descriptor set or pipeline layout) or graphics pipeline made from now, counted from 1,
    // fails as if the driver were out of memory, on whichever thread makes it.
    void fail_layout(int nth) { fail_at_.store(nth, std::memory_order_relaxed); }

    PipelineStats stats() const;
    PipelinePrebuild prebuild_progress() const;  // any thread
    // The Vulkan objects held now (TOAD_VK_MEMSTATS). Main thread (it swaps in optimized pipelines).
    struct ObjectCounts {
        size_t modules = 0, layouts = 0, graphics = 0, compute = 0, libraries = 0, queued = 0;
    };
    ObjectCounts object_counts() const;
    void count_dynamic(uint64_t recorded, uint64_t skipped) {
        dynamic_recorded_ += recorded, dynamic_skipped_ += skipped;
    }
    // Index a shader pack's programs, and build everything known ahead (pipeline_prebuild.cpp). Main thread (tick).
    void use_pack(const nx::gpu::ShaderPack* pack);
    // Building ahead from this manifest instead of the built-in one (tests; before use_pack).
    void use_manifest(Manifest m) { manifest_override_ = std::move(m), manifest_overridden_ = true; }
    // Building ahead on this thread from these stages (the game's key of each) instead of a pack's (a benchmark).
    using KeyedStage = std::pair<nx::gpu::ShaderKey, const nx::gpu::ShaderInfo*>;
    void prebuild_now(std::span<const KeyedStage> stages);

    // The pipeline manifest of this run (PipelineOptions::manifest_out): a draw's state (main thread).
    bool recording() const { return recording_; }
    void note_draw(const ProgramTemplate& t, const PipelineDesc& desc);
    // A state's first draw of the session (main thread; `key` canonical): kept for drawn.manifest if nothing built it ahead.
    void note_drawn(const ProgramTemplate& t, const PipelineDesc& desc, const PipelineKey& key);
    // This run's manifest, merged into the file's (at shutdown; tests).
    bool write_manifest();

private:
    struct ComputeEntry {
        enum class State { idle, building, done };
        State state = State::idle;  // all fields guarded by mutex_
        VkPipeline pipeline = VK_NULL_HANDLE;
        bool no_memory = false;    // when done: failed only for want of memory
        unsigned retries = 0;      // (main thread)
        uint64_t retry_frame = 0;  // (main thread)
    };
    // A pipeline that failed for want of memory (another program's for a moment, say) is made again, a few times and
    // seconds apart: what it draws came back only at the next start (main thread; the entry done, without a pipeline).
    template <class Entry>
    bool due_again(Entry& e) {
        if (!e.no_memory || e.retries >= kRetries) return false;
        if (!e.retry_frame) e.retry_frame = frames_ + kRetryFrames;
        if (frames_ < e.retry_frame) return false;
        e.retry_frame = 0;
        ++e.retries;
        return true;
    }
    static constexpr unsigned kRetries = 5;
    static constexpr uint64_t kRetryFrames = 180;
    struct KeyBytesHash {
        size_t operator()(const PipelineKey& k) const { return size_t(hash64(&k, sizeof k)); }
    };
    struct KeyBytesEqual {
        bool operator()(const PipelineKey& a, const PipelineKey& b) const;
    };

    // pipeline_cache.cpp
    void open_files();
    void record(const ProgramTemplate& t, const PipelineKey* key);
    void saver();
    bool write_files(bool final_save);

    // pipeline_async.cpp
    // The stage's module, made valid for this device (spirv_patch.hpp); for a vertex shader, the variant with the
    // `uint_inputs` / `sint_inputs` locations integers (PipelineKey::vs_uint_inputs); for a fragment shader, the one whose
    // `unwritten_inputs` hold what the console gives an attribute the stage before didn't write.
    VkShaderModule module(const nx::gpu::ShaderInfo& info, const Hash128& hash, uint32_t uint_inputs = 0,
                          uint32_t sint_inputs = 0, uint32_t float_inputs = 0, uint32_t unwritten_inputs = 0,
                          bool late_tests = false, uint8_t* taken = nullptr);
    // How far the stage reads into its uniform buffers: found once per stage, which many programs share.
    std::vector<UniformReach> reach(const nx::gpu::ShaderInfo& info, const Hash128& stage_hash);
    // The vertex module a key's pipeline uses (the program's own, or its integer-input variant).
    VkShaderModule vertex_module(const ProgramTemplate& t, const PipelineKey& key);
    bool make_module(const nx::gpu::ShaderInfo& info, uint32_t uint_inputs, uint32_t sint_inputs, uint32_t float_inputs,
                     uint32_t unwritten_inputs, bool late_tests, VkShaderModule& m, uint8_t& taken);
    struct ProgramIdentity {
        Hash128 content;
        uint32_t stage_mask;
        std::array<Hash128, 6> stages;
        bool retry = false;
    };
    static ProgramIdentity identify(const std::array<const nx::gpu::ShaderInfo*, 6>& infos);
    // `passing`: made for the caller alone, its modules too (which the caller destroys), and null if the program is known.
    const ProgramTemplate* program_from(const std::array<const nx::gpu::ShaderInfo*, 6>& infos,
                                        std::unique_ptr<ProgramTemplate>* passing = nullptr);
    const ProgramTemplate* program_from(const std::array<const nx::gpu::ShaderInfo*, 6>& infos,
                                        const ProgramIdentity& identity, std::unique_ptr<ProgramTemplate>* passing = nullptr);
    GraphicsEntry* entry(const ProgramTemplate& t, const PipelineKey& key, bool& created);
    bool claim_and_build(GraphicsEntry& e);
    void build(GraphicsEntry& e);
    VkResult report_creation(VkResult result, const char* call);
    VkPipeline build_plain(const ProgramTemplate& t, const PipelineKey& key);
    VkPipeline build_linked(const ProgramTemplate& t, const PipelineKey& key);
    VkPipeline library_part(int part, const ProgramTemplate& t, const PipelineKey& key);
    VkPipeline make_part(int part, const ProgramTemplate& t, const PipelineKey& key, VkShaderModule vertex, VkShaderModule fragment);
    VkShaderModule fragment_module(const ProgramTemplate& t, const PipelineKey& key);
    using LibraryIdBuffer = std::array<char, sizeof(PipelineKey) + 1>;
    static std::string_view library_id(LibraryIdBuffer& bytes, int part, const ProgramTemplate& t, const PipelineKey& key);
    bool shader_parts_built(const ProgramTemplate& t, const PipelineKey& key);
    bool fragment_part_needed(const ProgramTemplate& t, const PipelineKey& key);
    // The built pipeline of the program nearest `key` (not `self`'s: that one is the draw's own, finished meanwhile).
    VkPipeline closest(const ProgramTemplate& t, const PipelineKey& key, const GraphicsEntry* self);
    bool queue_build(GraphicsEntry& e);
    void optimize_later(GraphicsEntry& e);
    std::vector<KeyRecord> take_recorded(Hash128 content);
    // A program the game just created (announce) that this machine recorded states of: those built at once.
    void build_for_load(const ProgramTemplate& t);
    // The game is loading (main thread): the build at start, or a program created lately or still being built for.
    bool loading() const;
    void dynamic_lists();
    bool injected_failure();  // fail_layout()

    // pipeline_prebuild.cpp
    void prebuild(const nx::gpu::ShaderPack* pack);
    // `pack`: where the stages are from, if their code is still to be read.
    void prebuild_stages(std::span<const KeyedStage> stages, const nx::gpu::ShaderPack* pack = nullptr);
    std::atomic<unsigned> prebuild_threads_used_{0};  // (the prebuild thread's; stats() reads it any time)
    bool drawable(const ProgramTemplate& t) const;  // as the draws take it (draw.cpp): else not built ahead
    // The state a program is likeliest drawn in: the one drawn most by the manifest's programs whose fragment stage
    // writes the same targets and whose vertex stage reads the same inputs (else the same targets; else the one drawn
    // most). Set by the prebuild (under mutex_).
    static uint64_t shape(const ProgramTemplate& t, bool with_inputs);
    bool likeliest(const ProgramTemplate& t, PipelineDesc& out) const;  // under mutex_
    // The program's shaders built as library parts for its likeliest state: any other of its states is then a link.
    bool build_parts(const ProgramTemplate& t);
    // The programs no recorded run drew and the game has made (`made`), one after the other, with a rest between them (its own thread; `quietly`): compiled
    // for the driver's cache alone. Kept, their parts and modules would take some 700 MB; from the cache they come in about
    // a millisecond at the first draw.
    void build_quietly(const std::unordered_set<Hash128, Hash128Hasher>& made);
    bool warm(const std::array<const nx::gpu::ShaderInfo*, 6>& infos, const ProgramIdentity& identity);
    PipelineKey key_for(const ProgramTemplate& t, const PipelineDesc& d) const;
    std::unordered_map<uint64_t, PipelineDesc> likeliest_[2];
    PipelineDesc likeliest_any_;
    bool have_likeliest_ = false;

    qilin::host::Gpu& gpu_;
    PipelineOptions options_;
    bool library_ = false;
    DynamicCaps caps_;
    // A dynamic-state list for each library part and a unique list for whole pipelines.
    std::array<std::vector<VkDynamicState>, 4> dynamic_;
    std::vector<VkDynamicState> whole_dynamic_;
    VkPipelineCache cache_ = VK_NULL_HANDLE;
    std::unique_ptr<CompileQueue> queue_;
    std::atomic<bool> shut_{false};
    std::atomic<int> fail_at_{0};  // fail_layout()
    std::atomic<const char*> device_lost_{nullptr};

    // Objects, under mutex_ (built outside it; a lost race destroys its own copy).
    mutable std::mutex mutex_;
    std::condition_variable built_;  // a graphics or compute entry finished (under mutex_)
    std::unordered_map<Hash128, std::vector<UniformReach>, Hash128Hasher> reaches_;  // by stage hash
    struct CachedModule {
        VkShaderModule handle;
        uint8_t taken;  // alpha test, own depth, discards, samples only
    };
    std::unordered_map<Hash128, CachedModule, Hash128Hasher> modules_;  // by stage hash (variants: module())
    std::map<std::pair<const nx::gpu::ShaderInfo*, uint32_t>, std::unique_ptr<InPlace>> in_place_;  // (main thread)
    std::unordered_map<Hash128, std::unique_ptr<ProgramTemplate>, Hash128Hasher> templates_;
    std::unordered_map<PipelineKey, std::unique_ptr<GraphicsEntry>, KeyBytesHash, KeyBytesEqual> graphics_;
    std::unordered_map<Hash128, std::vector<GraphicsEntry*>, Hash128Hasher> by_program_;  // graphics_ by program
    std::unordered_map<Hash128, std::unique_ptr<ComputeEntry>, Hash128Hasher> compute_;
    struct LibraryIdHash {
        using is_transparent = void;
        size_t operator()(std::string_view id) const noexcept { return std::hash<std::string_view>{}(id); }
    };
    std::unordered_map<std::string, VkPipeline, LibraryIdHash, std::equal_to<>> libraries_;
    // Views into the compiling calls' storage, removed before each call returns.
    std::unordered_set<std::string_view> making_;
    std::vector<std::pair<std::vector<SetBinding>, VkDescriptorSetLayout>> set_layouts_;  // (a few dozen)
    std::vector<std::pair<std::array<VkDescriptorSetLayout, 4>, VkPipelineLayout>> layouts_;
    VkResult layouts_for(ProgramTemplate& t);  // (locks)
    // The main thread's view of graphics_ (no lock).
    std::unordered_map<PipelineKey, GraphicsEntry*, KeyBytesHash, KeyBytesEqual> hot_;
    std::function<void()> on_missing_;
    uint64_t expected_ = 0;  // builds expect() asked for

    // The record, under mutex_: the states of the journal by program (to prewarm) and the ones known; new records.
    std::unordered_map<Hash128, std::vector<KeyRecord>, Hash128Hasher> recorded_;
    std::unordered_set<PipelineKey, KeyBytesHash, KeyBytesEqual> known_;
    std::unordered_set<Hash128, Hash128Hasher> known_compute_;
    std::string journal_new_;
    std::string journal_base_;  // the saver's complete journal before the next batch
    bool journal_rewrite_ = false;  // a new or damaged journal needs to be written even without a new batch
    std::filesystem::path cache_path_, journal_path_;
    DeviceIds ids_;
    std::atomic<bool> cache_dirty_{false};
    std::atomic<bool> forget_{false};

    // The saver: a thread that writes the files when tick() asks, at most every kSaveSeconds.
    std::thread saver_;
    std::mutex save_mutex_;            // one write at a time
    std::condition_variable save_wake_;
    bool save_asked_ = false, save_stop_ = false;  // under mutex_
    std::chrono::steady_clock::time_point last_save_ask_{};
    qilin::host::SaveFailures save_failures_;

    // The shader pack (use_pack), indexed on the prebuild thread: by stage hash and by the game's shader key.
    bool pack_started_ = false;
    std::unordered_map<Hash128, const nx::gpu::ShaderInfo*, Hash128Hasher> pack_index_;  // under mutex_
    std::unordered_map<const nx::gpu::ShaderInfo*, nx::gpu::ShaderKey> pack_keys_;       // under mutex_
    Manifest manifest_override_;
    bool manifest_overridden_ = false;

    // Building ahead (pipeline_prebuild.cpp): its thread, which runs its own workers; the progress.
    std::thread prebuild_;
    std::atomic<uint64_t> prebuild_total_{0}, prebuild_done_{0}, prebuild_ns_{0};
    std::atomic<bool> prebuilding_{false};
    std::atomic<bool> prebuild_ended_{false};  // prebuild_ has nothing left to do
    std::atomic<bool> boot_{false};  // the start's own states (compute, the manifest's, the record's) not all built
    std::atomic<int64_t> load_pending_{0};  // build_for_load jobs not done
    uint64_t last_created_frame_ = 0;       // main thread: the last program created with new stages
    bool created_any_ = false;
    std::unordered_set<Hash128, Hash128Hasher> seen_programs_;  // main thread: programs' content
    std::atomic<uint64_t> programs_created_{0}, programs_new_{0}, built_at_load_{0};
    uint64_t manifest_states_ = 0, manifest_resolved_ = 0, unseen_built_ = 0;  // set before prebuilding_ goes false

    // The manifest being recorded (main thread): each (program, state) once, in the order drawn.
    bool recording_ = false;
    struct Noted {
        std::array<const nx::gpu::ShaderInfo*, 6> infos{};
        PipelineDesc desc;
    };
    std::vector<Noted> noted_;
    // PipelineOptions::quietly: the manifest's programs nobody drew (under mutex_, until quiet_ takes them).
    std::vector<std::array<const nx::gpu::ShaderInfo*, 6>> undrawn_;
    std::thread quiet_;
    bool quiet_started_ = false;               // (main thread)
    std::atomic<bool> hold_quiet_{false};      // the game loads
    std::atomic<uint64_t> parts_ahead_{0};     // programs whose shaders were built that way or as a course loaded
    bool course_ = false;                      // main thread: the programs being made are a course's, not the boot's
    unsigned course_asked_ = 0;
    static constexpr uint64_t kCourseFrames = 120;  // without a new program before a course's first
    static constexpr unsigned kMostOfCourse = 256;
    // drawn.manifest (under mutex_, but its first two: main thread).
    bool keep_drawn_ = false;
    std::unordered_set<PipelineKey, KeyBytesHash, KeyBytesEqual> drawn_seen_;
    std::vector<std::pair<PipelineKey, Noted>> drawn_new_;  // not looked at by the saver yet
    std::unordered_set<PipelineKey, KeyBytesHash, KeyBytesEqual> manifest_keys_;  // built ahead from a manifest
    bool manifest_known_ = false;  // manifest_keys_ and pack_keys_ are complete
    Manifest drawn_;
    std::filesystem::path drawn_path_;
    static constexpr size_t kMostDrawn = 4096;
    bool take_drawn();            // drawn_new_ into drawn_: whether that changed it
    bool drawn_dirty_ = false;    // (the saver's, under save_mutex_)
    std::unordered_map<Hash128, bool, Hash128Hasher> noted_seen_;

    // Counts (any thread).
    struct Counter {
        std::atomic<uint64_t> n{0}, ns{0};
        void add(uint64_t ns_) {
            n.fetch_add(1, std::memory_order_relaxed);
            ns.fetch_add(ns_, std::memory_order_relaxed);
        }
        double ms() const { return double(ns.load(std::memory_order_relaxed)) / 1e6; }
    };
    Counter graphics_built_, compute_built_, libraries_built_, links_, optimized_, waited_, modules_prewarmed_,
        pack_indexed_, inline_links_, gameplay_waited_;
    std::atomic<uint64_t> failed_{0}, skipped_{0}, substituted_{0}, prewarmed_{0}, recorded_count_{0}, slowest_ns_{0};
    uint64_t record_loaded_ = 0, record_dropped_ = 0, cache_loaded_bytes_ = 0;
    uint64_t cache_on_disk_ = 0;  // the checksum of what the cache file holds (0: not known); the saves' (save_mutex_)
    std::atomic<uint64_t> cache_saved_bytes_{0}, saves_{0}, save_ns_{0};
    double cache_load_ms_ = 0;
    bool cache_rejected_ = false;
    uint64_t dynamic_recorded_ = 0, dynamic_skipped_ = 0;
    // Frames (main thread, end_frame()): presented, with a wait, with a draw skipped or stood in for; the longest.
    uint64_t frames_ = 0, waited_frames_ = 0, incomplete_frames_ = 0;
    uint64_t last_waited_ = 0, last_incomplete_ = 0, last_stall_ns_ = 0;
    double worst_frame_ms_ = 0, worst_stall_ms_ = 0;
    uint64_t gameplay_waited_frames_ = 0, last_gameplay_waited_ = 0, last_gameplay_ns_ = 0;
    double worst_gameplay_stall_ms_ = 0, worst_gameplay_frame_ms_ = 0;
    uint64_t worst_gameplay_frame_ = 0;
    bool last_frame_loading_ = true;
    std::chrono::steady_clock::time_point last_frame_{};
};

// The attached renderer's store, for pipeline_stats(), pipeline_prebuild() and wait_pipelines().
void attach_store(PipelineStore* store);

// The options the next attach takes (set_pipeline_options, then the environment).
PipelineOptions effective_pipeline_options();
// The shader pack use_shader_pack was given.
const nx::gpu::ShaderPack* shader_pack();

// What a program's draws in one state come to: the pipeline and the dynamic state its key holds. Kept with the program
// (Program::drawn), found again by the state's hash (Replayer::state_sum_): a game goes round the same few states of
// each program every frame, and working the key out and looking it up cost more than the rest of the draw.
struct DrawKeyResult {
    DrawStateCache::Key cache_key{0, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, false, false};
    uint8_t insertion_index = 0;  // order of insertion among live entries, for diagnosis
    uint32_t color_writes = 0;  // the pipeline's effective color attachment masks
    uint64_t id = 0;  // of its own (DynamicStates::apply)
    KeyResult made;
    PipelineKey key;       // canonical
    DynamicValues values;  // from color_count on the key's and the strides; before that the last draw's
    PipelineStore::GraphicsEntry* entry = nullptr;
};

}  // namespace nx::render::detail
