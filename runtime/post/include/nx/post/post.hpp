#pragma once
// Image quality between the renderer and the window (target toad_post, namespace nx::post): what is done to the
// game's frame buffer after the renderer has copied it out for presenting and before the display shows it
// (qilin::host::Display::present_image).
//
//   - FXAA, the frame's edges smoothed at its own size: over the whole frame at present, or in place on a colour
//     target at a point in the replay (fxaa_in_place: before the layouts are drawn, for 3D-only anti-aliasing).
//   - A downscale in linear light with a box (area) filter, where the frame buffer is larger than the picture is
//     shown: each shown pixel is the exact average of the frame buffer pixels it covers, so an internal resolution
//     above the window's is supersampling, not the aliasing of a bilinear tap.
//
// The internal resolution itself is chosen once, by the game's frame buffer (nx::game::Settings::render_scale at
// initAgl): nothing here changes it. Upscaling (FSR 1, bilinear, nearest, whole multiples) stays the display's, as
// does SMAA.
//
// Main thread only (the renderer's): every call records into or waits on the caller's queue. Runtime code: no
// std::format (macOS 10.15).
#include <cstdint>
#include <map>
#include <vector>

#include "qilin/host/vulkan.hpp"

namespace nx::post {

// The settings' [display] anti_aliasing, aa_ui, anisotropic_filtering and area_downscale (nx::settings).
enum class AntiAliasing : uint8_t { off, fxaa, smaa };  // smaa: the display's (qilin::host::Picture::smaa)
struct Options {
    AntiAliasing anti_aliasing = AntiAliasing::off;
    // Anti-aliasing over the interface too (the whole frame); false: the 3D scene only, where the replay marks where
    // the layouts start (until it does, the whole frame).
    bool aa_ui = false;
    // Anisotropic filtering of the game's mipmapped textures: 0 the game's own, else 2, 4, 8 or 16 (the renderer's
    // sampler creation; clamped to the device's limit there).
    unsigned anisotropic_filtering = 0;
    bool area_downscale = true;  // off: the display's own filter shrinks the picture
    bool operator==(const Options&) const = default;
};

// Where FXAA runs this frame. `marked`: the replay marks where the layouts start (and calls fxaa_in_place there).
enum class FxaaAt : uint8_t { none, present, marker };
FxaaAt fxaa_at(const Options& o, bool marked);
// The anisotropy the renderer's samplers get with these options: 1 (the game's own) or 2..16.
float anisotropy_of(const Options& o);

// A colour image: the renderer's frame copy (in TRANSFER_SRC_OPTIMAL layout, sampled and transfer-source usage), or
// one of post's.
struct Frame {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

struct Size {
    uint32_t width = 0, height = 0;
};
// The area filter's output for a `src` frame shown at `shown` (0: unknown): each way, the shown size where that is
// smaller, else the frame's own (the display enlarges that way). At most kMaxFootprint frame pixels to one output
// pixel each way: past that the display's filter shrinks the rest. The frame's own size when nothing shrinks.
inline constexpr uint32_t kMaxFootprint = 16;
Size area_size(Size src, Size shown);

class Post {
public:
    explicit Post(const qilin::host::Gpu& gpu);
    ~Post();
    Post(const Post&) = delete;
    Post& operator=(const Post&) = delete;

    // The passes for one presented frame, into `cmd`: FXAA when `fxaa`, then the area downscale to
    // area_size(src, shown) when `downscale`. Returns the frame to present: `src` itself when nothing applies, else
    // an image of post's own in TRANSFER_SRC_OPTIMAL layout (sampled, transfer source), which stays valid until the
    // second process() after this one (the display keeps the last one shown). `src` is left in TRANSFER_SRC_OPTIMAL.
    // Replacing existing output images waits for the GPU once.
    Frame process(VkCommandBuffer cmd, const Frame& src, Size shown, bool fxaa, bool downscale);
    // FXAA in place on a colour target (colour attachment and transfer source and destination usage, single
    // sampled), in `layout` before and after: copied aside, then drawn back over itself.
    void fxaa_in_place(VkCommandBuffer cmd, const Frame& target, VkImageLayout layout);
    // Drop descriptors before destroying a source view, after submitted work using it has completed.
    void forget(VkImageView view);

private:
    enum Pass : uint32_t { kFxaa, kArea, kPassCount };
    struct Descriptor {
        VkDescriptorSet set = VK_NULL_HANDLE;
        size_t pool = 0;
    };
    struct Pool {
        VkDescriptorPool handle = VK_NULL_HANDLE;
        uint32_t used = 0;
    };
    struct Target {
        qilin::host::Image image;
        Descriptor descriptor;
    };
    struct Slot {  // one present's images: FXAA's output and the downscale's
        Target fxaa, area;
    };

    VkDescriptorSet source_set(VkImageView view);
    VkPipeline pipeline(Pass pass, VkFormat format);
    VkFormat output_format(VkFormat source);
    static bool needs_target(const Target& target, Size size, VkFormat format);
    // False where the graphics memory for it can't be had: the picture is shown without that pass then.
    bool make_target(Target& target, Size size, VkFormat format, VkImageUsageFlags usage);
    void destroy_target(Target& t);
    VkDescriptorPool make_pool();
    Descriptor allocate_set(VkImageView view);
    void free_set(Descriptor& descriptor);
    VkDescriptorSet target_set(Target& target);
    void draw(VkCommandBuffer cmd, Pass pass, VkDescriptorSet source, Size source_size, const Frame& out);

    const qilin::host::Gpu& gpu_;
    VkSampler linear_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::vector<Pool> pools_;
    VkShaderModule vert_ = VK_NULL_HANDLE, frag_[kPassCount] = {};
    std::map<std::pair<uint32_t, VkFormat>, VkPipeline> pipelines_;
    std::map<VkImageView, Descriptor> sources_;  // the sources' sets, by view
    std::map<VkFormat, VkFormat> outputs_;            // source format -> ours
    Slot slots_[2];
    uint32_t next_ = 0;
    Target scratch_;  // fxaa_in_place's copy
    uint64_t too_big_ = UINT64_MAX;  // pixels: images this large or larger could not be had, and aren't asked for again
};

}  // namespace nx::post
