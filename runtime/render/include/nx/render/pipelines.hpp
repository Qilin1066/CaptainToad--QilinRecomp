#pragma once
// The renderer's pipelines (runtime/render/src/pipeline_store.hpp): built before the game needs them (the pipeline
// manifest's states and this machine's record at start; with `unseen`, every program the manifest names), a disk
// pipeline cache, compiles on worker threads, state set per draw where the device can, and draws that are never
// skipped and never wait for a compile in play; and the cost of all of it.
//
// Settings are read when the renderer attaches (set_pipeline_options before attach); the environment overrides them:
// TOAD_PIPELINES=closest|skip|wait, TOAD_PIPELINE_CACHE=0, TOAD_PIPELINE_LIBRARY=0, TOAD_PIPELINE_DYNAMIC=0,
// TOAD_PIPELINE_PREWARM=0, TOAD_PIPELINE_MANIFEST=0|<file>, TOAD_PIPELINE_MANIFEST_OUT=<file>, TOAD_PIPELINE_UNSEEN=1,
// TOAD_PIPELINE_THREADS=n, TOAD_PIPELINE_PREBUILD_THREADS=n, TOAD_PIPELINE_MODULES=1 and TOAD_PIPELINE_PROGRESS=0.
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>

namespace nx::gpu {
class ShaderPack;
}

