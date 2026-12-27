// Vulkan 1.3: the instance, the one device we draw with, and small helpers.
//
// The baseline (docs/roadmap-and-design-targets.md, "Vulkan baseline"): 1.3
// core, and of its optional features only what Mesa's v3dv driver gives a
// Raspberry Pi 4. Anything required is checked when the device is created, and
// a missing piece stops the program with its name: there are no fallbacks.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <volk.h>
#if defined(__APPLE__)
#include <vulkan/vulkan_beta.h>  // VK_KHR_portability_subset
#endif

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

[[noreturn]] void die(const char* format, ...);
void check(VkResult r, const char* what);  // dies with the call's name and the error, by name
// The graphics device is gone (the driver stopped or reset the GPU), or can't be drawn on as it is: a call failed (no
// memory, most of all), the GPU doesn't get done, the window's surface is lost for good. check() and give_up_drawing()
// throw it on a thread that asked for it, and only there: whoever draws can make everything again on a new device
// (Display::renew_device). Elsewhere they die.
struct DeviceLost {
    const char* call;  // the Vulkan call that said so
    VkResult result = VK_ERROR_DEVICE_LOST;
    std::string why{};  // give_up_drawing's text; empty: `call` and `result` say it
};
bool throw_lost(bool on);  // for the calling thread; what it was before
#if defined(__GNUC__) || defined(__clang__)
[[gnu::format(printf, 2, 3)]]
#endif
[[noreturn]] void give_up_drawing(const char* call, const char* format, ...);
[[noreturn]] void die_of(const DeviceLost& lost);  // with the words it would have died with where nobody catches it
std::string describe(const DeviceLost& lost);      // the same, for the log
// (Tests.) The next queue_submit answers with `result`, without submitting.
void lose_next_submit(VkResult result = VK_ERROR_DEVICE_LOST);
const char* result_name(VkResult r);       // "VK_ERROR_DEVICE_LOST", or "an unknown result"
// Where die's message goes instead of only stderr: the program's own fatal
// path (its log), which doesn't return. Unset, die writes to stderr and exits.
void set_fatal_handler(void (*handler)(const char* message));
// Where note's lines go (the program's log), one by one; unset, to stderr. No newline at the end.
void set_log_handler(void (*handler)(const char* line));
#if defined(__GNUC__) || defined(__clang__)
[[gnu::format(printf, 1, 2)]]
#endif
void note(const char* format, ...);
// Waits for a fence the program submitted, as vkWaitForFences with no time limit would, but a GPU that never finishes
// is said: in the log after 5 s, and after 30 s the program stops with a message naming the wait (`what`) and what to
// do (a hung driver, or a Vulkan layer of another program's that holds the queue), instead of a window that never
// changes again (or it is thrown as DeviceLost, as check does). A device lost ends it at once.
void wait_fence(VkDevice device, VkFence fence, const char* what);
// The same limits for a wait that is made in slices of its own: call with the whole seconds waited so far, once each.
void fence_waited(unsigned seconds, const char* what);

namespace detail {
inline constexpr VkQueueFlags kGraphicsCompute = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;

struct RequiredVulkan13Feature {
    const char* name;
    VkBool32 VkPhysicalDeviceVulkan13Features::* flag;
};
inline constexpr RequiredVulkan13Feature kRequiredVulkan13Features[] = {
    {"dynamic rendering", &VkPhysicalDeviceVulkan13Features::dynamicRendering},
    {"synchronization2", &VkPhysicalDeviceVulkan13Features::synchronization2},
};

inline const char* missing_vulkan13_feature(const VkPhysicalDeviceVulkan13Features& features) {
    for (const auto& feature : kRequiredVulkan13Features)
        if (!(features.*feature.flag)) return feature.name;
    return nullptr;
}

// A driver's list can grow between counting and filling it. Discard partial
// results and give persistently changing lists a bounded failure path.
template <typename T, typename Query>
VkResult enumerate(std::vector<T>& entries, Query query) {
    std::vector<T> pending;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint32_t count = 0;
        const auto counted = query(&count, nullptr);
        if (counted != VK_SUCCESS) return counted;
        pending.resize(count);
        if (count != 0) {
            const auto result = query(&count, pending.data());
            if (result == VK_INCOMPLETE) continue;
            if (result != VK_SUCCESS) return result;
            if (count > pending.size()) return VK_ERROR_INITIALIZATION_FAILED;
            pending.resize(count);
        }
        entries.swap(pending);
        return VK_SUCCESS;
    }
    return VK_INCOMPLETE;
}
}  // namespace detail

