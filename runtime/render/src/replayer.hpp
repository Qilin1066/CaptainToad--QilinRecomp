#pragma once
// The renderer's main-thread side (renderer.cpp: frames, images, textures, clears, copies, presents; draw.cpp: draw
// state, bindings, draws and dispatches; pipeline.cpp: programs, pipelines, samplers, texture views).
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <functional>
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
#include "qilin/rt/fine_condition.hpp"
#include "bounded.hpp"
#include "dynamic_state.hpp"
#include "guest_copies.hpp"
#include "kept_buffers.hpp"
#include "memory_ahead.hpp"
#include "memory_pool.hpp"
#include "scene_motion.hpp"
#include "texture_data.hpp"
#include "timing.hpp"

namespace nx::render::detail {

class PipelineStore;  // pipeline_store.hpp
struct ProgramTemplate;
struct DrawKeyResult;

class DrawStateCache {
public:
    static constexpr size_t kCapacity = 64;
    struct Key {
        uint64_t state;
        VkPrimitiveTopology topology;
        bool minus_w, late_tests;
        bool operator==(const Key&) const = default;
    };
    struct LookupCounts {
        size_t checks = 0, insertion_checks = 0;
    };
    DrawKeyResult* find(const Key& key, LookupCounts* counts = nullptr);
    DrawKeyResult& insert(const Key& key, uint64_t* evictions);
    void clear() { entries_.clear(); }

private:
    std::vector<std::shared_ptr<DrawKeyResult>> entries_;  // swap hits to the front
};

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
// An 8-bit colour format's sRGB form, or an sRGB one's plain form (VK_FORMAT_UNDEFINED: it has none).
VkFormat srgb_twin(VkFormat format);
const VkFormatProperties& format_properties(VkPhysicalDevice physical, VkFormat format);

// The masked clear's pipeline (pipeline.cpp): `fs` writing the colour into one attachment, only `mask`'s channels.
constexpr uint32_t kStencilClear = 1u << 8;  // as the `mask`: no colour, the stencil, its bits and value dynamic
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
    std::vector<std::span<const Command>> stretches;  // the lists' commands in order (append_stretches)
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
    // The caller holds mutex for every mailbox operation.
    void enqueue(Work&& item);
    void reserve_work(size_t count);
    void retire_detached_texture_memory(uint64_t address, uint64_t size);
    void retire_detached_texture_memory(std::span<const MemoryRange> ranges);  // sorted and coalesced
    void discard_retired_texture_backing();
    uint64_t take(std::vector<Work>& batch, uint64_t through);  // last ticket moved, or zero
    void requeue(std::span<Work> items);  // keep existing tickets, ahead of newer posts
    void disconnect();  // end the attachment and release its waiters
    void complete_present(uint64_t ticket, bool has_image);
    size_t pending_work() const { return work_.size() - work_head_; }
    uint64_t queued = 0;     // work items handed over so far (each item's number is its place in this count)
    uint64_t completed = 0;  // the items up to this one are replayed and done on the GPU
    std::vector<uint64_t> wait_targets;  // sorted, including waiters that have just been released
    bool held() const { return !wait_targets.empty() && wait_targets.back() > completed; }
    uint64_t next_wait() const {
        const auto first = std::ranges::upper_bound(wait_targets, completed);
        return first == wait_targets.end() ? UINT64_MAX : *first;
    }
    bool has_ready_work() const { return pending_work() && queued - pending_work() < next_wait(); }
    bool attached = false;
    uint64_t attachment_epoch = 0;
    std::thread::id main_thread;
    std::atomic<uint64_t> presents{0};  // shown
    uint64_t presents_posted = 0;       // present() calls
    uint64_t presents_replayed = 0;     // of those, replayed (shown or not)
    bool last_present_has_image = false;
    // Device-wide modes and the address resolver (set before draws; read on the main thread).
    std::atomic<uint32_t> window_origin{0}, depth_mode{0};
    uint32_t frames_ahead = kFramesAhead;  // guarded by mutex with the present counters
    qilin::rt::FineCondition work_ready;  // work queued (pump_wait: the main thread, in waits of a millisecond and less)
    std::atomic<const uint8_t* (*)(uint64_t)> resolve{nullptr};
    std::atomic<float> anisotropy{1.0f};  // set_anisotropy
    std::atomic<bool> read_in_place{true};  // set_read_in_place
    std::atomic<bool> one_step{false};      // set_one_step
    // The game's blocked time since its last present (timing.hpp's GameTimes).
    std::atomic<uint64_t> ahead_ns{0}, sync_ns{0}, syncs{0};
    std::atomic<uint64_t> flipped_ns{0};       // render::flipped
    std::atomic<bool> present_at_flip{false};  // set_present_at_flip

private:
    void compact_work();
    void reset_texture_work_index();
    std::vector<Work> work_;
    std::vector<size_t> queued_texture_creates_;
    size_t indexed_texture_work_ = 0;
    std::vector<MemoryRange> retired_texture_memory_;
    size_t work_head_ = 0;
    uint64_t last_present_ticket_ = 0;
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
    bool presented = false;  // shown by the display: it and the view-retired hook hear of its end
    VkImageView shown_view = VK_NULL_HANDLE;  // display view of the stored values (UNORM)
    VkDeviceSize bytes = 0;  // its memory (TOAD_VK_MEMSTATS)
    uint32_t heap = 0;       // the memory heap that memory is in
    uint64_t serial = 0;     // this image's number: never another's, as a handle made again can be
    uint64_t barrier_batch = 0;
    uint32_t barrier_index = 0;  // whole-image barrier if barrier_mips is zero
    uint32_t barrier_mips = 0;   // queued partial transitions in barrier_batch
    bool vertex_reads = false;  // in SHADER_READ_ONLY: made visible to the stages before rasterization too
    bool vertex_read = false;   // vertices have read it: it is made visible to them each time from then on
    uint32_t changed_levels = ~0u;  // a bit a level: written since feedback_copy() last copied it
    using Views = std::map<uint64_t, VkImageView>;
    Views views;  // by view_key()
    uint64_t last_attachment_key = 0;
    VkImageView last_attachment_view = VK_NULL_HANDLE;  // owned by views
    // Whether any format of its texels' size may view it, and shaders write it. Else only its own format and that one's
    // sRGB or plain twin, told to the driver, which can then keep it compressed (open_image() makes it another).
    bool open = true;
    // A clear of a whole view of it that nothing has read yet: done as the next pass that draws into that view loads it,
    // or before anything else touches the image (queue_barrier).
    struct Held {
        VkImageAspectFlags aspects = 0;  // 0: none
        VkImageView view = VK_NULL_HANDLE;
        VkExtent2D extent{};
        uint32_t level = 0, layer = 0;
        VkClearValue value{};  // colour, or independent depth and stencil values in the two fields
    } held;
    uint64_t early = 0;  // made readable ahead of being read, for the pass on these targets (Replayer::read_later_), and not read since
    explicit operator bool() const { return image != VK_NULL_HANDLE; }
};

// Upload memory comes in chunks of this size (Replayer::upload_memory).
constexpr VkDeviceSize kChunk = VkDeviceSize{8} << 20;
constexpr VkBufferUsageFlags kUploadUsage =
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;

struct RecoveryShape {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent{};
    uint32_t levels = 0, layers = 0;
    bool matches(const GpuImage& img) const {
        return format == img.format && extent.width == img.width && extent.height == img.height &&
               extent.depth == img.depth && levels == img.levels && layers == img.layers;
    }
};

struct RecoveryImage {
    RecoveryShape shape;
    size_t size = 0;  // bytes held in the subresource payloads
    std::vector<std::vector<uint8_t>> payloads;  // mip * shape.layers + layer, packed colour or depth then stencil
};

struct RecoveryRange {
    std::array<VkBufferImageCopy, 2> planes;
    std::array<size_t, 2> bytes_per_layer;
    uint32_t plane_count = 0;
};

