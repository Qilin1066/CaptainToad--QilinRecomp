#pragma once
// The renderer: replays the game's NVN command lists on the host GPU (qilin::host's Vulkan device) and shows its
// window textures. The NVN layer (runtime/src/nvn, guest-facing) records; this library (runtime/render, target
// toad_render, namespace nx::render) owns every Vulkan object. No nx::CPU here: plain values and host pointers.
//
// Threads: the game's threads call the Recorder side (any thread, the renderer locks); the program's main thread
// owns the Display and calls Renderer::pump() in its loop, which replays what was submitted, in order, and presents.
#include <array>
#include <cstdint>

#include <nx/scene_capture.hpp>
#include <memory>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

#include "nx/gpu/shader.hpp"

namespace qilin::host {
class Display;
}

namespace nx::render {

// ---- resources --------------------------------------------------------------------------------------------------
// Identified by the guest object's address (an NVNtexture*, NVNsampler*): stable for the object's lifetime.
using TextureId = uint64_t;

enum class Dim : uint8_t { D1, D2, D3, D1Array, D2Array, Cube, CubeArray, D2Multisample, D2MultisampleArray, Buffer, Rectangle };

struct TextureDesc {
    uint32_t nvn_format = 0;   // NVNformat; the renderer maps it to Vulkan (the gpu library's vk_format)
    Dim dim = Dim::D2;
    uint32_t width = 1, height = 1, depth = 1;  // depth: layers for arrays
    uint32_t levels = 1, samples = 1;
    // Where the texels live in guest memory (= host memory) and how: block linear (Maxwell tiling) unless stride.
    const uint8_t* memory = nullptr;
    uint64_t storage_size = 0;
    uint32_t stride = 0;              // linear (pitch) textures: bytes per row; 0: block linear
    uint32_t block_height_log2 = 0;   // GOBs per block, for level 0
    bool render_target = false;       // the game draws into it (colour or depth)
    bool window = false;              // one of a window's textures (presented)
    // Its memory is in a pool the CPU can read: what the GPU writes into it (level 0, layer 0) is copied back into
    // that memory as the frame's work completes, as on the console, where the game reads it (agl's occlusion
    // renderer draws its visibility into a 1x1 target and reads the texel). Colour formats the image holds as the
    // guest stores them, up to kCpuVisibleMaxBytes; others stay on the GPU.
    bool cpu_visible = false;
};
// The targets the game reads back are tiny (1x1, 2x1, 128x1); its full-screen targets (1280x720, 1920x1080) sit in
// CPU-visible pools too but aren't read, and copying them would cost megabytes a frame.
inline constexpr uint64_t kCpuVisibleMaxBytes = 64u << 10;

// Again for an id that exists: replaces that texture (a texture initialized again, a window's announced again).
void create_texture(TextureId id, const TextureDesc& desc);
void destroy_texture(TextureId id);
// The game wrote texels into the texture's memory (nvnTextureWriteTexels, a copy into its pool): upload them before
// the next replayed use.
void texture_written(TextureId id);

// ---- programs, texture and sampler pools -------------------------------------------------------------------------
// NVN state crosses as NVN's own enum numbers (uint32_t, named in the comments); the renderer maps them to Vulkan.
using ProgramId = uint64_t;  // NVNprogram*
using Stage = nx::gpu::Stage;

struct ShaderStage {
    const nx::gpu::ShaderInfo* info = nullptr;  // from the shader pack (translate_shader); null: not found
    const uint8_t* code = nullptr;              // the stage's code block (c[1] is inside it, at info->constant_offset)
};
// Again for an id that exists: replaces that program (SetShaders again). Draws with a program any of whose stages has
// no info draw nothing.
void create_program(ProgramId id, std::span<const ShaderStage> stages);
void destroy_program(ProgramId id);

// NVNtextureView, resolved: what a pool entry shows of its texture.
struct TextureView {
    uint32_t nvn_format = 0;  // 0: the texture's own
    uint32_t base_level = 0, levels = 0;  // levels 0: all from base_level
    uint32_t base_layer = 0, layers = 0;  // layers 0: all from base_layer
    uint8_t swizzle[4]{2, 3, 4, 5};       // NVNtextureSwizzle: ZERO 0, ONE 1, R 2, G 3, B 4, A 5
};
// NVNsamplerBuilder's state, NVN values.
struct SamplerDesc {
    uint32_t min_filter = 0;   // NEAREST 0, LINEAR 1, NEAREST_MIPMAP_NEAREST 2, LINEAR_MIPMAP_NEAREST 3,
                               // NEAREST_MIPMAP_LINEAR 4, LINEAR_MIPMAP_LINEAR 5
    uint32_t mag_filter = 0;   // NEAREST 0, LINEAR 1
    uint32_t wrap_s = 0, wrap_t = 0, wrap_r = 0;  // CLAMP 0, REPEAT 1, MIRROR_CLAMP 2, MIRROR_CLAMP_TO_EDGE 3,
                                                   // MIRROR_CLAMP_TO_BORDER 4, CLAMP_TO_BORDER 5, MIRRORED_REPEAT 6,
                                                   // CLAMP_TO_EDGE 7
    uint32_t compare_mode = 0;  // NONE 0, COMPARE_R_TO_TEXTURE 1
    uint32_t compare_func = 8;  // NEVER 1, LESS 2, EQUAL 3, LEQUAL 4, GREATER 5, NOTEQUAL 6, GEQUAL 7, ALWAYS 8
    uint32_t reduction = 0;     // AVERAGE 0, MIN 1, MAX 2
    float min_lod = 0, max_lod = 1000, lod_bias = 0, max_anisotropy = 1;
    float border[4]{};
};
// nvnTexturePoolRegisterTexture / nvnSamplerPoolRegisterSampler(Builder): entry `index` of the pool (the
// NVNtexturePool* / NVNsamplerPool*), in order with what is submitted.
void register_texture(uint64_t pool, uint32_t index, TextureId texture, const TextureView& view);
void register_sampler(uint64_t pool, uint32_t index, const SamplerDesc& sampler);
// GPU addresses the renderer finds in memory (storage buffer addresses in uniform buffers): to host pointers, null when
// unmapped. Set once by the NVN layer; called on the main thread.
void set_address_resolver(const uint8_t* (*resolve)(uint64_t gpu_address));

// Device-wide modes (nvnDeviceSetWindowOriginMode, nvnDeviceSetDepthMode): LOWER_LEFT 0 / UPPER_LEFT 1;
// NEAR_IS_MINUS_W 0 (clip depth -1..1, the default) / NEAR_IS_ZERO 1.
void set_window_origin(uint32_t nvn_mode);
void set_depth_mode(uint32_t nvn_mode);

// ---- commands ---------------------------------------------------------------------------------------------------
struct Rect {
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
};
// The subresource and format a pass draws through. Zero selects the texture's base level, layer or format.
struct TargetView {
    uint32_t level = 0, layer = 0, nvn_format = 0;
    bool operator==(const TargetView&) const = default;
};
struct SetRenderTargets {
    std::vector<TextureId> colors;  // 0 for an unused slot
    TextureId depth = 0;
    std::array<TargetView, 9> views{};  // colour slots 0..7, then the depth target
};
struct ClearColor {
    uint32_t index = 0;   // colour target slot
    float rgba[4]{};
    uint32_t mask = 0xF;  // channels
};
struct ClearDepthStencil {
    float depth = 1;
    bool clear_depth = true;
    uint32_t stencil = 0, stencil_mask = 0;
};
struct SetViewport {
    float x = 0, y = 0, w = 0, h = 0;
};
struct SetScissor {
    Rect rect;
};
struct CopyTexture {
    TextureId src, dst;
    uint32_t src_level, dst_level;
    Rect src_rect, dst_rect;  // x/y and w/h
    // The regions' z and depth: array layers (of an array texture) or slices (of a 3D one).
    uint32_t src_z = 0, src_depth = 1, dst_z = 0, dst_depth = 1;
    uint32_t flags = 0;  // NVNcopyFlags: bit 0 a linear filter for a scaled copy
};

// -- programs and resources --
struct BindProgram {
    ProgramId program = 0;
};
// Constant bank c[3 + index] of a stage.
struct BindUniformBuffer {
    Stage stage = Stage::vertex;
    uint32_t index = 0;
    const uint8_t* memory = nullptr;
    uint64_t size = 0;
};
struct BindStorageBuffer {
    Stage stage = Stage::vertex;
    uint32_t index = 0;
    uint8_t* memory = nullptr;
    uint64_t size = 0;
};
// nvnCommandBufferUpdateUniformBuffer: written into guest memory at its place in the replay, as the GPU would.
struct UpdateUniformBuffer {
    uint8_t* memory = nullptr;
    std::vector<uint8_t> data;
};
struct SetTexturePool {
    uint64_t pool = 0;
};
struct SetSamplerPool {
    uint64_t pool = 0;
};
// NVNtextureHandle / NVNimageHandle: texture index | sampler index << 20, in the current pools.
struct BindTexture {
    Stage stage = Stage::vertex;
    uint32_t index = 0;
    uint64_t handle = 0;
};
struct BindImage {
    Stage stage = Stage::vertex;
    uint32_t index = 0;
    uint64_t handle = 0;
};

// -- vertex input --
struct BindVertexBuffer {
    uint32_t index = 0;  // stream
    const uint8_t* memory = nullptr;
    uint64_t size = 0;
};
struct VertexAttrib {
    uint32_t nvn_format = 0;  // NVNformat (the vertex ones included); 0: the location is unused
    uint32_t stream = 0, offset = 0;
};
struct SetVertexAttribs {
    std::vector<VertexAttrib> attribs;  // by location
};
struct VertexStream {
    uint32_t stride = 0, divisor = 0;  // divisor 0: per vertex; n: per n instances
};
struct SetVertexStreams {
    std::vector<VertexStream> streams;
};

// -- fixed-function state (NVN state objects as values) --
// NVNblendState for one target. Factors: ZERO 1, ONE 2, SRC_COLOR 3, ONE_MINUS_SRC_COLOR 4, SRC_ALPHA 5,
// ONE_MINUS_SRC_ALPHA 6, DST_ALPHA 7, ONE_MINUS_DST_ALPHA 8, DST_COLOR 9, ONE_MINUS_DST_COLOR 10,
// SRC_ALPHA_SATURATE 11, SRC1_COLOR 0x10 .. ONE_MINUS_SRC1_ALPHA 0x13, CONSTANT_COLOR 0x61 .. ONE_MINUS_CONSTANT_ALPHA
// 0x64. Equations: ADD 1, SUBTRACT 2, REVERSE_SUBTRACT 3, MIN 4, MAX 5.
struct SetBlend {
    uint32_t target = 0;
    uint32_t src_rgb = 2, dst_rgb = 1, src_alpha = 2, dst_alpha = 1;
    uint32_t eq_rgb = 1, eq_alpha = 1;
};
// NVNcolorState. Logic ops: CLEAR 0 .. SET 15 (GL order less 0x1500).
struct SetColorState {
    uint32_t blend_enable = 0;  // bit per target
    bool logic_op_enable = false;
    uint32_t logic_op = 3;      // COPY
    // NVNalphaFunc (NEVER 1 .. ALWAYS 8): target 0's alpha against the SetAlphaRef value; a failing fragment is
    // discarded (by the translated fragment shaders, through the support buffer).
    uint32_t alpha_func = 8;
};
// NVNchannelMaskState: 4 bits (r, g, b, a) per target, target n at bits 4n.
struct SetChannelMasks {
    uint32_t masks = 0xFFFFFFFF;
};
// NVNdepthStencilState. Functions: NEVER 1, LESS 2, EQUAL 3, LEQUAL 4, GREATER 5, NOTEQUAL 6, GEQUAL 7, ALWAYS 8.
// Stencil ops: KEEP 1, ZERO 2, REPLACE 3, INCR 4, DECR 5, INVERT 6, INCR_WRAP 7, DECR_WRAP 8.
struct StencilFace {
    uint32_t fail = 1, depth_fail = 1, pass = 1, func = 8;
};
struct SetDepthStencil {
    bool depth_test = false, depth_write = true;
    uint32_t depth_func = 2;
    bool stencil_test = false;
    StencilFace front, back;
};
// NVNpolygonState. Cull: NONE 0, FRONT 1, BACK 2, FRONT_AND_BACK 3. Front face: CW 0, CCW 1. Polygon mode: POINT 0,
// LINE 1, FILL 2. Offset enables: bit 0 point, 1 line, 2 fill.
struct SetPolygon {
    uint32_t cull = 0, front_face = 1, mode = 2, offset_enables = 0;
};
// NVNmultisampleState.
struct SetMultisample {
    uint32_t samples = 1;
    bool alpha_to_coverage = false;
};
struct SetBlendColor {
    float rgba[4]{};
};
struct SetDepthBias {
    float factor = 0, units = 0, clamp = 0;
};
struct StencilValues {
    uint32_t ref = 0, value_mask = 0xFF, write_mask = 0xFF;
};
struct SetStencilValues {
    StencilValues front, back;
};
struct SetLineWidth {
    float width = 1;
};
struct SetPointSize {
    float size = 1;
};
struct SetDepthRange {
    float near_z = 0, far_z = 1;
};
struct SetPrimitiveRestart {
    bool enable = false;
    uint32_t index = 0xFFFFFFFF;
};
// nvnCommandBufferSetDepthClamp: depth clamped to the depth range instead of primitives clipped at near and far.
// agl's shadow maps turn it on so casters in front of the light's near plane still cast.
struct SetDepthClamp {
    bool enable = false;
};
// nvnCommandBufferSetRasterizerDiscard: primitives go no further than the vertex stages.
struct SetRasterizerDiscard {
    bool enable = false;
};
// nvnCommandBufferSetAlphaRef: the alpha test's reference (SetColorState::alpha_func).
struct SetAlphaRef {
    float ref = 0;
};

// -- draws and compute --
// NVNdrawPrimitive: POINTS 0, LINES 1, LINE_LOOP 2, LINE_STRIP 3, TRIANGLES 4, TRIANGLE_STRIP 5, TRIANGLE_FAN 6,
// QUADS 7, ... NVNindexType: UNSIGNED_BYTE 0, UNSIGNED_SHORT 1, UNSIGNED_INT 2.
struct Draw {
    uint32_t topology = 4;
    uint32_t first = 0, count = 0;
    uint32_t first_instance = 0, instances = 1;
};
struct DrawIndexed {
    uint32_t topology = 4, index_type = 1;
    const uint8_t* indices = nullptr;  // the index buffer at its first index used
    uint64_t size = 0;                 // bytes there
    int32_t base_vertex = 0;
    uint32_t count = 0;
    uint32_t first_instance = 0, instances = 1;
};
// Arguments read on the CPU as the replay reaches them: {count, instances, first, first_instance} (u32 each), and for
// DrawIndexedIndirect {count, instances, first index, base vertex, first_instance}.
struct DrawIndirect {
    uint32_t topology = 4;
    const uint8_t* args = nullptr;
    uint32_t draws = 1, stride = 16;
};
struct DrawIndexedIndirect {
    uint32_t topology = 4, index_type = 1;
    const uint8_t* indices = nullptr;  // the index buffer's start
    uint64_t size = 0;
    const uint8_t* args = nullptr;
    uint32_t draws = 1, stride = 20;
};
struct Dispatch {
    uint32_t x = 1, y = 1, z = 1;
};
struct DispatchIndirect {
    const uint8_t* args = nullptr;  // {x, y, z} u32
};
// nvnCommandBufferBarrier: the renderer orders everything anyway; kept for the record.
struct Barrier {
    uint32_t flags = 0;
};
// nvnCommandBufferClearTexture / ClearTexturei / ClearTextureui (cmd, const NVNtexture*, const NVNtextureView*,
// const NVNcopyRegion*, color, mask): a region of one level of a colour texture, outside any pass. The rect is in
// the level's texels, y down (no window origin), clipped to the level.
struct ClearTexture {
    TextureId texture = 0;
    uint32_t level = 0;              // the view's base level (0 without a view)
    uint32_t layer = 0, layers = 1;  // the region's z and depth (array layers)
    Rect rect{0, 0, 0, 0};           // the region's x, y, width, height
    uint32_t kind = 0;               // 0 float (ClearTexture), 1 int (ClearTexturei), 2 uint (ClearTextureui)
    uint32_t value[4]{};             // the colour's words as given (float bits for kind 0)
    uint32_t mask = 0xF;             // NVNclearColorMask: r 1, g 2, b 4, a 8
};

struct SceneDepth {
    TextureId texture = 0;
};

using Command = std::variant<SetRenderTargets, ClearColor, ClearDepthStencil, SetViewport, SetScissor, CopyTexture,
                             BindProgram, BindUniformBuffer, BindStorageBuffer, UpdateUniformBuffer, SetTexturePool,
                             SetSamplerPool, BindTexture, BindImage, BindVertexBuffer, SetVertexAttribs,
                             SetVertexStreams, SetBlend, SetColorState, SetChannelMasks, SetDepthStencil, SetPolygon,
                             SetMultisample, SetBlendColor, SetDepthBias, SetStencilValues, SetLineWidth, SetPointSize,
                             SetDepthRange, SetPrimitiveRestart, Draw, DrawIndexed, DrawIndirect, DrawIndexedIndirect,
                             Dispatch, DispatchIndirect, Barrier, ClearTexture, SetDepthClamp, SetRasterizerDiscard,
                             SetAlphaRef, SceneCapture, SceneDepth>;

// nvnCommandBufferReportCounter: an NVNcounterData (16 bytes: the counter, then the GPU timestamp) the NVN layer
// writes to guest memory when the list is submitted. The renderer leaves them alone.
struct CounterReport {
    uint32_t type = 0;
    uint8_t* data = nullptr;
};

struct CommandList {
    std::vector<Command> commands;
    std::vector<CounterReport> counters;
};

// nvnQueueSubmitCommands: the lists in order. A list may be submitted many times; the caller passes it each time.
void submit(std::span<const std::shared_ptr<const CommandList>> lists);
void submit(std::vector<std::shared_ptr<const CommandList>>&& lists);
// nvnQueuePresentTexture: show that texture (one of a window's) after everything submitted before. A game thread
// waits here while it is more than frames ahead (set_frames_ahead; kFramesAhead until set) presents ahead of the
// main thread's replay.
// `flip`: when the frame is to be shown (nx::pacing's steady-clock nanoseconds, its flip), 0 for as soon as it is drawn.
// `crop`: the part of the texture shown (nvnWindowSetCrop), from its top-left corner; w or h 0: the whole texture.
inline constexpr uint64_t kFramesAhead = 2;
void present(TextureId texture, uint64_t flip = 0, Rect crop = {});
// The host's display doesn't pace the frames itself (vsync off, or a variable refresh): each goes to it at its flip,
// not as soon as it is drawn, so the frames are evenly spaced whatever each took to make. Off until set.
void set_present_at_flip(bool on);
// The game went on from its present at `ns` (after its flip): TOAD_GPU_TIMING's flip_ms is the time between two.
void flipped(uint64_t ns);
// How many presents a game thread may run ahead of the replay: 1 for low latency (or without vsync), 2 with FIFO
// vsync. Clamped to 1..3; takes effect at the next present.
void set_frames_ahead(uint32_t frames);
// Anisotropic filtering for the game's mipmapped textures (the settings' anisotropic_filtering): 1 keeps each
// sampler's own; 2..16 raises theirs to it (never lowers; clamped to the device's limit; depth-compare samplers keep
// theirs). Samplers made from then on; any thread. The present path's hooks are in present.hpp.
void set_anisotropy(float max_anisotropy);
// nvnQueueFinish / sync waits: returns once everything submitted so far has been replayed on the GPU.
void finish();
// A point in the work handed over so far (nvnQueueFenceSync), and the wait for it (nvnSyncWait): returns once
// everything submitted before fence() was called has been replayed on the GPU, not what came after.
uint64_t fence();
void finish_to(uint64_t point);
// How many presents have been shown (for frame pacing and the vsync event).
uint64_t presented();

struct PresentStatus {
    uint64_t number = 0;  // includes presents the renderer could not turn into a picture
    bool has_image = false;
};
PresentStatus last_present();

struct Screenshot {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};
// Main thread. Reads the last game image after its post-processing and before the display adds overlays.
Screenshot screenshot();
// Main thread. The next frame starts a new interval after gameplay was paused.
void break_timing_interval();

// ---- the main thread --------------------------------------------------------------------------------------------
// Takes the display the program made (window, Vulkan device, queue).
void attach(qilin::host::Display& display, std::string_view timing = {});
// Replays what was submitted and presents; returns at once when there is nothing to do. Main thread only.
void pump();
// pump(), after waiting up to `max_wait_us` microseconds for something to do (work submitted, or GPU work finishing
// that a finish() is waiting on): for a main loop that would otherwise spin. Main thread only.
void pump_wait(uint32_t max_wait_us);
// At shutdown, before the display is destroyed (main thread): waits for the GPU and destroys every Vulkan object the
// renderer made. Textures keep their descriptions and are made again after another attach. Threads waiting in
// finish() or present() return.
void detach();

}  // namespace nx::render