struct Gpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;  // graphics, compute, transfer and (with a surface) present
    uint32_t family = 0;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};
    std::string name;
    // Optional features, enabled where the device has them (the renderer
    // approximates without them, and says so once): GX's logic ops, its line
    // widths and its point sizes.
    bool logic_op = false, wide_lines = false, large_points = false;
    float max_line_width = 1.0f, max_point_size = 1.0f;
    // Depth clamp instead of clipping at near and far (console shadow-map passes use it).
    bool depth_clamp = false;
    bool depth_bias_clamp = false;  // depthBiasClamp: a polygon offset clamp other than 0 is valid
    bool load_none = false;  // VK_ATTACHMENT_LOAD_OP_NONE (VK_KHR/EXT_load_store_op_none; the store operation is Vulkan 1.3's)
    // VK_KHR_dynamic_rendering_local_read: a shader may read its own pixel of the pass's targets (as input attachments, in the
    // layout RENDERING_LOCAL_READ), and memory barriers may stand in a pass. QILIN_NO_LOCAL_READ=1: off.
    bool local_read = false;
    // Whether it draws in tiles, as a phone's does: what a pass loads and stores costs it more than what it draws. (Told by its
    // not being a card of its own, nor the part of a processor by AMD, Intel or NVIDIA: those keep their targets in memory.)
    bool draws_in_tiles() const {
        const uint32_t maker = properties.vendorID;
        return properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && maker != 0x1002 && maker != 0x8086 && maker != 0x10DE;
    }
    // VK_EXT_depth_bias_control's forced UNORM representation: a polygon offset's constant counted in steps of 2^-24 on
    // a float depth attachment too (where the console's 24-bit depth falls back to D32_SFLOAT), instead of steps
    // that follow each primitive's depth exponent (half the console's below 0.5, a quarter below 0.25...).
    // depth_bias_exact: exactly that step (otherwise up to twice it). QILIN_NO_DEPTH_BIAS_CONTROL=1: off.
    bool depth_bias_unorm = false, depth_bias_exact = false;
    // VK_EXT_custom_border_color (with customBorderColorWithoutFormat): samplers with any border colour, at most
    // max_custom_border_samplers of them alive at once. QILIN_NO_CUSTOM_BORDER=1: off.
    bool custom_border_color = false;
    uint32_t max_custom_border_samplers = 0;
    bool sampler_minmax = false;    // samplerFilterMinmax: samplers that filter to the minimum or maximum
    // VK_KHR_present_id + VK_KHR_present_wait: the display can wait until a
    // frame is on screen, to keep at most one queued behind it (latency).
    bool present_wait = false;
    // VK_EXT_swapchain_maintenance1: a fence for each present, signalled once the presentation
    // engine is done with what it waits on (the display destroys those only then).
    bool present_fences = false;
    // VK_EXT_extended_dynamic_state3's blend enable, equation and write mask:
    // one pipeline serves every blend state, set per draw instead of compiled
    // in (no pipeline to build when the game uses a new one). dynamic_logic:
    // the logic op too (with VK_EXT_extended_dynamic_state2's). QILIN_NO_DYNAMIC_BLEND=1: off.
    bool dynamic_blend = false, dynamic_logic = false;
    // VK_EXT_extended_dynamic_state3's other states set per draw: the polygon mode (with fill_mode_non_solid), alpha
    // to coverage, clip space depth -1..1 (with depth_clip_control); and dynamicPrimitiveTopologyUnrestricted, any
    // topology with a pipeline made for another class. QILIN_NO_DYNAMIC_STATE3=1: all of them off, the blend too.
    bool dynamic_polygon_mode = false, dynamic_alpha_to_coverage = false, dynamic_clip_negative_one = false,
         dynamic_topology_unrestricted = false;
    // VK_EXT_vertex_input_dynamic_state: the vertex attributes and bindings set per draw.
    // QILIN_NO_VERTEX_INPUT_DYNAMIC=1: off.
    bool dynamic_vertex_input = false;
    // Compressed texture formats the device samples (textureCompressionBC, textureCompressionASTC_LDR), enabled
    // where it has them.
    bool bc = false, astc_ldr = false;
    // Further optional features, enabled where the device has them: geometry shaders, point and line polygon
    // modes (fillModeNonSolid), shader stores in the vertex stages and the fragment stage, a blend state per colour
    // target (independentBlend). Storage images without a declared format are enabled too where offered.
    // point_polygons: the point mode apart, which a portability device (Metal) may lack though it has the line mode.
    bool geometry_shader = false, fill_mode_non_solid = false, point_polygons = false, vertex_stores = false, fragment_stores = false,
         independent_blend = false;
    // The storage-image features required by the FSR 3 compute passes.
    bool fsr3_storage_images = false;
    // VK_EXT_depth_clip_control: pipelines can take clip space depth as -1..1 (OpenGL's), mapped to 0..1.
    bool depth_clip_control = false;
    // VK_EXT_graphics_pipeline_library (with VK_KHR_pipeline_library): pipelines linked from parts built ahead
    // (vertex input, shaders, output), so a new state costs a link instead of a compile. gpl_fast_linking: the
    // device links them quickly without optimizing. QILIN_NO_GPL=1: off.
    bool graphics_pipeline_library = false, gpl_fast_linking = false;
    // Anisotropic texture filtering: the most the device allows, or 1 without it.
    float max_anisotropy = 1.0f;
    // Vulkan 1.2's samplerMirrorClampToEdge, enabled where the device has it: VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE.
    bool mirror_clamp_to_edge = false;
    // Every device here that could draw (the settings menu offers them).
    std::vector<std::string> usable;
    // Why the device asked for (prefer) isn't the one in use: "isn't connected", "can't be used: ..."; empty when it is.
    std::string preferred_why;
    // For the start-up log: the driver ("NVIDIA 566.36 (driver version ...), Vulkan 1.3.289, loader 1.4.304") and every
    // Vulkan layer the loader offers, "<name> (<what it says it is>)". Another program's implicit layer (an overlay, a
    // recorder, a shader cache: Steam's, OBS's, RivaTuner's...) is loaded into the game without being asked for.
    std::string driver;
    std::vector<std::string> layers;

    // `instance_extensions`: what the window system needs (none when headless).
    // `surface`: if given, the queue must be able to present to it.
    static Gpu create(std::span<const char* const> instance_extensions, bool want_swapchain,
                      VkSurfaceKHR (*make_surface)(VkInstance, void*) = nullptr, void* surface_arg = nullptr,
                      VkSurfaceKHR* surface_out = nullptr);
    void destroy();

    // The device to use when it's there (by its name; empty: the best one).
    // Set before create.
    static void prefer(const std::string& name);
    // Other programs' overlay and capture layers (Steam's overlay and Fossilize, OBS, RivaTuner, Overwolf, Bandicam,
    // ReShade, Epic's overlay, MangoHud) left out of the game, through the loader's own switches, for when one stops
    // the game starting. Set before create (it sets the loader's environment variables for this process).
    static void leave_out_overlays();
    static bool overlays_left_out();
    // Whether a layer's name is one of those (any case).
    static bool overlay_layer(const std::string& name);
    // Whether a graphics card with Vulkan 1.3 is there just now (a driver being updated is away for a while; the
    // processor's own renderer counts only where the game drew with it). For after a lost device.
    // QILIN_TEST_NO_CARD=<n> (tests): the first n answers are no.
    static bool card_there();
    // Tests: create refuses this many devices as if their driver couldn't start.
    static void refuse_devices_for_test(unsigned count);

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
    // Whether saved pipeline cache data (vkGetPipelineCacheData's) is this device's and driver's, by its
    // header: Vulkan takes only such data, and some drivers fail badly on another's or a damaged one.
    bool pipeline_cache_fits(const void* data, size_t size) const;
};