struct Texture {
    TextureDesc desc;
    HostFormat format;
    struct TexelPlan {
        uint64_t size = 0;
        uint32_t nvn_format = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkFormatFeatureFlags features = 0;
    } texel;
    GpuImage gpu;
    bool dirty = false;       // guest texels newer than the image's
    bool uploadable = false;  // the image is in the format the guest data is in
    bool image_unsupported = false;
    bool drawn = false;       // the GPU wrote it (target, copy destination, storage image): newer than guest memory
    bool readback_queued = false;
    bool readback_complete = false;  // the base image has a completed GPU copy in guest memory
    RecoveryImage recovery;
    uint64_t recovery_write_present = 0, recovery_read_present = 0;
    std::vector<uint64_t> recovery_writes;  // per subresource, allocated only for images with several
    static constexpr size_t kNoRecoverySlot = ~size_t{0};
    size_t recovery_copy_slot = kNoRecoverySlot;  // the frame holding the pending snapshot
    void note_gpu_read(uint64_t present) {
        if (drawn && !desc.window) recovery_read_present = present;
    }
    uint64_t made = 0;        // which CreateWork it is of (Replayer::textures_epoch_ then)
    uint64_t copied_from = 0;  // of a feedback copy: the image (GpuImage::serial) it holds the levels of
    uint64_t draws = 0;       // TOAD_RENDER_TRACE: draws into it since it was last presented
    size_t held_clear_slot = 0;  // index plus one in Replayer's deferred-clear list
    VkDeviceSize arriving = 0;  // its share of Replayer::arriving_, until it is first uploaded
    bool open = false;        // its image is made open (GpuImage::open): it was needed once
    bool target = false;      // its image can be drawn into: the game says so, or did it once (Replayer::use_target)
    GpuImage ahead;           // a target's image made before anything uses it (Replayer::make_targets), which use() takes
    uint64_t used = 0;        // the command buffer (Replayer::recorded_) that last used its image
};

// TOAD_RENDER_STATS=1: what the replay did with the draws, logged at power-of-two presents (since the last log).
enum Stat : uint32_t {
    kDraws, kDrawn, kNoProgram, kInvalidProgram, kUnsupportedStage, kNoVertexStage, kNoTargets, kEmptyViewport,
    kEmptyScissor, kNoPipeline, kPipelineBuilding, kPasses, kClears, kCopies, kDispatches, kUploads, kGuestWritesIgnored, kShownDirectly,
    kSupportUploads, kSupportReused, kPoolLookups, kPoolReused, kQuadIndicesReused, kVertexCopiesReused, kIndexCopiesReused,
    kTargetChecks, kTargetChecksReused, kTargetsRepeated, kTextureLookupsReused, kAttachmentViewsReused, kViewFitsSkipped,
    kDescriptorBindSkips, kDescriptorOffsetsReused, kUniformSetsReused, kScissorRectsReused, kPassKeysSkipped,
    kPassKeysReused, kReadHintsSkipped, kReadHintLookupsReused, kEarlyHintsSkipped, kBarrierEntriesSkipped, kBarrierMerges,
    kHeldClearLookupsSkipped, kAttachmentWriteLookupsSkipped, kDepthClearLookupsSkipped, kHeldClearListsReused,
    kFeedbackSlotScansSkipped, kFeedbackMipLookupsSkipped, kProgramLookupsReused, kFeedbackProgramLookupsSkipped,
    kDrawStateChecks, kDrawStateChecksInInsertionOrder, kRepeatedShaderSets, kStencilCommandsMerged,
    kTextureBindingsReused, kSamplerOverrideReads, kSamplerPoolUses, kMixedBarrierEntriesSkipped,
    kTargetMapLookupsSkipped, kBaseTargetViews, kDepthStencilPlans, kTileProgramLookupsSkipped,
    kViewportsReused, kPolygonPlans, kPaddedVertexUploadsReused, kCompactIndexBytesSaved, kPreviousIndexUploadsReused,
    kVertexFetchLimitsReused, kInstanceDivisionsSkipped, kVertexSetupsReused,
    kPassFormatsReused, kEmptyHeldClearsSkipped, kAlphaTestPlans, kDepthBiasPlans, kDepthBiasPlansUsed, kReadySampledViews,
    kSamplerEntryHits, kInactiveDescriptorSlotsSkipped, kDescriptorBindSlotsSkipped,
    kTextureDescriptorPlansUsed, kTexelPlansReused, kTextureHandleRangesUsed, kUniformTextureHandlesRead,
    kShaderConstantCopiesReused, kGeneratedUniformBytesSkipped, kStorageLocationsUsed, kReadOnlyStorageCopiesReused,
    kWriteBackIndexHits, kPendingWriteScansSkipped, kGuestCopyEntriesSkipped, kGuestCopySlotsClearedDirectly,
    kUniformSetsAfterUnrelatedBind, kUniformPlacesKeptWithNewSupport, kReadHintRangesReused, kTargetLocationsReused,
    kFixedFeedbackLodsUsed, kFeedbackPoolSourcesReused, kSameDrawFeedbackCopiesReused,
    kCleanCopyMipsSkipped, kJoinBarrierEntriesSkipped, kIndexedMipBarriers, kOverwrittenColorClearsSkipped,
    kHeldDrainLookupsSkipped, kHeldQueueDuplicatesSkipped, kHeldUnclearedSlotsSkipped, kHeldEmptyAliasSlotsSkipped,
    kClearFormatLookupsSkipped, kFloatClearColorsCopied, kTileLoadSlotsSkipped, kTileStoreSlotsSkipped,
    kHiddenLoadSlotsSkipped, kTileColorPlansReused, kTileColorPlansSkipped, kBakedBlendSlotsSkipped, kDynamicAttribSlotsSkipped,
    kDynamicVertexCompareSlotsSkipped, kDynamicBlendPayloadSlotsSkipped, kDrawStateEvictions, kCopyStagingReused,
    kGuestCopyProbesReused, kGuestTrimEntriesSkipped, kGuestTrimSortEntriesSkipped, kStatCount
};

// ---- programs and pipelines -------------------------------------------------------------------------------------

struct SetBinding {
    uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    uint32_t count = 1;
    VkShaderStageFlags stages = 0;
    bool operator==(const SetBinding&) const = default;
};
// How a program's set is filled: for each frame anew, kept (SetCache), or kept with its buffers' offsets given as it is
// bound (all of them dynamic uniform buffers).
enum class SetKind : uint8_t { frame, kept, offsets };

// Another 64 bits into a hash (of a pipeline's state, say).
inline uint64_t mixed(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ h >> 32;
}