namespace nx::render {

// What a draw does when its pipeline is not built yet. In all three, a device with the graphics pipeline library links
// it at once if the program's shader stages are built (no compile).
enum class MissingPipeline : uint8_t {
    closest,  // while the game loads (the build at start; a program created in the last `load_frames` frames, or
              // being built for): it waits, behind the loading screen. In play: one built for the same program and
              // targets that differs only in blend state stands in while a worker builds it, else it waits (and the
              // state is recorded, built ahead next time). Never skipped
    skip,     // a worker builds it first; the draw is skipped until it's ready (usually a frame or two): no stutter
    wait,     // build it now (or wait for the worker building it): every draw is drawn, a first use may stutter
};

struct PipelineOptions {
    MissingPipeline missing = MissingPipeline::closest;
    bool disk_cache = true;         // the VkPipelineCache and the record of states, in `folder`
    std::string folder;             // empty: <data folder>/pipelines
    bool pipeline_library = true;   // VK_EXT_graphics_pipeline_library where the device has it
    bool optimize_linked = true;    // with it: a pipeline built whole replaces the fast-linked one later
    bool dynamic_state = true;      // the device's optional dynamic states (fewer pipelines; pipeline_key.hpp)
    bool prewarm = true;            // build ahead at start: the manifest's states and the recorded ones
    bool manifest = true;           // the built-in pipeline manifest (with prewarm)
    std::string manifest_file;      // another manifest to build ahead from instead (empty: the built-in one)
    bool unseen = false;            // with it: every program the manifest names but no replay drew, in its likeliest
                                    // state, at start (else a state no replay drew is built at its first draw)
    bool undrawn = true;            // those of them a course creates as it loads: their shaders built then (needs the pipeline
                                    // library: a state is then only linked at its first draw)
    bool quietly = true;            // those of them the game made as it booted: compiled into the driver's cache in play, on
                                    // one thread that keeps out of the way (needs the library too; not on phones)
    uint32_t load_frames = 60;      // frames after the game last created a program that are still its load
    bool prewarm_modules = false;   // a shader module for every program of the shader pack, in the background
    bool progress_bar = true;       // a bar along the bottom of the picture while building ahead
    std::string manifest_out;       // record this run's states into this manifest file (merged with what's in it)
    uint32_t threads = 0;           // compile threads for draws; 0: half the cores, 1..6
    uint32_t prebuild_threads = 0;  // threads building ahead at start; 0: all cores but one
};
// Before attach (the next attach takes them).
void set_pipeline_options(const PipelineOptions& options);
PipelineOptions pipeline_options();

struct PipelineFileInfo {
    enum class Kind { unknown, driver_cache, journal };
    enum class Status { valid, unreadable, old_version, damaged };
    Kind kind = Kind::unknown;
    Status status = Status::unreadable;
    uint32_t version = 0, vendor = 0, device = 0, driver_version = 0, dynamic_caps = 0;
    uint64_t stored_bytes = 0, payload_bytes = 0, valid_records = 0, rejected_records = 0, valid_bytes = 0;
};
// Inspect the wrapper or journal without handing any file contents to a Vulkan driver.
PipelineFileInfo inspect_pipeline_file(const std::filesystem::path& path);

struct PipelineManifestInfo {
    size_t programs = 0, states = 0, draws = 0;
    size_t duplicate_programs = 0, duplicate_states = 0, duplicate_draws = 0;
    size_t undrawn_programs = 0, unused_states = 0;
    size_t shader_references = 0, missing_shaders = 0, mismatched_stages = 0, unreadable_shaders = 0, incomplete_programs = 0;
};
std::expected<PipelineManifestInfo, std::string> inspect_pipeline_manifest(
    const std::filesystem::path& path, const nx::gpu::ShaderPack* pack = nullptr);
std::expected<PipelineManifestInfo, std::string> combine_pipeline_manifests(
    std::span<const std::filesystem::path> sources, const std::filesystem::path& destination);

// The game's shader pack (it must outlive detach): the manifest's and recorded states are built from it at start,
// before the game creates their programs; prewarm_modules makes the shader modules of all its programs. Any thread.
void use_shader_pack(const nx::gpu::ShaderPack* pack);

struct PipelineStats {
    // Built (on any thread), and the time spent building, in milliseconds.
    uint64_t graphics = 0, compute = 0, failed = 0;
    double graphics_ms = 0, compute_ms = 0, slowest_ms = 0;
    // VK_EXT_graphics_pipeline_library: stage libraries, fast links, optimized pipelines swapped in.
    uint64_t libraries = 0, links = 0, optimized = 0;
    double libraries_ms = 0, links_ms = 0, optimized_ms = 0;
    // Draws that found their pipeline missing: waited for it (and how long), were skipped, or drew with the closest
    // one built; and the links made at once for them (library: no compile).
    uint64_t waited = 0, skipped = 0, substituted = 0, inline_links = 0;
    double waited_ms = 0, inline_links_ms = 0;
    // Frames presented, those with a draw that waited, those with a draw skipped or stood in for; the longest
    // (present to present, after the first), and the most time one frame's draws spent getting pipelines (waits and
    // links made at once).
    uint64_t frames = 0, waited_frames = 0, incomplete_frames = 0;
    double worst_frame_ms = 0, worst_stall_ms = 0;
    // The same in play (not while the game loads): waits, frames with one, the most a frame waited; the longest frame.
    uint64_t gameplay_waits = 0, gameplay_waited_frames = 0;
    uint64_t looked_ahead = 0;  // built for draws further on in the same commands, when one was found missing
    double gameplay_waits_ms = 0, worst_gameplay_stall_ms = 0, worst_gameplay_frame_ms = 0;
    uint64_t worst_gameplay_frame = 0;  // (which one it was)
    // Programs the game created (the game makes all of its programs as it boots, many of them more than once), those
    // with stages not seen before, and this machine's recorded states of them built as they were created.
    uint64_t programs_created = 0, programs_new = 0, built_at_load = 0;
    // Building ahead: jobs and time (to the end of the last); the manifest's states, those whose programs the shader
    // pack has; the programs built in their likeliest state.
    uint64_t prebuild_jobs = 0, prebuild_done = 0, manifest_states = 0, manifest_resolved = 0, unseen_built = 0;
    uint64_t undrawn_built = 0;  // programs no recorded run drew, their shaders made ready in play or as a course loaded
    double prebuild_ms = 0;
    uint32_t prebuild_threads = 0;
    // Built ahead of use from the record, and the record itself.
    uint64_t prewarmed = 0, recorded = 0, record_loaded = 0, record_dropped = 0;
    // The disk cache: loaded at start, saved since.
    uint64_t cache_loaded_bytes = 0, cache_saved_bytes = 0, saves = 0;
    double cache_load_ms = 0, cache_save_ms = 0;  // the last load / save
    bool cache_rejected = false;                  // a file there that was another device's, or damaged
    // Shader modules made ahead (prewarm_modules) and the time; the shader pack's programs indexed.
    uint64_t modules_prewarmed = 0, pack_indexed = 0;
    double modules_ms = 0, pack_index_ms = 0;
    // Dynamic state: commands recorded, and those left out because the value was already set.
    uint64_t dynamic_recorded = 0, dynamic_skipped = 0;
    bool library = false;      // VK_EXT_graphics_pipeline_library in use
    uint32_t dynamic_caps = 0; // the device's dynamic states in use (DynamicCaps::bits)
    uint32_t threads = 0;
};
// The attached renderer's counts (zero when detached). Main thread.
PipelineStats pipeline_stats();
// Waits until no pipeline is queued or building, the prebuild included (tests and benchmarks). Main thread.
void wait_pipelines();
// Writes the attached store's pipelines.keys and driver cache now, as detach() does (an end of the process that
// doesn't come through the window's close: the game's own svcExitProcess). Nothing when detached. Any thread.
void save_pipelines();

// Building ahead at start: done of total jobs, while running. Any thread.
struct PipelinePrebuild {
    uint64_t done = 0, total = 0;
    bool running = false;
};
PipelinePrebuild pipeline_prebuild();

}  // namespace nx::render
