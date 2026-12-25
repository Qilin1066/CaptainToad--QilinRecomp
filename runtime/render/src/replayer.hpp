#pragma once
// The renderer's main-thread side (renderer.cpp: frames, images, textures, clears, copies, presents; draw.cpp: draw
// state, bindings, draws and dispatches; pipeline.cpp: programs, pipelines, samplers, texture views).
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

#include "nx/fsr3_config.hpp"
#include "nx/gpu/texture.hpp"
#include "nx/render/render.hpp"
#include "nx/render/present.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"
#include "bounded.hpp"
#include "dynamic_state.hpp"
#include "memory_pool.hpp"
#include "scene_motion.hpp"
#include "texture_data.hpp"
#include "timing.hpp"

namespace nx::render::detail {

class PipelineStore;  // pipeline_store.hpp
struct ProgramTemplate;

template <class T>
T vk(VkStructureType type) {
    T v{};
    v.sType = type;
    return v;
}

template <class... F>
struct Overloaded : F... {
    using F::operator()...;
};

VkSampleCountFlagBits sample_bits(uint32_t samples);
VkFormatFeatureFlags optimal_features(const qilin::host::Gpu& gpu, VkFormat format);
const VkFormatProperties& format_properties(VkPhysicalDevice physical, VkFormat format);

// The masked clear's pipeline (pipeline.cpp): `fs` writing the colour into one attachment, only `mask`'s channels.
VkPipeline clear_pipeline_for(const qilin::host::Gpu& gpu, VkPipelineLayout layout, VkShaderModule vs,
                              VkShaderModule fs, VkFormat format, uint32_t mask, VkSampleCountFlagBits samples,
                              VkPipelineCache cache);

// At most `limit` lines from one place: what the replay can't do yet, without flooding the log.
void note(int& count, int limit, const char* format, ...);

// ---- the inbox: game threads to the main thread -----------------------------------------------------------------

struct CreateWork {
    TextureId id;
    TextureDesc desc;
};
struct DestroyWork {
    TextureId id;
};
struct WrittenWork {
    TextureId id;
};
struct SubmitWork {
    std::vector<std::shared_ptr<const CommandList>> lists;
};
struct PresentWork {
    TextureId id;
    GameTimes game;     // TOAD_GPU_TIMING (timing.hpp)
    uint64_t flip = 0;  // when it is to be shown (present's flip)
    Rect crop{};        // the window's crop (w or h 0: all of it)
};
struct ProgramWork {
    ProgramId id;
    std::vector<ShaderStage> stages;
};
struct DestroyProgramWork {
    ProgramId id;
};
struct TextureEntryWork {
    uint64_t pool;
    uint32_t index;
    TextureId texture;
    TextureView view;
};
struct SamplerEntryWork {
    uint64_t pool;
    uint32_t index;
    SamplerDesc sampler;
};
using Work = std::variant<CreateWork, DestroyWork, WrittenWork, SubmitWork, PresentWork, ProgramWork,
                          DestroyProgramWork, TextureEntryWork, SamplerEntryWork>;

struct Inbox {
    std::mutex mutex;
    std::condition_variable done;
    std::vector<Work> work;
    void enqueue(Work&& item);  // mutex held by the caller
    uint64_t queued = 0;     // work items handed over so far (each item's number is its place in this count)
    uint64_t completed = 0;  // the items up to this one are replayed and done on the GPU
    uint32_t waiting = 0;    // threads in finish()
    bool attached = false;
    std::thread::id main_thread;
    std::atomic<uint64_t> presents{0};  // shown
    uint64_t presents_posted = 0;       // present() calls
    uint64_t presents_replayed = 0;     // of those, replayed (shown or not)
    bool last_present_has_image = false;
    // Device-wide modes and the address resolver (set before draws; read on the main thread).
    std::atomic<uint32_t> window_origin{0}, depth_mode{0};
    uint32_t frames_ahead = kFramesAhead;  // guarded by mutex with the present counters
    std::condition_variable work_ready;  // work queued (pump_wait)
    std::atomic<const uint8_t* (*)(uint64_t)> resolve{nullptr};
    std::atomic<float> anisotropy{1.0f};  // set_anisotropy
    // The game's blocked time since its last present (timing.hpp's GameTimes).
    std::atomic<uint64_t> ahead_ns{0}, sync_ns{0}, syncs{0};
    std::atomic<uint64_t> flipped_ns{0};       // render::flipped
    std::atomic<bool> present_at_flip{false};  // set_present_at_flip
};
Inbox& inbox();
void post(Work w);

// ---- images and textures ----------------------------------------------------------------------------------------

// A Vulkan image with its memory and one view (level 0, layer 0: for attachments and presents), and the views made
// for sampling it.
struct GpuImage {
    VkImage image = VK_NULL_HANDLE;
    Allocation memory;  // the renderer's MemoryPool's
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    VkImageCreateFlags flags = 0;
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t width = 1, height = 1, depth = 1, layers = 1, levels = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    bool presented = false;  // a present copy: its view goes to the view-retired hook when destroyed
    VkDeviceSize bytes = 0;  // its memory (TOAD_VK_MEMSTATS)
    uint32_t heap = 0;       // the memory heap that memory is in
    std::map<uint64_t, VkImageView> views;  // by view_key()
    explicit operator bool() const { return image != VK_NULL_HANDLE; }
};

struct Texture {
    TextureDesc desc;
    HostFormat format;
    GpuImage gpu;
    bool dirty = false;       // guest texels newer than the image's
    bool uploadable = false;  // the image is in the format the guest data is in
    bool image_unsupported = false;
    bool drawn = false;       // the GPU wrote it (target, copy destination, storage image): newer than guest memory
    bool readback_queued = false;
    uint64_t draws = 0;       // TOAD_RENDER_TRACE: draws into it since it was last presented
};

// TOAD_RENDER_STATS=1: what the replay did with the draws, logged at power-of-two presents (since the last log).
enum Stat : uint32_t {
    kDraws, kDrawn, kNoProgram, kInvalidProgram, kUnsupportedStage, kNoVertexStage, kNoTargets, kEmptyViewport,
    kEmptyScissor, kNoPipeline, kPipelineBuilding, kPasses, kClears, kCopies, kDispatches, kUploads, kGuestWritesIgnored, kStatCount
};

// ---- programs and pipelines -------------------------------------------------------------------------------------

struct SetBinding {
    uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    uint32_t count = 1;
    VkShaderStageFlags stages = 0;
};

struct Program {
    std::vector<ShaderStage> stages;  // as given
    bool valid = false;               // every stage found and turned into a module
    bool compute = false;
    uint64_t generation = 0;          // unique per create
    bool made = false;                // the Vulkan objects below exist (made at first use)
    // The store's objects for its code (shared by programs with the same code; the store destroys them).
    const ProgramTemplate* shared = nullptr;
    std::array<VkShaderModule, 6> modules{};
    std::array<VkDescriptorSetLayout, 4> set_layouts{};
    std::array<std::vector<SetBinding>, 4> sets;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    const nx::gpu::ShaderInfo* stage(Stage s) const;
};

// Everything a graphics pipeline is compiled from (dynamic state left out). Compared and hashed as bytes: no padding
// with garbage (value-initialized before filling).
struct PipelineKey {
    uint64_t program = 0, program_hi = 0;  // the program's content hash (pipeline_store.hpp)
    uint32_t color_formats[8]{};
    uint32_t depth_format = 0;
    uint32_t samples = 1;
    uint32_t topology_class = 0;  // VkPrimitiveTopology of the class
    uint32_t polygon_mode = 0;
    uint32_t alpha_to_coverage = 0;
    uint32_t negative_one_to_one = 0;  // clip depth -1..1 by VK_EXT_depth_clip_control
    uint32_t depth_remap = 0;          // or by the shaders' depth remap (without the extension)
    uint32_t logic_op_enable = 0, logic_op = 0;
    struct Blend {
        uint32_t enable = 0, src_rgb = 0, dst_rgb = 0, src_a = 0, dst_a = 0, eq_rgb = 0, eq_a = 0, mask = 0;
    } blend[8]{};
    struct Attrib {
        uint32_t format = 0, binding = 0, offset = 0;  // format 0: unused
    } attribs[32]{};
    uint32_t binding_rates = 0;  // bit per stream: per instance
    uint32_t depth_clamp = 0;    // where the device can (Gpu::depth_clamp)
    // The vertex inputs an integer format feeds (bit per location): the vertex shader's variant declares them uint /
    // int (spirv_patch.hpp). Part of the key with dynamic vertex input too: it picks the shader, not the input state.
    uint32_t vs_uint_inputs = 0, vs_sint_inputs = 0;
    // Of those, the ones an I2F format feeds through an integer format (no SCALED format for it on the device, or a
    // 32-bit one, which Vulkan has none of): converted to float in the shader, not bitcast. (Also the 8-byte tail.)
    uint32_t vs_float_inputs = 0;
};
// A member that leaves padding (whose bytes {} doesn't zero) makes equal keys hash apart, so no record matches a draw.
static_assert(std::has_unique_object_representations_v<PipelineKey>, "PipelineKey: no padding");

// ---- frames -----------------------------------------------------------------------------------------------------

// A slice of the frame's upload memory, host visible.
struct Slice {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    uint8_t* data = nullptr;
    const uint8_t* source = nullptr;  // the guest memory copied (copy_guest's)
};

// A texture or image a draw binds: where, and what it resolved to.
struct TexUse {
    uint32_t set = 0, binding = 0, element = 0, sampler_type = 0, flags = 0;
    bool storage = false, buffer = false;
    TextureId id = 0;
    TextureView view;
    const SamplerDesc* sampler = nullptr;
    VkImageView view_handle = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
};

struct ResourceBinding {
    struct Buffer {
        VkDescriptorBufferInfo info;
        bool operator==(const Buffer& b) const {
            return info.buffer == b.info.buffer && info.offset == b.info.offset && info.range == b.info.range;
        }
    };
    struct Image {
        VkDescriptorImageInfo info;
        bool operator==(const Image& b) const {
            return info.sampler == b.info.sampler && info.imageView == b.info.imageView &&
                   info.imageLayout == b.info.imageLayout;
        }
    };
    uint32_t binding, element;
    VkDescriptorType type;
    std::variant<Buffer, Image, VkBufferView> resource;
    bool operator==(const ResourceBinding&) const = default;
};

struct DescriptorBatch {
    uint64_t program_generation = 0;
    std::array<VkDescriptorSet, 4> sets{};
    std::array<std::vector<ResourceBinding>, 4> bindings;
    bool bound = false;
};

struct Frame {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkPipeline compute_pipeline = VK_NULL_HANDLE;
    bool pending = false;  // submitted, fence not yet seen
    uint64_t ticket = 0;   // the inbox items done once it completes
    // Readback buffers, and those of the slot's last use kept for reuse (making and freeing memory costs the driver
    // far more than the copies; the sizes repeat from frame to frame).
    std::vector<PoolBuffer> staging, staging_spare;
    PoolBuffer camera_motion_probe;
    uint64_t camera_motion_frame = 0;
    std::array<float, 16> camera_motion_transform{};
    float camera_motion_x = 0, camera_motion_y = 0;
    bool camera_motion_has_history = false;
    std::vector<GpuImage> retired;
    std::vector<VkPipeline> retired_pipelines;
    std::vector<Program> retired_programs;
    std::vector<VkSampler> retired_samplers;  // SamplerCache's evicted, while this frame's sets may use them
    // Upload memory for buffers the draws read (chunks kept from frame to frame), and descriptor pools.
    std::vector<PoolBuffer> chunks;
    size_t chunk = 0;
    VkDeviceSize chunk_used = 0;
    UploadTrim chunk_trim;  // chunks a spike made, freed once the slot's uses no longer need them
    std::vector<PoolBuffer> big, big_spare;  // chunks for large data, one each (reused like staging)
    std::vector<VkDescriptorPool> pools;
    size_t pool = 0;
    DescriptorBatch graphics_descriptors, compute_descriptors;
    std::unordered_map<uint64_t, Slice> copied;  // guest range -> its copy this frame
    std::array<uint32_t, 3> support_key{};  // viewport dimensions and alpha test word
    Slice support;                         // the last immutable support buffer in this frame
    struct StorageUniform {
        uint32_t base = 0;
        Slice slice;
    };
    std::array<StorageUniform, 6> storage_uniforms{};
    std::array<Slice, 6> texture_uniforms{};
    // Copies the shaders write (storage buffers, image buffers): back into guest memory once the GPU is done.
    struct WriteBack {
        uint8_t* guest;
        const uint8_t* data;
        uint64_t size;
    };
    std::vector<WriteBack> write_backs;
    // CPU-visible textures the GPU wrote in this frame (TextureDesc::cpu_visible), and their level 0 copied out at
    // its end: into guest memory once the GPU is done, tiled again for a block-linear texture.
    struct Readback {
        TextureId id;
        VkImage image;
    };
    std::vector<Readback> readback;
    struct TargetBack {
        TextureId id;              // written only if the texture is still this one (same memory, same image)
        VkImage image;
        uint8_t* guest;
        uint64_t guest_size;
        const uint8_t* data;       // tightly packed rows
        nx::gpu::Surface surface;  // elements, bytes, block height (block linear)
        uint32_t stride;           // pitch linear: bytes per row in guest memory; 0: block linear
    };
    std::vector<TargetBack> target_backs;
    // Buffer texture views by immutable upload address and format. Destroyed before reusing uploads.
    std::map<std::pair<uintptr_t, VkFormat>, VkBufferView> buffer_views;
};

// Texture descriptions outlive an attachment (detach, attach again): main thread only.
std::unordered_map<TextureId, Texture>& textures();

// The draw state the replay keeps (as the hardware does, across command lists).
struct DrawState {
    ProgramId program = 0;
    struct Buffer {
        const uint8_t* memory = nullptr;
        uint64_t size = 0;
    };
    std::array<std::array<Buffer, 18>, 6> uniforms{};  // c[3 + n] per stage
    std::array<std::array<Buffer, 16>, 6> storage{};
    std::array<std::array<uint64_t, 32>, 6> textures{};  // handles, by binding n (c[2] word 8 + 2n)
    std::array<std::array<uint64_t, 8>, 6> images{};
    uint64_t texture_pool = 0, sampler_pool = 0;
    std::array<Buffer, 16> vertex_buffers{};
    std::vector<VertexAttrib> attribs;
    std::vector<VertexStream> streams;
    std::array<SetBlend, 8> blend{};
    SetColorState color;
    SetChannelMasks masks;
    SetDepthStencil depth_stencil;
    SetPolygon polygon;
    SetMultisample multisample;
    SetBlendColor blend_color;
    SetDepthBias depth_bias;
    SetStencilValues stencil;
    float line_width = 1, point_size = 1;
    SetDepthRange depth_range;
    SetPrimitiveRestart restart;
    bool depth_clamp = false, rasterizer_discard = false;
    float alpha_ref = 0;  // SetAlphaRef (the test itself: color.alpha_func)
};

class Replayer {
public:
    Replayer(qilin::host::Display& display, std::string_view timing);
    ~Replayer();
    void pump();
    void flush();  // the open command buffer submitted
    void wait_all();
    void make_room();
    template <class Make>
    void with_room(const Make& make, const char* what);  // or the process dies
    Screenshot screenshot() const;
    void break_timing_interval() { timing_->break_interval(); }
    bool busy() const;  // GPU work submitted and not yet seen done
    bool has_unsubmitted_work() const { return open_work_ != 0; }
    uint32_t wait_for_work_us(uint32_t max_wait_us, bool waiting) const;

private:
    // Frames (renderer.cpp)
    void begin_frame();
    void bind_pipeline(VkPipelineBindPoint point, VkPipeline pipeline);
    void submit_frame(uint64_t ticket);
    void mark_written(TextureId id, Texture& t);  // a CPU-visible texture to copy back at the frame's end
    void copy_back_targets();
    void reap(Frame& f);
    void reap_finished(bool wait);
    void wait_fence(Frame& f);  // dies once the GPU has stopped (a hang the driver didn't report)