struct Program {
    std::vector<ShaderStage> stages;  // as given
    bool valid = false;               // every stage found and turned into a module
    bool compute = false;
    uint64_t generation = 0;          // unique per create
    bool made = false;                // the Vulkan objects below exist (made at first use)
    uint64_t retry_at = 0;            // not made for want of memory: the present from which it is tried again
    // The store's objects for its code (shared by programs with the same code; the store destroys them).
    const ProgramTemplate* shared = nullptr;
    std::array<VkShaderModule, 6> modules{};
    std::array<VkDescriptorSetLayout, 4> set_layouts{};
    std::array<SetKind, 4> set_kinds{};
    uint32_t used_sets = 0;  // layout slots containing at least one descriptor
    bool uses_set(uint32_t set) const { return set < set_layouts.size() && ((used_sets >> set) & 1u); }
    // What the sets of uniform buffers alone hold, by binding: a bank of a stage's, or the support buffer.
    struct UniformPlace {
        uint32_t binding = 0, slot = 0;
        size_t stage = 0;  // in `stages`; kSupport
        uint32_t reach = UINT32_MAX;  // the most of it the stage can read, in bytes
    };
    static constexpr size_t kSupport = ~size_t{0};
    std::array<std::vector<UniformPlace>, 4> uniform_places;
    static constexpr uint32_t kUniformSlots = 21;
    static constexpr size_t uniform_input(size_t stage, uint32_t slot) { return stage * kUniformSlots + slot; }
    struct UniformInputs {
        std::vector<uint8_t> slots;
        bool guest_copies = false;
    };
    std::array<UniformInputs, 4> uniform_inputs{};
    struct StorageLocation {
        enum Kind : uint8_t { missing, bound, uniform, indirect };
        uint32_t offset = 0;  // the pointer's offset within the uniform, for indirect storage
        uint8_t stage = 0, slot = 0;
        Kind kind = missing;
        bool writes = false;
        static StorageLocation decode(Stage stage, bool compute, const nx::gpu::StorageBuffer& sb);
    };
    struct BufferPlace {
        size_t stage;
        uint32_t set, binding, slot, reach;
        std::optional<StorageLocation> storage;
    };
    std::vector<BufferPlace> buffer_places;  // bindings outside the dynamic-offset sets
    struct HandleLocation {
        enum Kind : uint8_t { missing, bound, uniform };
        uint32_t first = 0;  // handle index for c[2], word offset for a uniform
        uint8_t stage = 0, slot = 0;
        Kind kind = missing;
        static HandleLocation decode(nx::gpu::Stage stage, uint32_t bank, uint32_t word) {
            const auto st = uint8_t(std::min<size_t>(size_t(stage), 5));
            if (bank == 2 || bank == UINT32_MAX) return {word >= 8 ? (word - 8) / 2 : 0, st, 0, bound};
            if (bank >= 3 && bank - 3 < 18) return {word, st, uint8_t(bank - 3), uniform};
            return {};
        }
    };
    struct TextureUse {
        const nx::gpu::TextureBinding* binding;
        HandleLocation handle;
        uint32_t elements;
        bool storage, buffer, vertex;
        uint8_t descriptor;
    };
    std::vector<TextureUse> texture_uses;  // declarations in the order draws bind them
    bool sampled_images = false;
    bool only_bound_handles = true;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::shared_ptr<class PositionCode> position;  // of its vertex shader (cover.hpp), once asked for
    // A program that puts a texture on its target as it is (Replayer::put_off), once asked for.
    struct Copy {
        uint32_t set = 0, binding = 0;     // the texture's
        std::unique_ptr<PositionCode> at;  // its place in it, beside the position; null: another kind of program
    };
    std::shared_ptr<Copy> copy;
    DrawStateCache drawn;  // the states it was drawn in
    // Its variant that reads the target `attachment` of the pass in place (Replayer::in_place_variant), once asked for.
    struct InPlace {
        uint32_t attachment = 0;
        std::unique_ptr<Program> program;  // null: the variant is unavailable
        uint64_t retry_at = 0;             // zero: this result is final
        uint32_t offset_slot = 0;          // the uniform buffer whose two floats at `offsets` have to be 0
        uint32_t offsets[2]{};
        uint32_t channels = 0;             // of the target, that it looks at
        std::array<VkFormat, 9> formats{};  // of the pass it was last drawn in
        uint32_t slots = 0;
    };
    std::shared_ptr<InPlace> in_place;
    void set_stages(std::vector<ShaderStage> bindings);
    const ShaderStage* stage_binding(Stage s) const {
        const size_t stage = size_t(s);
        const size_t index = stage < stage_indexes.size() ? stage_indexes[stage] : 0;
        return index ? &stages[index - 1] : nullptr;
    }
    const nx::gpu::ShaderInfo* stage(Stage s) const {
        const auto* binding = stage_binding(s);
        return binding ? binding->info : nullptr;
    }

private:
    std::array<size_t, 6> stage_indexes{};  // one-based indexes in stages; zero is absent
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
    uint16_t depth_clamp = 0;    // where the device can (Gpu::depth_clamp)
    uint16_t late_tests = 0;     // the fragment shader with its alpha test and own depth (spirv_patch.hpp, 4.): draw_tests_late()
    // The vertex inputs an integer format feeds (bit per location): the vertex shader's variant declares them uint /
    // int (spirv_patch.hpp). Part of the key with dynamic vertex input too: it picks the shader, not the input state.
    uint32_t vs_uint_inputs = 0, vs_sint_inputs = 0;
    // Of those, the ones an I2F format feeds through an integer format (no SCALED format for it on the device, or a
    // 32-bit one, which Vulkan has none of): converted to float in the shader, not bitcast. (Also the 8-byte tail.)
    uint32_t vs_float_inputs = 0;
};
static_assert(std::endian::native == std::endian::little, "late_tests: the upper half of what records have as depth_clamp");
// A member that leaves padding (whose bytes {} doesn't zero) makes equal keys hash apart, so no record matches a draw.
static_assert(std::has_unique_object_representations_v<PipelineKey>, "PipelineKey: no padding");

// ---- frames -----------------------------------------------------------------------------------------------------

// A texture pool's entry, and the view last made of it: the same texture is sampled the same way by draw after draw.
// Nonnegative locations name a unique colour attachment.
enum : int32_t { kNotTarget = -1, kDepthOnlyTarget = -2, kAliasedTarget = -3 };

struct PoolEntry {
    TextureId texture = 0;
    TextureView view;
    Texture* found = nullptr;  // the texture, while `found_at` is Replayer::textures_epoch_
    uint64_t found_at = 0;
    struct ImageView {
        static constexpr uint32_t kShapeBits = nx::gpu::kSamplerDimMask | nx::gpu::kSamplerArray | nx::gpu::kSamplerMultisample;
        uint64_t image = 0;  // the GpuImage::serial the view belongs to
        VkImageView made = VK_NULL_HANDLE;
        uint32_t shape = 0;
        bool matches(uint64_t serial, uint32_t sampler_type) const {
            return image == serial && shape == (sampler_type & kShapeBits);
        }
    };
    std::array<ImageView, 2> image_views{};  // sampled and storage views carry different usage bits
    uint64_t target_epoch = 0;
    int32_t target_location = kNotTarget;
};
// A sampler pool's entry, and the sampler made of it (good while `stamp` is the renderer's).
struct SamplerEntry {
    static bool honors_override(const SamplerDesc& d) {
        return (d.min_filter == 3 || d.min_filter == 5) && d.mag_filter == 1 && d.compare_mode != 1;
    }
    static int8_t fixed_feedback_lod(const SamplerDesc& d) {
        const float lod = d.min_lod;
        if (d.min_filter < 2 || !(lod >= 0.0f && lod < 32.0f) || lod != d.max_lod) return -1;
        const auto level = static_cast<int8_t>(lod);
        return lod == float(level) ? level : int8_t{-1};
    }
    SamplerDesc desc;
    VkSampler made = VK_NULL_HANDLE;
    uint64_t stamp = 0;
    float override_used = 1.0f;
    bool can_override = honors_override(desc);
    int8_t feedback_lod = fixed_feedback_lod(desc);
};

// Remember the vector object, whose address survives map rehashes and vector growth.
template <class Entry>
struct PoolSelection {
    std::optional<uint64_t> id;
    std::vector<Entry>* entries = nullptr;

    void registered(uint64_t pool, std::vector<Entry>& registered_entries) {
        if (id == pool) entries = &registered_entries;
    }
};

// A texture or image a draw binds: where, and what it resolved to.
struct TexUse {
    uint32_t set = 0, binding = 0, element = 0, sampler_type = 0, flags = 0;
    bool storage = false, buffer = false;
    bool vertex = false;  // read before rasterization (a vertex or geometry shader)
    uint8_t descriptor = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    TextureId id = 0;
    TextureView view;
    PoolEntry* entry = nullptr;
    SamplerEntry* sampler = nullptr;
    VkImageView view_handle = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
};

// What a draw binds at one place: the words of a VkDescriptorBufferInfo (buffer, offset, range), a VkDescriptorImageInfo
// (sampler, view, layout) or a buffer view, compared and hashed as they are.
struct ResourceBinding {
    uint32_t binding = 0, element = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    uint32_t none = 0;
    uint64_t a = 0, b = 0, c = 0;
    bool operator==(const ResourceBinding&) const = default;
};