// Saving the pipeline cache and its keys: a save that fails is tried again later, but once
// kTries in a row have failed (a read-only or full folder) not again this session.
struct SaveFailures {
    static constexpr int kTries = 3;
    int in_a_row = 0;
    bool given_up() const { return in_a_row >= kTries; }
    // Counts a save; true for the failure that gives up (to be told once).
    bool record(bool saved) {
        if (given_up()) return false;
        in_a_row = saved ? 0 : in_a_row + 1;
        return given_up();
    }
};

inline bool out_of_memory(VkResult r) { return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY; }
// One submission, as vkQueueSubmit2. On Windows a submission is where a card another program has filled
// says so (out of memory): nothing of it has run then, and it may go through once the frames before are
// done, or in a moment. So those are waited for, `make_room` gives back what it can, and it is tried
// again for three seconds before the game ends. The caller must be the one thread submitting to gpu.queue.
void queue_submit(const Gpu& gpu, const VkSubmitInfo2& info, VkFence fence, const std::function<void()>& make_room = {});

// A buffer or image with its own memory (the renderer will pool these).
struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
    static Buffer host_visible(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage);
    // For what the CPU reads back (copies of images and of what shaders wrote): host-cached memory where the device
    // has it. Plain host-visible memory is often write-combined, and reading it runs at uncached speed (a 1280x720
    // picture took some 20 ms).
    static Buffer host_readable(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage);
    // Optional readbacks can skip allocation failures while still reporting a lost device.
    static Buffer try_host_readable(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage);
    void destroy(const Gpu& gpu);
};
struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, levels = 1;
    // Depth formats get a depth view; others a colour view of every level. `samples`: a
    // multisampled image's, for drawing into (one level).
    static Image create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                        uint32_t levels = 1, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    // The same, but an empty image (image is null) when the memory for it can't be had: for what the picture can do
    // without (an effect, a capture). Any other failure stops the program as create's do.
    static Image try_create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                            uint32_t levels = 1, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    void destroy(const Gpu& gpu);
};

// One layout transition with synchronization2, for everything the image needs
// (and an execution and memory dependency on all earlier work on the queue).
void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);
// Several of them in one barrier command, which stops the GPU once: those that nothing recorded in between asks for.
class Transitions {
public:
    void add(VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);
    void record(VkCommandBuffer cmd);  // and empty again; nothing where there are none
    bool full() const { return count_ == kMost; }

private:
    static constexpr uint32_t kMost = 8;
    VkImageMemoryBarrier2 barriers_[kMost];
    uint32_t count_ = 0;
};
bool is_depth(VkFormat format);
// A 4-byte-a-pixel colour image in TRANSFER_SRC_OPTIMAL layout, read back as
// its bytes, row by row with no padding. Waits for the GPU:
// the caller must be the one thread submitting to gpu.queue.
std::vector<uint8_t> read_image(const Gpu& gpu, const Image& image);

}  // namespace qilin::host