    // Images (renderer.cpp)
    GpuImage make_image(VkFormat format, VkImageAspectFlags aspect, Dim dim, uint32_t width, uint32_t height,
                        uint32_t depth, uint32_t levels, uint32_t samples, bool want_attachment);
    void destroy_image(GpuImage& img);
    void retire(GpuImage& img);
    void barrier(GpuImage& img, VkImageLayout to);
    void zero_image(GpuImage& img);
    Texture* use(TextureId id);  // made and uploaded: outside a pass only
    void upload(Texture& t);

    // Replay (renderer.cpp)
    void run(const Work& w, uint64_t ticket);
    void replay(const Command& c);
    void capture_scene(const SceneCapture& scene);
    void set_scene_depth(TextureId depth);
    void apply_fsr3(const SceneCapture& scene, Texture& color, Texture& depth, bool reset);
    bool generate_fsr3_frame(GpuImage& with_hud);
    void restore_fsr3_target();
    bool init_camera_motion();
    bool init_object_motion();
    void refine_scene_motion(GpuImage& color, VkImageView color_view, bool reset);
    bool record_camera_motion(Texture& depth, const float* reprojection);
    void report_camera_motion(Frame& frame);
    bool begin_pass();
    void end_pass();
    VkRect2D clear_rect() const;
    void clear_color(const ClearColor& c);
    void clear_depth_stencil(const ClearDepthStencil& c);
    void copy(const CopyTexture& c);
    bool present(TextureId id, uint64_t ticket, uint64_t flip, Rect crop = {});
    uint64_t flip_wait_ns_ = 0;  // the last present's wait for its flip (not counted as its work)
    void draw_progress(GpuImage& img);  // the prebuild's bar over a picture (in TRANSFER_DST)