struct DescriptorBatch {
    VkPipelineLayout layout = VK_NULL_HANDLE;  // the sets below were bound with it (null: none are)
    uint32_t used_sets = 0;
    std::array<VkDescriptorSet, 4> sets{};
    std::array<VkDescriptorSetLayout, 4> set_layouts{};  // what `sets` and `bindings` belong to
    std::array<std::vector<ResourceBinding>, 4> bindings;
    std::array<std::vector<uint32_t>, 4> offsets;  // the dynamic ones, in the order of their bindings
    struct UniformState {
        uint64_t generation = 0, copies = 0, bindings = 0;
        VkBuffer support = VK_NULL_HANDLE;
        VkDeviceSize support_offset = 0, support_size = 0;
        bool operator==(const UniformState&) const = default;
    };
    std::array<UniformState, 4> uniform_states{};
    void forget() { layout = VK_NULL_HANDLE, used_sets = 0, sets = {}, set_layouts = {}, uniform_states = {}; }
};

// Descriptor sets that stay as they are for as long as what they name exists: the textures a material reads, and the
// uniform buffers' places in an upload chunk (where in it is given as each is bound). A game goes round the same few
// hundred, so hardly any set is allocated or written once a course is under way.
struct SetCache {
    struct Entry {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        std::vector<ResourceBinding> bindings;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    static constexpr size_t kMost = 16384;
    std::unordered_map<uint64_t, Entry> entries;
    std::vector<VkDescriptorPool> pools;
    // Views, samplers and buffers destroyed since the last look: the sets that name one go before the next is looked up
    // (a handle can come again for another object), the rest stay. The GPU is done with what is destroyed, and so with
    // those sets: they are written anew for others of their layout.
    std::vector<std::pair<uint64_t, VkObjectType>> gone;
    std::unordered_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>> spare;
    template <class Handle>
    void forget(Handle handle, VkObjectType type) {
        if (handle) gone.emplace_back(std::bit_cast<uint64_t>(handle), type);
    }
    void sweep();
};

struct Frame {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPipeline graphics_pipeline = VK_NULL_HANDLE;
    VkPipeline compute_pipeline = VK_NULL_HANDLE;
    bool pending = false;  // submitted, fence not yet seen
    uint64_t ticket = 0;   // the inbox items done once it completes
    uint64_t flip = 0;     // of the game's present that ended it (pacing::frame_ready)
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
    PoolBuffer card;  // small constants, in the card's own memory where the CPU can write to it (Replayer::card_copy)
    std::unique_ptr<uint8_t[]> card_held;  // the same bytes, in the computer's
    VkDeviceSize card_used = 0;
    UploadTrim chunk_trim;  // chunks a spike made, freed once the slot's uses no longer need them
    std::vector<PoolBuffer> big, big_spare;  // chunks for large data, one each (reused like staging)
    std::vector<PoolBuffer> retired_buffers;  // kept ones let go: destroyed once the GPU is done
    std::vector<VkDescriptorPool> pools;
    size_t pool = 0;
    bool pool_used = false;  // a set was taken from pools[0..pool] since they were last emptied
    std::vector<VkDescriptorPool> retired_pools;  // the set cache's
    DescriptorBatch graphics_descriptors, compute_descriptors;
    GuestCopies copied;  // guest memory -> its copy this frame
    // What the command buffer has bound for vertices and indices: bound again only when it changes.
    struct BoundBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, stride = 0, size = 0;
        bool operator==(const BoundBuffer&) const = default;
    };
    std::array<BoundBuffer, 17> vertex_buffers{};  // 0..15 the streams, 16 the zero buffer
    struct VertexBindings {
        uint64_t bindings = 0, copies = 0, vertices = 0, instance_end = 0;
        uint32_t streams = 0;
        bool dummy = false;
        bool operator==(const VertexBindings&) const = default;
    } direct_vertices;
    BoundBuffer index_buffer;                      // (stride: the VkIndexType + 1)
    Slice quad_indices;                            // immutable sequential quad indices for this command buffer
    std::array<Slice, 2> guest_indices{};           // last two lookups, while their guest copies are current
    uint64_t guest_indices_epoch = 0;
    struct PaddedVertices {
        std::array<uint8_t, 256> prefix{};  // a CPU-readable snapshot, even when the upload is write-combined
        size_t prefix_size = 0;
        VkDeviceSize end = 0;
        Slice slice;
    } padded_vertices;
    struct Support {
        std::array<uint32_t, 3> key{};  // viewport dimensions and alpha test word
        Slice slice{};
    };
    std::array<Support, 4> support{};  // immutable upload slices often recur across passes
    size_t support_last = 0, support_next = 0;
    struct StorageUniform {
        uint32_t base = 0;
        Slice slice;
    };
    std::array<StorageUniform, 6> storage_uniforms{};
    std::array<Slice, 6> texture_uniforms{};
    struct ShaderConstants {
        const uint8_t* memory = nullptr;
        uint64_t epoch = 0;
        Slice slice;
    };
    std::array<ShaderConstants, 6> shader_constants{};
    // Copies the shaders write (storage buffers, image buffers): back into guest memory once the GPU is done.
    struct WriteBack {
        uint8_t* guest;
        const uint8_t* data;
        uint64_t size;
    };
    std::vector<WriteBack> write_backs;
    std::unordered_map<const uint8_t*, size_t> write_back_indices;
    GuestPages write_back_pages;
    void clear_write_backs() {
        if (write_backs.empty()) return;
        write_backs.clear();
        write_back_indices.clear();
        write_back_pages.clear();
    }
    // CPU-visible textures the GPU wrote in this frame (TextureDesc::cpu_visible), and their level 0 copied out at
    // its end: into guest memory once the GPU is done, tiled again for a block-linear texture.
    std::vector<TextureId> readback;
    struct TargetBack {
        TextureId id;              // written only if the texture is still this one (its image may be another by then)
        uint64_t made;
        uint8_t* guest;
        uint64_t guest_size;
        const uint8_t* data;       // tightly packed rows
        nx::gpu::Surface surface;  // elements, bytes, block height (block linear)
        uint32_t stride;           // pitch linear: bytes per row in guest memory; 0: block linear
    };
    std::vector<TargetBack> target_backs;
    struct RecoveryBack {
        TextureId id = 0;
        uint64_t made = 0;
        RecoveryShape shape;
        std::vector<RecoveryRange> ranges;
        std::vector<bool> overwritten;
        size_t size = 0;
        PoolBuffer buffer;
    } recovery_back;
    // Buffer texture views by immutable upload address, size and format. Destroyed before reusing uploads.
    std::map<std::tuple<uintptr_t, uint64_t, VkFormat>, VkBufferView> buffer_views;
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
    struct CachedBuffer : Buffer {
        Slice copy;          // the copy its draws read, while `epoch` is Replayer::copies_epoch_
        uint64_t epoch = 0;
        bool bind(const uint8_t* at, uint64_t bytes) {
            if (memory == at && size == bytes) return false;
            memory = at, size = bytes, epoch = 0;
            return true;
        }
    };
    std::array<std::array<CachedBuffer, 18>, 6> uniforms{};  // c[3 + n] per stage
    std::array<std::array<CachedBuffer, 16>, 6> storage{};
    std::array<std::array<uint64_t, 32>, 6> textures{};  // handles, by binding n (c[2] word 8 + 2n)
    std::array<std::array<uint64_t, 8>, 6> images{};
    uint64_t texture_pool = 0, sampler_pool = 0;
    std::array<CachedBuffer, 16> vertex_buffers{};
    std::vector<VertexAttrib> attribs;
    std::vector<VertexStream> streams;
    std::array<uint32_t, 16> vertex_fetch_limits{};  // maximum safe vertex or instance count for each stream stride
    std::array<SetBlend, 8> blend{};
    SetColorState color;
    SetChannelMasks masks;
    SetDepthStencil depth_stencil;
    SetPolygon polygon;
    SetMultisample multisample;
    SetBlendColor blend_color;
    SetDepthBias depth_bias;
    SetStencilValues stencil;
    struct DepthStencilPlan {
        uint32_t depth_compare = VK_COMPARE_OP_LESS;
        uint32_t stencil_ops[2][4] = {
            {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS},
            {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS},
        };
        bool writes = false;
    } depth_stencil_plan;
    float line_width = 1, point_size = 1;
    SetDepthRange depth_range;
    SetPrimitiveRestart restart;
    bool depth_clamp = false, rasterizer_discard = false;
    float alpha_ref = 0;  // SetAlphaRef (the test itself: color.alpha_func)
    uint32_t alpha_test = 0;
    void update_alpha_test() { alpha_test = nx::gpu::alpha_test_word(color.alpha_func, alpha_ref); }
};

