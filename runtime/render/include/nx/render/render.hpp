#pragma once
// The renderer: replays the game's NVN command lists on the host GPU (qilin::host's Vulkan device) and shows its
// window textures. The NVN layer (runtime/src/nvn, guest-facing) records; this library (runtime/render, target
// toad_render, namespace nx::render) owns every Vulkan object. No nx::CPU here: plain values and host pointers.
//
// Threads: the game's threads call the Recorder side (any thread, the renderer locks); the program's main thread
// owns the Display and calls Renderer::pump() in its loop, which replays what was submitted, in order, and presents.
#include <cstdint>
#include <memory>
#include <span>
#include <variant>
#include <vector>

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
};

// Again for an id that exists: replaces that texture (a texture initialized again, a window's announced again).
void create_texture(TextureId id, const TextureDesc& desc);
void destroy_texture(TextureId id);
// The game wrote texels into the texture's memory (nvnTextureWriteTexels, a copy into its pool): upload them before
// the next replayed use.
void texture_written(TextureId id);

// ---- commands ---------------------------------------------------------------------------------------------------
struct Rect {
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
};
struct SetRenderTargets {
    std::vector<TextureId> colors;  // 0 for an unused slot
    TextureId depth = 0;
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
    float x, y, w, h;
};
struct SetScissor {
    Rect rect;
};
struct CopyTexture {
    TextureId src, dst;
    uint32_t src_level, dst_level;
    Rect src_rect, dst_rect;  // x/y and w/h; z ranges come later
};
// Draws arrive in step 3 (pipelines from the gpu library); until then the NVN layer records none.
using Command = std::variant<SetRenderTargets, ClearColor, ClearDepthStencil, SetViewport, SetScissor, CopyTexture>;

struct CommandList {
    std::vector<Command> commands;
};

// nvnQueueSubmitCommands: the lists in order. A list may be submitted many times; the caller passes it each time.
void submit(std::span<const std::shared_ptr<const CommandList>> lists);
// nvnQueuePresentTexture: show that texture (one of a window's) after everything submitted before. A game thread
// waits here while it is more than kFramesAhead presents ahead of the main thread's replay.
inline constexpr uint64_t kFramesAhead = 2;
void present(TextureId texture);
// nvnQueueFinish / sync waits: returns once everything submitted so far has been replayed on the GPU.
void finish();
// How many presents have been shown (for frame pacing and the vsync event).
uint64_t presented();

// ---- the main thread --------------------------------------------------------------------------------------------
// Takes the display the program made (window, Vulkan device, queue).
void attach(qilin::host::Display& display);
// Replays what was submitted and presents; returns at once when there is nothing to do. Main thread only.
void pump();
// At shutdown, before the display is destroyed (main thread): waits for the GPU and destroys every Vulkan object the
// renderer made. Textures keep their descriptions and are made again after another attach. Threads waiting in
// finish() or present() return.
void detach();

}  // namespace nx::render