    // Draws (draw.cpp)
    void state(const Command& c);
    void draw(uint32_t topology, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance,
              const uint8_t* indices, uint32_t index_type, int32_t base_vertex);
    const char* draw_body(uint32_t topology, uint32_t count, uint32_t instances, uint32_t first,
                          uint32_t first_instance, const uint8_t* indices, uint32_t index_type, int32_t base_vertex);
    void dispatch(uint32_t x, uint32_t y, uint32_t z);
    void masked_clear(uint32_t index, const float rgba[4], uint32_t mask);
    void clear_texture(const ClearTexture& c);
    VkImageView level_view(GpuImage& img, uint32_t level, uint32_t layer, VkFormat format = VK_FORMAT_UNDEFINED);
    struct TargetExtent {
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t nvn_format = 0;
    };
    TargetExtent target_view(Texture& texture, TargetView where);  // what a pass draws into (renderer.cpp)
    // The clear triangle over `rect` of one attachment view, only `mask`'s channels written.
    void draw_clear(VkImageView view, VkFormat format, VkSampleCountFlagBits samples, Numeric numeric,
                    VkExtent2D extent, VkRect2D rect, const float rgba[4], uint32_t mask);
    void memory_barrier();
    Slice upload_memory(VkDeviceSize size, VkDeviceSize align);
    // A host-visible buffer of at least `size` from `spare` (no more than twice as large), or a new one (host-cached
    // if `readable`: for what the CPU reads back).
    PoolBuffer spare_buffer(std::vector<PoolBuffer>& spare, VkDeviceSize size, VkBufferUsageFlags usage,
                            bool readable = false);
    PoolBuffer host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readable = false);  // or the process dies
    std::unique_ptr<MemoryPool> memory_;  // images' and buffers' memory (memory_pool.hpp)
    Slice copy_guest(const uint8_t* memory, uint64_t size);
    void write_back(const Slice& copy);  // the copy goes back to its guest memory when the frame completes
    VkBufferView texel_view(const TexUse& u);  // a buffer texture's view of its copy (or a stand-in)
    Slice zeros() const;
    Slice support_buffer(float w, float h, uint32_t alpha_test = 0);  // alpha_test: nx::gpu::alpha_test_word
    Slice uniform_slice(const Program& p, const ShaderStage& st, uint32_t slot);
    Slice storage_slice(const Program& p, const nx::gpu::ShaderInfo& info, const nx::gpu::StorageBuffer& sb);
    uint64_t handle(Stage s, uint32_t bank, uint32_t word, uint32_t element, bool image) const;
    void resolve_textures(const Program& p, std::vector<TexUse>& uses);
    bool is_target(TextureId id) const;
    void prepare_textures(std::vector<TexUse>& uses);
    void bind_resources(Program& p, VkPipelineBindPoint point, const std::vector<TexUse>& uses, const Slice& support);
    VkDescriptorSet allocate_set(VkDescriptorSetLayout layout);
    VkRect2D target_rect(int32_t x, int32_t y, uint32_t w, uint32_t h) const;  // window origin applied