// What the commands replayed so far have set: goes on when the graphics device is lost (Replayer::keep_state()).
struct KeptState {
    SetRenderTargets targets_;
    // The state a pipeline's key is made of, hashed part by part as it changes: the sum of the parts' hashes finds the
    // key among those the program was drawn with (DrawKeyResult).
    enum KeyPart : uint32_t { kPartBlend = 0, kPartColor = 8, kPartMasks, kPartPolygon, kPartMultisample, kPartClamp,
                              kPartAttribs, kPartStreams, kPartTargets, kKeyParts };
    void key_part(uint32_t part, uint64_t hash) {
        state_sum_ += hash - state_parts_[part];
        state_parts_[part] = hash;
    }
    std::array<uint64_t, kKeyParts> state_parts_{};
    uint64_t state_sum_ = 0;
    Rect scissor_{0, 0, UINT32_MAX, UINT32_MAX};
    SetViewport viewport_{0, 0, 0, 0};
    bool viewport_set_ = false;
    DrawState draw_;
};

class Recorder;  // recording.hpp

class Replayer : KeptState {
    friend class Recorder;
    friend struct RendererWorkTest;

public:
    Replayer(qilin::host::Display& display, std::string_view timing);
    ~Replayer();
    void pump(bool may_hold = false, uint64_t through = UINT64_MAX);  // `may_hold`: keep an early picture for the next call
    bool holds_present() const { return held_present_.has_value(); }
    void wait_for_present(uint32_t max_wait_us);  // the held picture's time, or that long
    void abandon_held_present();
    void device_lost() { lost_ = true; }  // before its destruction: nothing is asked of the device any more
    void flush();  // the open command buffer submitted
    void wait_all();
    void finish_through(uint64_t ticket);
    void make_room(bool all = false);  // `all`: also what later draws will want again
    void with_room(const std::function<VkResult()>& make, const char* what);  // or the process dies
    Screenshot screenshot() const;
    Screenshot picture_between() const;
    void break_timing_interval() { timing_->break_interval(); }
    FrameCost frame_cost(bool wanted) {
        timing_->set_live(wanted);
        const auto cost = timing_->cost();
        return {cost.gpu_ms, cost.replay_ms};
    }
    void forget_pipelines();
    void keep_buffers(const void* from, const void* to);
    uint64_t kept_count() const { return kept_.count; }
    bool busy() const;  // GPU work submitted and not yet seen done
    bool has_unsubmitted_work() const { return open_work_ != 0; }
    uint32_t wait_for_work_us(uint32_t max_wait_us, bool waiting) const;
    void wait_for_gpu(uint32_t max_wait_us);  // until the oldest frame under way is done, or that long

private:
    std::unique_ptr<Recorder> recorder_;  // TOAD_RENDER_RECORD: null else
    void reads_guest(const void* memory, uint64_t size);  // told to it, ahead of a read

    // Frames (renderer.cpp)
    void destroy_frame_commands();
    void begin_frame();
    void bind_pipeline(VkPipelineBindPoint point, VkPipeline pipeline);
    void submit_frame(uint64_t ticket);
    void mark_written(TextureId id, Texture& t);  // a CPU-visible texture to copy back at the frame's end
    void copy_back_targets();
    void note_target_write(Texture& t, uint32_t level, uint32_t layer, uint32_t layers);
    static std::pair<uint32_t, uint32_t> texture_view_layers(const GpuImage& img, const TextureView& view, uint32_t sampler_type);
    void note_attachment_writes(uint32_t mask);
    void copy_recovery_target(TextureId presented);
    void complete_recovery_copy(Frame& f);
    bool restore_recovery_image(Texture& t);
    void reap(Frame& f);
    void reap_finished(const Frame* through = nullptr);
    void wait_fence(const Frame& f);  // dies once the GPU has stopped (a hang the driver didn't report)

    // Images (renderer.cpp)
    enum class ImageUse { Texture, TransferOnly };
    GpuImage make_image(VkFormat format, VkImageAspectFlags aspect, Dim dim, uint32_t width, uint32_t height,
                        uint32_t depth, uint32_t levels, uint32_t samples, bool want_attachment, bool open = true,
                        ImageUse use = ImageUse::Texture);
    void open_image(Texture& t);  // its image made again, open, with what it holds
    void remake_image(Texture& t, bool open);
    // As use(), of what is about to be drawn into. Most textures never are, and are made without that: an image that can
    // be has memory of its own (memory_pool.hpp), and a course samples dozens of a few texels.
    Texture* use_target(TextureId id);
    Texture* use_target(TextureId id, Texture* known);
    void copy_levels(GpuImage& from, GpuImage& to, uint32_t levels);  // a bit a level; the same size and format
    VkImageView image_view(const VkImageViewCreateInfo& info);  // null where the device refuses it
    VkImageView create_cached_view(GpuImage::Views& views, GpuImage::Views::const_iterator hint, uint64_t key,
                                   const VkImageViewCreateInfo& info, bool retry_refused = false);
    void drop_unused(uint64_t since, VkDeviceSize enough, bool now);  // images not used since command buffer `since`
    VkDeviceSize over_budget();  // the process holds that much more graphics memory than the system gives it (0: no more)
    void destroy_image(GpuImage& img);
    void retire(GpuImage& img);
    // `vertex`: what follows may read it before rasterization (for SHADER_READ_ONLY; else fragment and compute
    // shaders, and the vertices of the next pass needn't wait for the pixels of the last).
    void barrier(GpuImage& img, VkImageLayout to, bool vertex = true);
    // Recorded by the next flush_barriers(). `discard`: all of the image is overwritten, what it holds needn't be kept.
    void queue_barrier(GpuImage& img, VkImageLayout to, bool vertex = true, bool discard = false);
    void flush_barriers();
    void zero_image(Texture& t);
    void clear_image_ranges(GpuImage& img, std::span<const VkImageSubresourceRange> ranges);  // in transfer-destination layout
    Texture* use(TextureId id);  // made and uploaded: outside a pass only
    Texture* use(TextureId id, Texture* known);  // an already resolved texture, or null if it is missing
    void upload(TextureId id, Texture& t);

