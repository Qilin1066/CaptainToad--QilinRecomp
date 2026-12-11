#pragma once
// The renderer's pipelines (runtime/render/src/pipeline_store.hpp): a disk pipeline cache, a record of every pipeline
// state the game used (built again in the background at the next start), compiles on worker threads, and the cost
// of all of it.
//
// Settings are read when the renderer attaches (set_pipeline_options before attach); TOAD_PIPELINES=wait|skip,
// TOAD_PIPELINE_CACHE=0, TOAD_PIPELINE_LIBRARY=0, TOAD_PIPELINE_THREADS=n and TOAD_PIPELINE_MODULES=1 override them.
#include <cstdint>
#include <string>

namespace nx::gpu {
class ShaderPack;
}

namespace nx::render {

// What a draw does when its pipeline is not built yet.
enum class MissingPipeline : uint8_t {
    wait,  // build it now (or wait for the worker building it): every draw is drawn, a first use may stutter
    skip,  // hand it to a worker and skip the draw until it's ready (usually a frame or two): no stutter
};

struct PipelineOptions {
    MissingPipeline missing = MissingPipeline::wait;
    bool disk_cache = true;         // the VkPipelineCache and the record of states, in `folder`
    std::string folder;             // empty: <data folder>/pipelines
    bool pipeline_library = true;   // VK_EXT_graphics_pipeline_library where the device has it
    bool optimize_linked = true;    // with it: a link-time optimized pipeline replaces the fast-linked one later
    bool prewarm = true;            // the recorded states built in the background at start
    bool prewarm_modules = false;   // a shader module for every program of the shader pack, in the background
    uint32_t threads = 0;           // compile threads; 0: half the cores, 1..6
};
// Before attach (the next attach takes them).
void set_pipeline_options(const PipelineOptions& options);
PipelineOptions pipeline_options();

// The game's shader pack (it must outlive detach): recorded states are built from it at start, before the game
// creates their programs; prewarm_modules makes the shader modules of all its programs. Any thread.
void use_shader_pack(const nx::gpu::ShaderPack* pack);

struct PipelineStats {
    // Built (on any thread), and the time spent building, in milliseconds.
    uint64_t graphics = 0, compute = 0, failed = 0;
    double graphics_ms = 0, compute_ms = 0, slowest_ms = 0;
    // VK_EXT_graphics_pipeline_library: stage libraries, fast links, optimized pipelines swapped in.
    uint64_t libraries = 0, links = 0, optimized = 0;
    double libraries_ms = 0, links_ms = 0, optimized_ms = 0;
    // Draws: that found their pipeline missing and waited for it (and how long), or were skipped.
    uint64_t waited = 0, skipped = 0;
    double waited_ms = 0;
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
    bool library = false;  // VK_EXT_graphics_pipeline_library in use
    uint32_t threads = 0;
};
// The attached renderer's counts (zero when detached). Main thread.
PipelineStats pipeline_stats();
// Waits until no pipeline is queued or building (tests and benchmarks). Main thread.
void wait_pipelines();

}  // namespace nx::render