    // Programs, pipelines, samplers, views (pipeline.cpp)
    Program* program(ProgramId id);  // made: outside nothing (no commands recorded)
    void make_program(Program& p);
    void destroy_program_objects(Program& p);
    // `key`: canonical (pipeline_key.hpp). building: none to draw with yet (the draw is skipped).
    VkPipeline graphics_pipeline(Program& p, const PipelineKey& key, bool& building, bool must = false);
    VkPipeline compute_pipeline(Program& p);
    VkSampler sampler(const SamplerDesc& d);
    void destroy_sampler(VkSampler s);  // (and counts a custom border colour's out)
    VkImageView sample_view(Texture& t, const TextureView& view, uint32_t sampler_type, bool storage);
    VkImageView dummy_view(uint32_t sampler_type, bool storage);
    void make_builtins();
    void destroy_pipeline_objects();

    qilin::host::Display& display_;
    qilin::host::Gpu& gpu_;
    const VkDeviceSize guest_copy_alignment_;
    using ImageLimitsKey = std::tuple<VkFormat, VkImageType, VkImageUsageFlags, VkImageCreateFlags>;
    std::map<ImageLimitsKey, std::optional<VkImageFormatProperties>> image_limits_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    std::array<Frame, 3> frames_{};
    uint32_t next_frame_ = 0;
    Frame* cur_ = nullptr;
    std::vector<Work> replay_work_;  // the empty batch returned to the producers on the next drain
    // The open command buffer: the last work item replayed into it since it was submitted (0: none), since when, and
    // the last item submitted.
    uint64_t open_work_ = 0, open_since_ = 0, cur_ticket_ = 0;
    static constexpr uint64_t kOpenNs = 4'000'000;