    // Replay (renderer.cpp)
    void run(const Work& w, uint64_t ticket);
    void capture_scene(const SceneCapture& scene);
    void set_scene_depth(TextureId depth);
    void apply_fsr3(const SceneCapture& scene, Texture& color, Texture& depth, bool reset);
    bool generate_fsr3_frame(GpuImage& with_hud, const PresentFrame& source);
    void restore_fsr3_target();
    bool init_camera_motion();
    bool init_object_motion();
    void refine_scene_motion(GpuImage& color, VkImageView color_view, bool reset);
    bool record_camera_motion(Texture& depth, const float* reprojection);
    void report_camera_motion(Frame& frame);
    // A pass is opened (its targets made, in layout and described) and begun with its first draw: clears before that
    // become the attachments' load operations, and a pass nothing is drawn or cleared in costs nothing.
    bool begin_pass();
    bool writes_depth_stencil() const;  // the next draw may
    void leave_alone();
    void start_pass();   // begun, if it wasn't
    void end_pass();     // ended (the clears it holds done), if it was open
    bool hold_clears();                 // a pass nothing was drawn in: its clears left to the next on those targets
    void clear_held(GpuImage& img);     // done now
    void discard_held_color(GpuImage& img, uint32_t level, uint32_t layer, uint32_t layers);
    void clear_all_held();
    void forget_early(Texture& t);
    void forget_read_hints(TextureId id);
    std::vector<Texture*> held_;  // texture map nodes stay valid until DestroyWork removes their entries
    // Drawn into, then first read in the middle of another pass, which had to end for that: from then on made readable
    // before a pass on those targets (targets_key()) begins. By pass: a target may be drawn into again before another.
    struct ReadLater {
        TextureId id = 0;
        uint64_t pass = 0;
        Texture* texture = nullptr;  // removed before the texture is replaced or destroyed
    };
    std::vector<ReadLater> read_later_;  // sorted by pass, in discovery order within each pass
    struct ReadHintRange {
        uint64_t pass = 0, epoch = 0;
        size_t first = 0, count = 0;
    };
    std::array<ReadHintRange, 32> read_hint_ranges_{};
    uint64_t read_hint_epoch_ = 1;  // offsets into the sorted list change on insertion and erasure
    ReadHintRange read_hint_range(uint64_t pass);
    void learn_read_hint(TextureId id, Texture& texture);
    static uint64_t targets_key(const SetRenderTargets& t);  // never 0
    uint64_t targets_key();
    // What a pass does with its targets: a bit for each colour one written, then these two of the depth and stencil.
    static constexpr uint32_t kDepthWritten = 1u << 8, kDepthTested = 1u << 9;
    uint32_t used_ahead(uint32_t all);
    uint32_t used_by_draw(const Program& program);
    const nx::gpu::ShaderInfo* fragment_stage(ProgramId id) const;
    // The targets the draw about to begin the pass hides altogether, whatever they held, aren't loaded for it.
    // A draw into the pass's first target alone that samples another of its targets where it draws itself (the game's ground
    // shadows, between the scene's objects) reads that one in place, the pass going on, instead of ending it for a pass of
    // its own and beginning it again after: a GPU that draws in tiles stores and loads all of the targets each time. The
    // program to draw it with, whose pipeline is built, or null: drawn as ever. (Everything it depends on is looked at for
    // each draw.) The target has to be in the right layout as the pass begins, so the first such draw is noted
    // (local_targets_), and the passes after it on the same targets are begun so.
    Program* reads_in_place(Program& p, std::vector<TexUse>& uses, VkPrimitiveTopology topology, bool minus_w, uint32_t count,
                            uint32_t first, const uint8_t* indices, uint32_t index_type, int32_t base_vertex);
    Program::InPlace* in_place_variant(Program& p, uint32_t attachment);
    // Whether every vertex of the draw is in front of the camera: between such the place on the screen is even.
    bool in_front(Program& p, const DrawKeyResult& state, uint32_t count, uint32_t first, const uint8_t* indices, uint32_t index_type, int32_t base_vertex);
    struct LocalTarget {
        uint64_t pass = 0;  // targets_key()
        uint32_t slot = 0;
    };
    std::vector<LocalTarget> local_targets_;
    static constexpr uint32_t kNoSlot = UINT32_MAX;
    uint32_t pass_local_ = kNoSlot;  // the open pass's target that may be read in place
    bool pass_reading_ = false;      // it was, and hasn't been drawn into since
    void turn_local(bool reading);   // the barrier between the two
    // What a draw's vertices bring along of what their position is worked out from, by the CPU.
    struct PositionSource {
        static constexpr size_t kMost = 16;
        struct Input {
            const uint8_t* memory = nullptr;  // null: `value` for every vertex
            uint64_t stride = 0, size = 0;
            float value = 0;
        };
        std::array<Input, kMost> inputs;
        std::array<float, 32> uniforms{};
        uint32_t count = 0, first = 0, index_size = 0;
        const uint8_t* indices = nullptr;
        int32_t base_vertex = 0;
        // Of the draw's nth vertex. False: not to be told.
        bool read(uint32_t n, std::array<float, kMost>& to) const;
    };
    bool position_reader(Program& p, const DrawKeyResult& state, uint32_t first, const uint8_t* indices, uint32_t index_size,
                         int32_t base_vertex, PositionSource& r, const PositionCode* code = nullptr);
    // The game's last draw of a frame puts its picture on the window texture, enlarged; the display then draws that on the
    // screen: two draws over every pixel of it, and all of it stored and loaded between them. Where the player asked for it
    // (set_one_step) the display enlarges the game's picture to the window's size itself, and the draw isn't done. It is put off till the present, which comes next; before anything else happens it is done after all.
    struct PutOff {
        Command draw;
        TextureId window = 0, picture = 0;
        bool srgb = false;  // written through an sRGB view
    };
    std::optional<PutOff> put_off_;
    bool putting_off_ = true;  // (false while one put off is done after all)
    bool may_put_off(std::span<const TexUse> uses) const;
    bool put_off(Program& p, const DrawKeyResult& state, const TexUse& u, uint32_t count, uint32_t first, const uint8_t* indices,
                 uint32_t index_size, int32_t base_vertex);
    void draw_put_off();
    bool shows_directly(const Texture& window, TextureId picture) const;
    // The game's picture is then one of shown_, and the target has another image, which is owed what the picture holds
    // (use()) unless the next frame begins by drawing over all of it.
    TextureId lent_ = 0;
    uint32_t lent_from_ = 0;  // in shown_
    bool lend(TextureId picture);
    void give_back();
    DrawKeyResult& drawn_state(Program& p, VkPrimitiveTopology topology, bool minus_w);
    void drop_hidden_loads(Program& p, const struct DrawKeyResult& state, uint32_t count, uint32_t first, const uint8_t* indices,
                           uint32_t index_size, int32_t base_vertex);
    void outside_pass(); // for work on images that aren't its targets: an opened pass not yet begun stays open
    VkRect2D clear_rect();
    bool whole_pass(const VkRect2D& rect) const;  // the open pass's whole area
    void clear_color(const ClearColor& c);
    void clear_depth_stencil(const ClearDepthStencil& c);
    void copy(const CopyTexture& c);
    // False: nothing to show. `may_hold`: a picture that isn't to be shown yet may be left in held_present_.
    bool present(TextureId id, uint64_t ticket, uint64_t flip, Rect crop = {}, bool may_hold = false);
    // A frame handed to the GPU whose picture waits for its time: the game's flip, or the last picture's appearance.
    // The main thread goes on with its loop meanwhile, which reads the controls: asleep in here for most of a refresh, it
    // left the game's next frame the ones from before it.
    struct HeldPresent {
        PresentFrame shown;
        float aspect = 1;
        uint64_t flip = 0, frame = 0, since = 0;  // flip: 0 where the picture isn't shown at the game's
        uint64_t ticket = 0;
        GameTimes game;
        bool own_view = false;
        qilin::host::Enlarged enlarged;  // what the display is to make of it first
    };
    std::optional<HeldPresent> held_present_;
    bool held_due(uint32_t wait_us);
    bool show(const HeldPresent& p);
    void show_held();
    void present_replayed(uint64_t ticket, bool has_image);
    bool pump_may_hold_ = false;
    VkImageView shown_as_it_is(GpuImage& img, const Rect& area);
    VkImageView present_view(GpuImage& img, VkFormat format);
    uint64_t flip_wait_ns_ = 0;  // the last present's wait for its flip (not counted as its work)
    void draw_progress(GpuImage& img);  // the prebuild's bar over a picture (in TRANSFER_DST)