    SetRenderTargets targets_;
    bool pass_open_ = false;
    VkRect2D pass_area_{};
    std::array<bool, 9> pass_has_{};  // colour slots 0..7 and depth in the open pass
    std::array<VkFormat, 9> pass_formats_{};
    std::array<uint32_t, 9> pass_nvn_{};  // the targets' NVN formats (the pipeline manifest's)
    bool point_size_told_ = false;     // the log told once: a point draw whose size isn't applied
    bool bias_fallback_told_ = false;  // the log told once: polygon offset on a float depth buffer without depth bias control
    VkSampleCountFlagBits pass_samples_ = VK_SAMPLE_COUNT_1_BIT;
    bool pass_volume_ = false;  // the open pass draws into a 3D texture's slices (drawn once: its draws wait)
    Rect scissor_{0, 0, UINT32_MAX, UINT32_MAX};
    SetViewport viewport_{0, 0, 0, 0};
    bool viewport_set_ = false;
    DrawState draw_;
    // Scratch reused by draws and dispatches. The driver consumes these during descriptor updates.
    std::vector<TexUse> resolved_textures_;
    std::vector<VkWriteDescriptorSet> descriptor_writes_;
    std::array<std::vector<ResourceBinding>, 4> descriptor_bindings_;
    std::array<uint64_t, kStatCount> stats_{};
    bool stats_on_ = false;
    bool trace_on_ = false;  // TOAD_RENDER_TRACE
    uint64_t traced_ = 0, traced_present_ = 0, presents_seen_ = 0;
    std::map<uint32_t, SceneHistory> captured_views_;
    Fsr3Config fsr3_ = fsr3_config();
    bool fsr3_initialized_ = false, fsr3_ready_ = false;
    TextureId jittered_depth_ = 0;
    float jitter_x_ = 0, jitter_y_ = 0;
    uint64_t fsr3_last_ns_ = 0, fsr3_frame_ = 0;
    GpuImage fsr3_input_, fsr3_output_, fsr3_hudless_, fsr3_generated_;
    GpuImage fsr3_original_, fsr3_composite_;
    TextureId fsr3_redirect_ = 0;
    SceneCapture fsr3_scene_;
    float fsr3_dx_ = 0, fsr3_dy_ = 0, fsr3_dt_ms_ = 16.667f;
    bool fsr3_reset_ = true, fsr3_fg_checked_ = false;
    uint64_t fsr3_last_generated_ = 0;
    GpuImage camera_motion_;
    VkDescriptorSetLayout camera_motion_set_ = VK_NULL_HANDLE;
    VkPipelineLayout camera_motion_layout_ = VK_NULL_HANDLE;
    VkPipeline camera_motion_pipeline_ = VK_NULL_HANDLE;
    bool camera_motion_checked_ = false;
    GpuImage previous_scene_color_;
    VkDescriptorSetLayout object_motion_set_ = VK_NULL_HANDLE;
    VkPipelineLayout object_motion_layout_ = VK_NULL_HANDLE;
    VkPipeline object_motion_pipeline_ = VK_NULL_HANDLE;
    bool object_motion_checked_ = false;
    std::unordered_map<TextureId, Texture> feedback_copies_;  // by target: what draws sampling their target read
    Texture* feedback_copy(TextureId id);
    std::vector<TextureId> watch_;  // TOAD_RENDER_WATCH
    std::vector<TextureId> mark_, marked_;  // TOAD_RENDER_MARK; those marked since the last present
    // TOAD_RENDER_PROFILE=<ms>: where the replay's time goes in a frame that takes longer than that, by kind of work
    // (each scope's own time: a nested scope's isn't its caller's), logged at its present.
    enum Cost : uint32_t { kCostUpload, kCostImage, kCostProgram, kCostPipeline, kCostBind, kCostGuest, kCostCount };
    struct CostScope {
        Replayer& r;
        uint32_t outer;
        CostScope(Replayer& rep, Cost k);
        ~CostScope();
        CostScope(const CostScope&) = delete;
        CostScope& operator=(const CostScope&) = delete;
    };
    uint64_t profile_ns_ = 0;                         // the threshold (0: off)
    uint32_t cost_now_ = kCostCount;                  // the scope running (kCostCount: none)
    uint64_t cost_since_ = 0;
    std::array<uint64_t, kCostCount + 1> cost_ns_{};  // + the frame's whole replay time
    std::array<uint32_t, kCostCount> cost_n_{};
    void charge(uint64_t now);
    void log_profile();
    bool no_cull_ = false;                  // TOAD_RENDER_NO_CULL=1: every draw unculled (an experiment)
    void mark_targets();
    uint64_t watch_present_ = 0, watch_lines_ = 0;
    std::filesystem::path trace_directory_;
    std::set<std::pair<ProgramId, uint32_t>> dumped_stages_; // One SPIR-V dump per program and stage.
    bool watched_targets() const;
    bool watch_budget();
    std::string describe_targets() const;
    void trace_event(const char* what, TextureId target);
    // TOAD_RENDER_DUMP=<id>@<present>[:<level>[/<layer>]],...: a PNG in TOAD_RENDER_TRACE_DIR (debug.cpp).
    // Normally level 0, layer 0. An explicit level alone writes all of that level's layers.
    struct DumpRequest {
        TextureId id;
        uint64_t present;
        uint32_t from = 0, to = UINT32_MAX;  // TOAD_RENDER_DUMP_INPUTS: the draws dumped (all logged)
        uint32_t level = 0;
        bool layers = false;  // TOAD_RENDER_DUMP: a level was specified
        std::optional<uint32_t> layer{};
        bool operator==(const DumpRequest&) const = default;
    };
    std::vector<DumpRequest> dumps_;
    // TOAD_RENDER_DUMP_INPUTS=<target id or "window">@<present>[/<from>[-<to>]],...: in that present, each draw into
    // the target logged with what it samples (up to 1024), and for the draws from..to (counted from 0 among those)
    // every texture sampled (once a present each) and the target itself after the draw.
    std::vector<DumpRequest> input_dumps_;  // id 0: any window texture
    std::vector<TextureId> inputs_dumped_;  // this present's
    uint32_t input_draws_ = 0;              // this present's draws dumped
    bool dump_inputs(const char* outcome);  // after a draw: whether it dumped this one (then traced in full too)
    struct PendingDump {
        std::string name;
        TextureId id;
        uint32_t width, height;
        enum Kind { rgba8, half, depth } kind;
        qilin::host::Buffer buffer;
    };
    std::vector<PendingDump> pending_dumps_;
    VkDeviceSize dump_bytes_ = 0, dump_budget_ = VkDeviceSize{256} << 20;
    // The copy of one level and layer recorded (outside a pass).
    bool record_dump(TextureId id, const std::string& name, uint32_t level = 0, uint32_t layer = 0);
    void record_dumps(uint64_t present);  // before the present's frame is submitted
    void write_dumps();                    // after: waits for the GPU
    void log_stats(uint64_t presents);
    // TOAD_VK_MEMSTATS=<n> (1: 600): the Vulkan objects and memory the renderer holds, and the device's heaps, logged
    // every n presents (memstats.cpp). Leaks show as numbers that only grow.
    uint64_t memstats_every_ = 0;
    int memory_budget_ = -1;  // VK_EXT_memory_budget: -1 not yet asked
    void log_memstats(uint64_t presents);