    // Draws (draw.cpp)
    void state(const Command& c);
    void look_ahead();  // the pipelines the rest of the submitted commands want, built by the workers meanwhile
    void draw(uint32_t topology, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance,
              const uint8_t* indices, uint32_t index_type, int32_t base_vertex);
    void bind_draw_vertices(uint32_t streams, bool dummy, uint64_t vertices, uint32_t first_instance, uint32_t instances);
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
        uint32_t level = 0, layer = 0;
    };
    TargetExtent target_view(Texture& texture, TargetView where);  // what a pass draws into (renderer.cpp)
    // The clear triangle over `rect` of one attachment view, only `mask`'s channels written.
    void masked_stencil_clear(uint32_t value, uint32_t mask);
    bool draw_clear(VkImageView view, VkFormat format, VkSampleCountFlagBits samples, Numeric numeric,
                    VkExtent2D extent, VkRect2D rect, const float rgba[4], uint32_t mask);
    void memory_barrier();
    Slice upload_memory(VkDeviceSize size, VkDeviceSize align, bool* host_cached = nullptr);
    // A copy of a little that shaders only read: in the card's own memory if there is room in what the frame has of it.
    // (Nothing on the card may write to it: what it holds is remembered, and not written when it comes again.)
    Slice card_copy(const uint8_t* bytes, VkDeviceSize size, VkDeviceSize align);
    bool card_memory_ = true;  // (false: the device has no such memory, or none to spare)
    // A host-visible buffer of at least `size` from `spare` (no more than twice as large), or a new one (host-cached
    // if `readable`: for what the CPU reads back).
    PoolBuffer spare_buffer(std::vector<PoolBuffer>& spare, VkDeviceSize size, VkBufferUsageFlags usage,
                            bool readable = false);
    PoolBuffer host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readable = false);  // or the process dies
    std::unique_ptr<MemoryPool> memory_;  // images' and buffers' memory (memory_pool.hpp)
    // Upload memory of the textures handed over and not drawn yet, made while they arrive (memory_ahead.hpp).
    std::unique_ptr<MemoryAhead> memory_ahead_;
    VkDeviceSize arriving_ = 0, arriving_told_ = 0;
    uint64_t arrived_at_ = 0;  // the present at which arriving_ last changed
    // The images the game draws into, made while its course loads: each has memory of its own, which the driver takes
    // about half a millisecond for, and a course's first picture asked for all of them.
    std::vector<TextureId> targets_to_make_;
    uint32_t targets_ahead_ = 0;  // made and not used yet
    uint64_t targets_made_ = 0, targets_taken_ = 0;  // TOAD_VK_MEMSTATS
    void make_targets();
    void drop_targets();  // those nothing has used
    GpuImage image_of(const Texture& t, VkFormat format);
    void arrived(Texture& t);
    void ask_ahead();
    // `ours`: a copy in upload memory whatever is kept (the shaders write it, or a view is made of it). `written`: by
    // shaders, the CPU reads it back.
    Slice copy_guest(const uint8_t* memory, uint64_t size, bool ours = false, bool written = false);
    // Buffers kept on the card (kept_buffers.cpp)
    Slice kept_copy(const uint8_t* memory, uint64_t size);
    void keep_queued();
    void drop_kept(KeptBuffer& k);
    void forget_kept();
    KeptBuffers kept_;
    void write_back(const Slice& copy);  // the copy goes back to its guest memory when the frame completes
    void wait_for_guest_writes(const uint8_t* memory, uint64_t size);
    VkBufferView texel_view(const TexUse& u);  // a buffer texture's view of its copy (or a stand-in)
    Slice zeros() const;
    Slice support_buffer(float w, float h, uint32_t alpha_test = 0);  // alpha_test: nx::gpu::alpha_test_word
    // `reach`: how much of it the shader can read (the rest needn't be copied).
    Slice uniform_slice(const Program& p, const ShaderStage& st, uint32_t slot, uint32_t reach = UINT32_MAX);
    Slice storage_slice(Program::StorageLocation location);
    struct TextureHandles {
        const uint64_t* bound = nullptr;
        const uint8_t* uniform = nullptr;
        uint32_t count = 0;
        uint64_t read(uint32_t element) const;
    };
    TextureHandles texture_handles(Program::HandleLocation location, uint32_t elements, bool image) const;
    void resolve_textures(const Program& p, std::vector<TexUse>& uses);
    void set_targets(const SetRenderTargets& targets) {
        // The pass key and pool membership describe the images, independent of the selected views.
        if (targets_.depth != targets.depth || targets_.colors != targets.colors) {
            current_targets_key_ = 0;
            ++targets_epoch_;
        }
        targets_ = targets;
    }
    bool is_target(TextureId id) const;
    int32_t target_location(const TexUse& use);
    bool in_pass(TextureId id) const;  // a target of the open pass, or of the next
    Texture* find_texture(const TexUse& u);
    void prepare_textures(const Program& program, std::vector<TexUse>& uses, bool compute);
    void bind_resources(Program& p, VkPipelineBindPoint point, const std::vector<TexUse>& uses, const Slice& support);
    void append_pool(std::vector<VkDescriptorPool>& pools, uint32_t sets, std::span<const VkDescriptorPoolSize> sizes);
    VkDescriptorSet allocate_set(VkDescriptorSetLayout layout);  // for this frame
    void bind_uniform(const BindUniformBuffer& b) {
        const size_t stage = std::min<size_t>(size_t(b.stage), 5);
        if (b.index < 18 && draw_.uniforms[stage][b.index].bind(b.memory, b.size))
            uniform_binding_changed(stage, b.index + 3);
    }
    void uniform_binding_changed(size_t stage, uint32_t slot) {
        uniform_versions_[Program::uniform_input(stage, slot)] = ++uniform_bindings_epoch_;
    }
    bool bind_uniform_set(Program& p, uint32_t set, const Slice& support, DescriptorBatch& batch);
    VkDescriptorSet kept_set(VkDescriptorSetLayout layout, const std::vector<ResourceBinding>& bindings);
    void write_set(VkDescriptorSet set, const std::vector<ResourceBinding>& bindings);
    VkRect2D scissor_rect(bool lower_left);
    VkViewport draw_viewport(bool lower_left);
    void update_polygon_plan();
    void update_depth_bias_plan();
    void update_line_width();

    // Programs, pipelines, samplers, views (pipeline.cpp)
    Program* program(ProgramId id);  // made: outside nothing (no commands recorded)
    void make_program(Program& p);
    void destroy_program_objects(Program& p);
    // building: none to draw with yet (the draw is skipped).
    VkPipeline graphics_pipeline(Program& p, struct DrawKeyResult& state, bool& building, bool must = false);
    VkPipeline compute_pipeline(Program& p);
    VkSampler sampler(const SamplerDesc& d, float forced = 1.0f);
    void destroy_sampler(VkSampler s);  // (and counts a custom border colour's out)
    VkImageView sample_view(Texture& t, const TextureView& view, uint32_t sampler_type, bool storage);
    VkImageView sample_view(Texture& t, const TexUse& u);  // the pool entry's, if it is still that
    // The format a view of the texture is made in: what the view asks for where the image can show it, else its own.
    VkFormat view_format(const Texture& t, const TextureView& view, bool storage, HostFormat& host);
    void fit_view(Texture& t, const TexUse& u);  // its image opened if that view needs it (outside its passes)
    VkImageView dummy_view(uint32_t sampler_type, bool storage);
    void make_builtins();
    void destroy_pipeline_objects();

    qilin::host::Display& display_;
    qilin::host::Gpu& gpu_;
    const VkDeviceSize guest_copy_alignment_;
    uint64_t recorded_ = 0;        // command buffers begun
    uint64_t trim_at_ = 0;         // the present at which unused images are next looked for
    uint64_t current_targets_key_ = 0;
    uint64_t targets_epoch_ = 1;   // pool entries check target membership again when bindings change
    uint64_t textures_epoch_ = 1;  // another when a texture comes or goes (PoolEntry::found)
    uint64_t uniform_bindings_epoch_ = 1;  // guest uniforms and the inputs to generated uniform banks
    std::array<uint64_t, Program::kUniformSlots * 6> uniform_versions_{};
    uint64_t vertex_bindings_epoch_ = 1;
    uint64_t copies_epoch_ = 1;  // another whenever a guest copy found before may not be the one to read now
    using ImageLimitsKey = std::tuple<VkFormat, VkImageType, VkImageUsageFlags, VkImageCreateFlags>;
    std::map<ImageLimitsKey, std::optional<VkImageFormatProperties>> image_limits_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    std::array<Frame, 3> frames_{};
    PoolBuffer recovery_spare_;  // one completed recovery staging allocation, reusable after its fence
    uint32_t next_frame_ = 0;
    uint32_t pending_buffer_writes_ = 0;  // frame slots whose storage buffer writes still need to be copied back
    Frame* cur_ = nullptr;
    std::vector<Work> replay_work_;  // the empty batch returned to the producers on the next drain
    // The open command buffer: the last work item replayed into it since it was submitted (0: none), since when, and
    // the last item submitted.
    uint64_t open_work_ = 0, open_since_ = 0, cur_ticket_ = 0;
    static constexpr uint64_t kOpenNs = 4'000'000;

    // Where the replay is in the work it goes through (look_ahead()): done once a work item.
    struct Ahead {
        const SubmitWork* work = nullptr;
        size_t stretch = 0, command = 0;
        bool done = false;
    } ahead_;

    bool pass_open_ = false, pass_begun_ = false;
    bool pass_left_ = false;         // begun, and other targets are set since: pass_targets_ are the pass's
    SetRenderTargets pass_targets_;
    uint32_t pass_write_pending_ = 0;  // attachments whose first write has not been recorded
    std::array<Texture*, 9> pass_textures_{};  // valid for occupied slots until end_pass, including while pass_left_
    std::array<uint32_t, 9> pass_write_levels_{}, pass_write_layers_{};  // actual subresource at each slot
    uint32_t pass_base_readback_ = 0;     // CPU-visible colour attachments bound at base mip and layer
    uint32_t pass_kept_ = 0;         // what it leaves alone and so neither loads nor stores (used_ahead()'s bits)
    bool pass_depth_read_ = false;   // its depth target is only read, by the depth test and by shaders
    uint32_t pass_clear_slots_ = 0;  // attachments waiting for a clear as their load operation
    std::array<VkRenderingAttachmentInfo, 8> pass_color_{};
    std::array<VkExtent2D, 9> pass_extents_{};  // of each target's view
    struct TargetLookup {
        TextureId id = 0;
        Texture* texture = nullptr;
        uint64_t epoch = 0;
    };
    std::array<TargetLookup, 9> target_lookups_{};
    VkRenderingAttachmentInfo pass_depth_{}, pass_stencil_{};
    uint32_t pass_used_ = 0;  // colour attachments
    VkImageAspectFlags pass_depth_aspect_ = 0;
    std::vector<VkImageMemoryBarrier2> barriers_;  // queue_barrier's
    uint64_t barrier_batch_ = 1;  // invalidates image indices when the batch is submitted
    size_t partial_barrier_groups_ = 0;
    // Shaders have stored to memory since the last memory barrier: only then has the game's Barrier work to do.
    bool stores_pending_ = false;
    uint64_t image_serial_ = 0;
    uint64_t sampler_stamp_ = 1;     // SamplerEntry::stamp: moves on when a cached sampler may be gone
    uint64_t draw_ids_ = 0;
    double decode_ms_ = 0;    // the renderer's time for textures the card can't sample
    LinearData upload_data_;  // upload()'s, its memory kept for the next
    VkRect2D pass_area_{};
    struct ScissorCache {
        VkExtent2D extent{}, source{};
        VkRect2D rect{};
        bool lower_left = false, valid = false;
    } scissor_cache_;
    struct ViewportCache {
        VkExtent2D extent{}, source{};
        VkViewport viewport{};
        bool lower_left = false, valid = false;
    } viewport_cache_;
    uint32_t pass_format_slots_ = 0;  // occupied colour slots 0..7 and depth at 8
    std::array<VkFormat, 9> pass_formats_{};
    std::array<uint32_t, 9> pass_nvn_{};  // the targets' NVN formats (the pipeline manifest's)
    std::array<Numeric, 8> pass_color_numeric_{};  // the resolved Vulkan colour attachments' clear types
    bool point_size_told_ = false;     // the log told once: a point draw whose size isn't applied
    bool bias_fallback_told_ = false;  // the log told once: polygon offset on a float depth buffer without depth bias control
    uint32_t depth_bias_guest_bits_ = 0;
    DepthBiasUnits depth_bias_plan_{};
    VkSampleCountFlagBits pass_samples_ = VK_SAMPLE_COUNT_1_BIT;
    bool pass_volume_ = false;  // the open pass draws into a 3D texture's slices (drawn once: its draws wait)
    // Scratch reused by draws and dispatches. The driver consumes these during descriptor updates.
    std::vector<TexUse> resolved_textures_;
    // Before image preparation rewrites layouts or substitutes a feedback copy.
    std::vector<TexUse> cached_texture_bindings_;
    std::array<uint32_t, 6> cached_texture_slots_{};
    std::array<uint32_t, 6> cached_image_slots_{};
    uint64_t texture_binding_program_ = 0;  // program generation with the current bound handles and pool entries
    std::vector<VkWriteDescriptorSet> descriptor_writes_;
    std::vector<VkDescriptorBufferInfo> descriptor_buffers_;
    std::vector<VkDescriptorImageInfo> descriptor_images_;
    std::vector<VkBufferView> descriptor_views_;
    std::vector<uint32_t> descriptor_offsets_;
    std::array<std::vector<ResourceBinding>, 4> descriptor_bindings_;
    SetCache set_cache_;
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
    // Its images or pipelines refused (short graphics memory): the picture without it until this present, not asked for
    // again at every frame.
    static constexpr uint64_t kFsr3Rest = 600;
    uint64_t fsr3_rest_until_ = 0, fsr3_fg_rest_until_ = 0;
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
    GpuImage copy_staging_;          // reused by ordered transfers on the renderer's queue
    uint64_t copy_staging_used_ = 0;  // recorded command buffer owning the last use
    std::unordered_map<TextureId, Texture> feedback_copies_;  // by target: what draws sampling their target read
    Texture* feedback_copy(TextureId id, Texture& source);
    // A draw that samples its target, without a copy where that can be. A target of one level: the image it was drawn into
    // is read and another drawn into. What the draw leaves uncovered is owed to the new image
    // (settle(), before the pass begins); after a triangle over all of it (drop_hidden_loads) nothing is.
    Texture* turn_over(const TexUse& u, Texture& source);
    void settle();
    TextureId owed_ = 0;
    bool owed_shown_ = false;  // by the picture on the screen (lent_), not by the feedback copy
    // One of several levels, and the sampler reaches another one: those stay readable while one is drawn into.
    std::optional<TextureView> other_levels(const TexUse& u, const Program& p, const Texture& source, uint32_t slot);
    uint32_t split_targets_ = 0;  // colour slots whose other mips are sampled by the draw
    struct SplitMip {
        VkImage image = VK_NULL_HANDLE;
        uint32_t level = 0;
        uint32_t slot = 0;  // the image's entry in pass_textures_ until end_pass()
    };
    std::array<SplitMip, 8> pass_splits_{};
    size_t pass_split_count_ = 0;
    void split_levels(GpuImage& img, uint32_t level, uint32_t slot);
    void join_levels();
    void note_mip_barrier(GpuImage& img, uint32_t levels);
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
    VkCullModeFlags polygon_cull_ = VK_CULL_MODE_NONE;
    VkFrontFace polygon_front_ = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    bool polygon_bias_ = false;
    float device_line_width_ = 1.0f;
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
    bool copy_presents_ = false;  // TOAD_PRESENT_COPY=1
    bool tiles_ = false;  // the GPU may draw in tiles: what a pass needn't store is looked for
    PresentFrame last_shown_;
    qilin::host::Enlarged last_enlarged_;
    std::unique_ptr<FrameTiming> timing_;  // TOAD_GPU_TIMING
    std::unique_ptr<PassTiming> passes_;   // TOAD_GPU_PASSES

    // pipeline.cpp's objects
    void keep_unreplayed(std::vector<Work>& work, size_t at, uint64_t ticket);
    void keep_state(const SubmitWork& s);
    bool lost_ = false;
    std::unordered_map<ProgramId, Program> programs_;
    ProgramId last_program_id_ = 0;
    Program* last_program_ = nullptr;  // repeated draws, cleared when that entry is replaced
    uint64_t program_generation_ = 0;
    // Modules, layouts, pipelines and the disk cache (pipeline_store.hpp); the dynamic state the command buffer holds.
    std::unique_ptr<PipelineStore> store_;
    DynamicStates dyn_;
    SamplerCache samplers_;  // by desc and anisotropy override
    // The samplers alive (cached or retired) with a custom border colour: at most Gpu::max_custom_border_samplers.
    std::set<VkSampler> custom_border_samplers_;
    std::unordered_map<uint64_t, std::vector<PoolEntry>> texture_pools_;
    std::unordered_map<uint64_t, std::vector<SamplerEntry>> sampler_pools_;
    PoolSelection<PoolEntry> selected_texture_pool_;
    PoolSelection<SamplerEntry> selected_sampler_pool_;
    GpuImage dummy_1d_, dummy_2d_, dummy_3d_;
    GpuImage::Views dummy_views_;  // by sampler type and storage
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