    std::array<GpuImage, 2> shown_{};
    uint32_t shown_next_ = 0;
    PresentFrame last_shown_;
    std::unique_ptr<FrameTiming> timing_;  // TOAD_GPU_TIMING

    // pipeline.cpp's objects
    std::unordered_map<ProgramId, Program> programs_;
    uint64_t program_generation_ = 0;
    // Modules, layouts, pipelines and the disk cache (pipeline_store.hpp); the dynamic state the command buffer holds.
    std::unique_ptr<PipelineStore> store_;
    DynamicStates dyn_;
    SamplerCache samplers_;  // by desc and anisotropy override
    // The samplers alive (cached or retired) with a custom border colour: at most Gpu::max_custom_border_samplers.
    std::set<VkSampler> custom_border_samplers_;
    struct PoolEntry {
        TextureId texture = 0;
        TextureView view;
    };
    std::unordered_map<uint64_t, std::vector<PoolEntry>> texture_pools_;
    std::unordered_map<uint64_t, std::vector<SamplerDesc>> sampler_pools_;
    GpuImage dummy_1d_, dummy_2d_, dummy_3d_;
    std::map<uint32_t, VkImageView> dummy_views_;  // by sampler type and storage
    VkSampler dummy_sampler_ = VK_NULL_HANDLE;
    PoolBuffer dummy_buffer_;  // zeros: unbound buffers, missing vertex attributes
    VkBufferView dummy_texel_ = VK_NULL_HANDLE, dummy_storage_texel_ = VK_NULL_HANDLE;
    // The masked clear: a full-target triangle with the colour as a push constant, one pipeline per format and mask.
    VkShaderModule clear_vs_ = VK_NULL_HANDLE, clear_fs_[3]{};  // float, uint, sint outputs
    VkPipelineLayout clear_layout_ = VK_NULL_HANDLE;
    std::map<std::array<uint32_t, 4>, VkPipeline> clear_pipelines_;  // format, mask, samples, numeric
    bool builtins_made_ = false;
};

}  // namespace nx::render::detail
