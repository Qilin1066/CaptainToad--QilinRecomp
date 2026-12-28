// The post passes on a headless display: test patterns uploaded, processed, presented at 1:1 (or scaled by the
// display) and read back pixel by pixel. Exit 77 (skipped) where there's no Vulkan 1.3 device.
//   - the area downscale: a 1-pixel checkerboard halves to the linear-light grey (188, not gamma's 128), 4x4 blocks
//     shrink to their colours exactly, a 1.5x ratio weighs the partly covered pixels;
//   - upscaling: whole multiples with nearest pixels repeat each pixel exactly;
//   - FXAA changes edge pixels only, leaves a flat image as it is, and in place gives the same as at present;
//   - FSR 1 (EASU, RCAS at full sharpening): RCAS's lobe limit keeps it from clipping, flat areas are kept.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

#include "fsr3/fsr3_fg.hpp"
#include "fsr3/fsr3_upscale.hpp"
#include "nx/post/post.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"

namespace {

using namespace nx::post;
using qilin::host::check;

// A Vulkan structure with its type set and the rest zero.
template <class T>
T vk(VkStructureType type) {
    T v{};
    v.sType = type;
    return v;
}

constexpr uint32_t kOut = 16;  // the display's size: every picture checked is shown at 1:1 (or scaled to it)
int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("post_test: FAILED %s\n", what);
        ++failures;
    }
}

bool vulkan_13_device() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    auto app = vk<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.apiVersion = VK_API_VERSION_1_3;
    auto ici = vk<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    volkLoadInstance(inst);
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst, &n, devs.data());
    bool ok = false;
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(d, &p);
        ok |= p.apiVersion >= VK_API_VERSION_1_3;
    }
    vkDestroyInstance(inst, nullptr);
    return ok;
}

// RGBA8 pictures, row by row.
struct Picture {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    Picture(uint32_t width, uint32_t height) : w(width), h(height), px(size_t(width) * height * 4, 255) {}
    uint8_t* at(uint32_t x, uint32_t y) { return px.data() + (size_t(y) * w + x) * 4; }
    const uint8_t* at(uint32_t x, uint32_t y) const { return px.data() + (size_t(y) * w + x) * 4; }
    void set(uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b) {
        uint8_t* p = at(x, y);
        p[0] = r, p[1] = g, p[2] = b, p[3] = 255;
    }
    void grey(uint32_t x, uint32_t y, uint8_t v) { set(x, y, v, v, v); }
};

uint8_t encoded(double linear) {
    const double s = linear <= 0.0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055;
    return uint8_t(std::lround(std::clamp(s, 0.0, 1.0) * 255.0));
}

bool near(int a, int b, int tolerance = 1) { return std::abs(a - b) <= tolerance; }

// One-shot GPU work on the display's queue.
struct Gpu {
    qilin::host::Gpu& gpu;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::vector<qilin::host::Image> images;
    explicit Gpu(qilin::host::Gpu& g) : gpu(g) {
        auto pci = vk<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = gpu.family;
        check(vkCreateCommandPool(gpu.device, &pci, nullptr, &pool), "vkCreateCommandPool");
        auto ai = vk<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(gpu.device, &ai, &cmd), "vkAllocateCommandBuffers");
        auto fci = vk<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        check(vkCreateFence(gpu.device, &fci, nullptr, &fence), "vkCreateFence");
    }
    ~Gpu() {
        vkDeviceWaitIdle(gpu.device);
        for (auto& i : images) i.destroy(gpu);
        vkDestroyFence(gpu.device, fence, nullptr);
        vkDestroyCommandPool(gpu.device, pool, nullptr);
    }
    void run(const std::function<void(VkCommandBuffer)>& record) {
        check(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
        auto bi = vk<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        record(cmd);
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        auto si = vk<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        check(vkResetFences(gpu.device, 1, &fence), "vkResetFences");
        check(vkQueueSubmit(gpu.queue, 1, &si, fence), "vkQueueSubmit");
        check(vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    }
    // A picture as the renderer hands its frame over: RGBA8 UNORM in TRANSFER_SRC_OPTIMAL.
    Frame upload(const Picture& p) {
        images.push_back(qilin::host::Image::create(
            gpu, p.w, p.h, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        const qilin::host::Image& im = images.back();
        qilin::host::Buffer staging = qilin::host::Buffer::host_visible(gpu, p.px.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(staging.mapped, p.px.data(), p.px.size());
        run([&](VkCommandBuffer c) {
            qilin::host::transition(c, im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {p.w, p.h, 1};
            vkCmdCopyBufferToImage(c, staging.buffer, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            qilin::host::transition(c, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        });
        staging.destroy(gpu);
        return {im.image, im.view, im.width, im.height, im.format};
    }
};

void test_fsr3(Gpu& work, bool compute_available) {
    using namespace qilin::host;
    const auto& device = work.gpu;
    fsr3_upscale_init({device.physical, device.device, VK_NULL_HANDLE, device.fsr3_storage_images});
    if (!compute_available || !fsr3_upscale_available()) {
        std::puts("post_test: FSR 3 upscaler not supported by this device");
        fsr3_upscale_shutdown();
        return;
    }

    constexpr uint32_t render_size = 64, display_size = 96;
    constexpr VkFormat rgba = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr VkImageUsageFlags input_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    constexpr VkImageUsageFlags output_usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const Image color = Image::create(device, render_size, render_size, rgba, input_usage);
    const Image depth = Image::create(device, render_size, render_size, VK_FORMAT_R32_SFLOAT, input_usage);
    const Image motion = Image::create(device, render_size, render_size, VK_FORMAT_R16G16_SFLOAT, input_usage);
    const Image upscale = Image::create(device, display_size, display_size, rgba, output_usage);
    const Image generated = Image::create(device, display_size, display_size, rgba, output_usage);
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    work.run([&](VkCommandBuffer cmd) {
        const auto clear = [&](const Image& image, VkClearColorValue value) {
            transition(cmd, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdClearColorImage(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
            transition(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        };
        clear(color, {{0.25f, 0.5f, 0.75f, 1.0f}});
        clear(depth, {{0.5f, 0, 0, 0}});
        clear(motion, {});
        transition(cmd, upscale.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        transition(cmd, generated.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    });

    std::string fg_reason;
    const bool fg = fsr3_fg_init(device.physical, device.device, VK_NULL_HANDLE, 1, &fg_reason);
    if (!fg) std::printf("post_test: FSR 3 frame generation unavailable: %s\n", fg_reason.c_str());
    bool upscaled = true, interpolated = fg;
    const int32_t phases = fsr3_upscale_phase_count(render_size, display_size);
    for (uint64_t frame = 0; frame < 3; ++frame) {
        work.run([&](VkCommandBuffer cmd) {
            float jx = 0, jy = 0;
            fsr3_upscale_jitter(int32_t(frame), phases, &jx, &jy);
            upscaled &= fsr3_upscale_record(cmd, {color.view, depth.view, motion.view, upscale.view,
                                                render_size, render_size, display_size, display_size,
                                                jx, jy, 1000.0f / 60, 0.1f, 100.0f, 1.0f, frame == 0, false});
            if (fg && upscaled)
                interpolated &= fsr3_fg_record(cmd, {upscale.image, upscale.image, generated.image,
                                                    upscale.view, upscale.view, generated.view, rgba,
                                                    display_size, display_size, depth.view, motion.view,
                                                    render_size, render_size, jx, jy,
                                                    0.1f, 100.0f, 1.0f, 1000.0f / 60, frame == 0, frame});
        });
    }
    const auto check_color = [&](const Image& image, const char* message) {
        work.run([&](VkCommandBuffer cmd) {
            transition(cmd, image.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        });
        const auto pixels = read_image(device, image);
        const size_t center = (size_t(display_size / 2) * display_size + display_size / 2) * 4;
        expect(pixels.size() > center + 2 && near(pixels[center], 64, 3) && near(pixels[center + 1], 128, 3) &&
                   near(pixels[center + 2], 191, 3),
               message);
    };
    expect(upscaled, "FSR 3 records the upscaler for three frames");
    if (upscaled) check_color(upscale, "FSR 3 upscaler keeps flat colour");
    if (fg) {
        expect(interpolated, "FSR 3 records frame generation for three frames");
        if (interpolated && upscaled) check_color(generated, "FSR 3 generated frame keeps flat colour");
    }

    if (upscaled && interpolated) std::puts("post_test: FSR 3 upscaling and frame generation completed on the GPU");
    fsr3_fg_shutdown();
    fsr3_upscale_shutdown();
    for (auto image : {color, depth, motion, upscale, generated}) image.destroy(device);
}
// Presented on the display and read back (kOut x kOut).
Picture shown(qilin::host::Display& display, const Frame& f, uint32_t lines = 0) {
    display.present_image(f.image, f.view, f.width, f.height, float(f.width) / float(f.height), lines ? lines : f.height);
    Picture out(kOut, kOut);
    out.px = display.read_back();
    return out;
}

bool same(const Picture& a, const Picture& b) { return a.w == b.w && a.h == b.h && a.px == b.px; }

// FXAA's test picture: a shallow edge (white below a line that climbs one pixel every three), aliased.
Picture staircase() {
    Picture p(kOut, kOut);
    for (uint32_t y = 0; y < kOut; ++y)
        for (uint32_t x = 0; x < kOut; ++x) p.grey(x, y, 3 * y + 2 > x + 10 ? 255 : 0);
    return p;
}

// Whether a source pixel's four neighbours (inside the picture) all match it.
bool flat_around(const Picture& p, uint32_t x, uint32_t y) {
    const uint8_t v = p.at(x, y)[0];
    const int dx[] = {-1, 1, 0, 0}, dy[] = {0, 0, -1, 1};
    for (int i = 0; i < 4; ++i) {
        const int nx = std::clamp(int(x) + dx[i], 0, int(p.w) - 1), ny = std::clamp(int(y) + dy[i], 0, int(p.h) - 1);
        if (p.at(uint32_t(nx), uint32_t(ny))[0] != v) return false;
    }
    return true;
}

void test_recovery(Gpu& g, qilin::host::Display& display, const Picture& filtered) {
    const bool previous = qilin::host::throw_lost(true);
    static PFN_vkDestroySampler destroy_sampler;
    static PFN_vkDestroyDescriptorSetLayout destroy_set_layout;
    static unsigned samplers = 0, set_layouts = 0;
    destroy_sampler = std::exchange(vkDestroySampler, +[](VkDevice device, VkSampler sampler, const VkAllocationCallbacks* a) {
        if (sampler) ++samplers;
        destroy_sampler(device, sampler, a);
    });
    destroy_set_layout = std::exchange(vkDestroyDescriptorSetLayout,
        +[](VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* a) {
            if (layout) ++set_layouts;
            destroy_set_layout(device, layout, a);
        });
    const auto make_layout = std::exchange(vkCreatePipelineLayout,
        +[](VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout*) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        });
    bool construction_failed = false;
    try {
        Post unfinished(g.gpu);
    } catch (const qilin::host::DeviceLost& failure) {
        construction_failed = failure.result == VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    vkCreatePipelineLayout = make_layout;
    vkDestroyDescriptorSetLayout = destroy_set_layout;
    vkDestroySampler = destroy_sampler;
    expect(construction_failed && samplers == 1 && set_layouts == 1, "failed post setup releases its sampler and set layout");

    Post recovering(g.gpu);
    const Frame f = g.upload(staircase());
    const Size shown_size{kOut, kOut};
    Frame out;
    const auto draw = [&](VkCommandBuffer cmd) { out = recovering.process(cmd, f, shown_size, true, false); };
    static unsigned begins = 0, allocations = 0;
    const auto begin_rendering = std::exchange(vkCmdBeginRendering, +[](VkCommandBuffer, const VkRenderingInfo*) {
        ++begins;
        throw qilin::host::DeviceLost{"unexpected vkCmdBeginRendering in failed pass"};
    });
    const auto allocate_sets = std::exchange(vkAllocateDescriptorSets,
        +[](VkDevice, const VkDescriptorSetAllocateInfo*, VkDescriptorSet*) {
            ++allocations;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        });
    static PFN_vkDestroyDescriptorPool destroy_pool;
    static unsigned pools_destroyed = 0;
    destroy_pool = std::exchange(vkDestroyDescriptorPool,
        +[](VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks* callbacks) {
            if (pool) ++pools_destroyed;
            destroy_pool(device, pool, callbacks);
        });
    const auto fails_with_oom = [&] {
        try {
            g.run(draw);
        } catch (const qilin::host::DeviceLost& failure) {
            return failure.result == VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        return false;
    };
    const bool first = fails_with_oom(), second = fails_with_oom();
    vkDestroyDescriptorPool = destroy_pool;
    vkAllocateDescriptorSets = allocate_sets;
    expect(first && second && allocations == 2 && begins == 0, "a failed source descriptor is allocated again on retry");
    expect(pools_destroyed == 2, "a new post descriptor pool is released if its first allocation fails");

    begins = 0;
    const auto make_pipeline = std::exchange(vkCreateGraphicsPipelines,
        +[](VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        });
    const bool pipeline_failed = fails_with_oom();
    vkCreateGraphicsPipelines = make_pipeline;
    vkCmdBeginRendering = begin_rendering;
    qilin::host::throw_lost(previous);
    expect(pipeline_failed && begins == 0, "a post pass does not begin rendering until its pipeline exists");
    // A baseline failure leaves a cached null descriptor. Avoid binding it on the real device.
    if (first && second && allocations == 2) {
        g.run(draw);
        expect(out.image != f.image && same(shown(display, out), filtered), "post renders normally after a failed pipeline build");
    }
}

void pure_checks() {
    expect(area_size({3840, 2160}, {1920, 1080}).width == 1920 && area_size({3840, 2160}, {1920, 1080}).height == 1080,
           "area_size: 4K to 1080p");
    expect(area_size({1920, 1080}, {2560, 1440}).width == 1920, "area_size: never enlarges");
    expect(area_size({1920, 1080}, {0, 0}).height == 1080, "area_size: unknown shown size: unchanged");
    expect(area_size({7680, 4320}, {100, 50}).width == 480 && area_size({7680, 4320}, {100, 50}).height == 270,
           "area_size: at most 16 pixels to one");
    expect(area_size({1920, 1080}, {960, 2000}).width == 960 && area_size({1920, 1080}, {960, 2000}).height == 1080,
           "area_size: each way on its own (stretch)");
    expect(area_size({UINT32_MAX, UINT32_MAX - 15}, {1, 1}).width == 268435456u &&
           area_size({UINT32_MAX, UINT32_MAX - 15}, {1, 1}).height == 268435455u,
           "area_size: rounds up without wrapping at the maximum dimension");
    Options o;
    expect(anisotropy_of(o) == 1.0f, "anisotropy: the game's own");
    o.anisotropic_filtering = 8;
    expect(anisotropy_of(o) == 8.0f, "anisotropy: 8x");
    o.anisotropic_filtering = 64;
    expect(anisotropy_of(o) == 16.0f, "anisotropy: at most 16x");
}

}  // namespace

int main() {
    pure_checks();
    if (!vulkan_13_device()) {
        std::printf("post_test: no Vulkan 1.3 device: skipped (%d pure failures)\n", failures);
        return failures ? 1 : 77;
    }
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = options.height = kOut;
    qilin::host::Display display(options);
    qilin::host::Picture look;
    look.scaling = qilin::host::Scaling::stretch;
    look.smooth = false;  // 1:1 shows the pixels as they are
    display.set_picture(look);
    Gpu g(display.gpu());
    Post post(display.gpu());
    const Size shown_size{kOut, kOut};
    expect(!post.process(VK_NULL_HANDLE, {}, shown_size, true, true).image,
           "an unavailable frame skips post processing");

    // Nothing to do: the frame itself.
    {
        Picture p(kOut, kOut);
        const Frame f = g.upload(p);
        Frame out{};
        g.run([&](VkCommandBuffer c) { out = post.process(c, f, shown_size, false, true); });
        expect(out.image == f.image, "nothing to do: the source is presented");
    }

    // Area downscale, 2x: a 1-pixel black and white checkerboard is half the light: sRGB 188 (a gamma-space average
    // would be 128).
    {
        Picture p(kOut * 2, kOut * 2);
        for (uint32_t y = 0; y < p.h; ++y)
            for (uint32_t x = 0; x < p.w; ++x) p.grey(x, y, (x + y) & 1 ? 255 : 0);
        const Frame f = g.upload(p);
        Frame out{};
        g.run([&](VkCommandBuffer c) { out = post.process(c, f, shown_size, false, true); });
        expect(out.width == kOut && out.height == kOut, "area 2x: the shown size");
        const Picture r = shown(display, out);
        const uint8_t want = encoded(0.5);
        bool ok = true;
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x) ok &= near(r.at(x, y)[0], want) && near(r.at(x, y)[2], want);
        std::printf("post_test: area 2x checkerboard -> %u %u %u (linear light: %u)\n", r.at(5, 5)[0], r.at(5, 5)[1],
                    r.at(5, 5)[2], want);
        expect(ok, "area 2x: a checkerboard averages in linear light");
    }

    // Area downscale, 4x: 4x4 blocks of one colour each shrink to exactly that colour.
    {
        Picture p(kOut * 4, kOut * 4);
        const auto colour = [](uint32_t bx, uint32_t by, int c) { return uint8_t((bx * 37 + by * 91 + uint32_t(c) * 53) & 0xFF); };
        for (uint32_t y = 0; y < p.h; ++y)
            for (uint32_t x = 0; x < p.w; ++x) p.set(x, y, colour(x / 4, y / 4, 0), colour(x / 4, y / 4, 1), colour(x / 4, y / 4, 2));
        const Frame f = g.upload(p);
        Frame out{};
        g.run([&](VkCommandBuffer c) { out = post.process(c, f, shown_size, false, true); });
        const Picture r = shown(display, out);
        bool ok = true;
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x)
                for (int c = 0; c < 3; ++c) ok &= near(r.at(x, y)[c], colour(x, y, c));
        expect(ok, "area 4x: solid blocks keep their colours");
    }

    // Area downscale, 1.5x: columns 0, 255, 0 repeating; each output pixel covers one dark column whole and half the
    // bright one: a third of the light (sRGB 156).
    {
        Picture p(kOut * 3 / 2, kOut * 3 / 2);
        for (uint32_t y = 0; y < p.h; ++y)
            for (uint32_t x = 0; x < p.w; ++x) p.grey(x, y, x % 3 == 1 ? 255 : 0);
        const Frame f = g.upload(p);
        Frame out{};
        g.run([&](VkCommandBuffer c) { out = post.process(c, f, shown_size, false, true); });
        const Picture r = shown(display, out);
        const uint8_t want = encoded(1.0 / 3.0);
        bool ok = true;
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x) ok &= near(r.at(x, y)[0], want);
        std::printf("post_test: area 1.5x -> %u (want %u)\n", r.at(3, 3)[0], want);
        expect(ok, "area 1.5x: partly covered pixels weighed by their part");
    }

    // Upscale, whole multiples with nearest pixels (the display's): each pixel becomes an exact 2x2 block.
    {
        Picture p(kOut / 2, kOut / 2);
        for (uint32_t y = 0; y < p.h; ++y)
            for (uint32_t x = 0; x < p.w; ++x) p.set(x, y, uint8_t(x * 30), uint8_t(y * 30), uint8_t((x ^ y) * 17));
        const Frame f = g.upload(p);
        qilin::host::Picture integer = look;
        integer.scaling = qilin::host::Scaling::integer;
        display.set_picture(integer);
        const Picture r = shown(display, f, p.h);
        display.set_picture(look);
        bool ok = true;
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x) ok &= std::memcmp(r.at(x, y), p.at(x / 2, y / 2), 3) == 0;
        expect(ok, "integer 2x: every pixel repeated exactly");
    }

    // FXAA: a flat picture stays exactly as it is.
    {
        Picture p(kOut, kOut);
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x) p.set(x, y, 90, 140, 200);
        const Frame f = g.upload(p);
        Frame out{};
        g.run([&](VkCommandBuffer c) { out = post.process(c, f, shown_size, true, true); });
        expect(out.image != f.image && same(shown(display, out), p), "fxaa: a flat picture is unchanged");
    }

    // FXAA on an aliased edge: only pixels on it change (a pixel whose four neighbours match it is kept exactly),
    // and the edge's steps are smoothed (several edge pixels become greys).
    Picture fxaa_result(kOut, kOut);
    {
        const Picture p = staircase();
        const Frame f = g.upload(p);
        Frame out{};
        g.run([&](VkCommandBuffer c) { out = post.process(c, f, shown_size, true, false); });
        fxaa_result = shown(display, out);
        bool only_edges = true;
        int changed = 0, greys = 0;
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x) {
                const bool diff = std::memcmp(fxaa_result.at(x, y), p.at(x, y), 3) != 0;
                if (diff && flat_around(p, x, y)) only_edges = false;
                changed += diff;
                const uint8_t v = fxaa_result.at(x, y)[0];
                greys += v > 8 && v < 247;
            }
        std::printf("post_test: fxaa changed %d pixels, %d of them grey, all on the edge: %s\n", changed, greys,
                    only_edges ? "yes" : "no");
        expect(only_edges, "fxaa: pixels away from edges are unchanged");
        expect(greys >= 8, "fxaa: the edge is smoothed");
    }

    test_recovery(g, display, fxaa_result);

    // Both post passes can retire on the same frame after the user turns them off.
    {
        Post retiring(g.gpu);
        const Frame large = g.upload(Picture(kOut * 2, kOut * 2));
        g.run([&](VkCommandBuffer c) { retiring.process(c, large, shown_size, true, true); });
        static PFN_vkDeviceWaitIdle wait_idle;
        static unsigned waits;
        waits = 0;
        wait_idle = std::exchange(vkDeviceWaitIdle, +[](VkDevice device) {
            ++waits;
            return wait_idle(device);
        });
        for (int frame = 0; frame < 2; ++frame)
            retiring.process(VK_NULL_HANDLE, large, shown_size, false, false);
        const unsigned early_waits = waits;
        retiring.process(VK_NULL_HANDLE, large, shown_size, false, false);
        const unsigned retirement_waits = waits;
        retiring.process(VK_NULL_HANDLE, large, shown_size, false, false);
        vkDeviceWaitIdle = wait_idle;
        expect(early_waits == 0 && retirement_waits == 1 && waits == 1,
               "post passes retire together after one device-idle wait on the third unused frame");
    }

    {
        std::vector<Frame> sources;
        Frame out;
        for (uint32_t i = 0; i < 70; ++i) {
            Picture p(kOut, kOut);
            std::fill(p.px.begin(), p.px.end(), uint8_t(i + 30));
            sources.push_back(g.upload(p));
            g.run([&](VkCommandBuffer c) { out = post.process(c, sources.back(), shown_size, true, false); });
        }
        expect(near(shown(display, out).at(0, 0)[0], 99), "FXAA accepts more live sources than one descriptor pool");
        for (size_t i = 1; i < sources.size(); ++i) post.forget(sources[i].view);
        g.run([&](VkCommandBuffer c) { out = post.process(c, sources.front(), shown_size, true, false); });
        expect(near(shown(display, out).at(0, 0)[0], 30), "a retained source still renders after other views retire");
        post.forget(sources.front().view);
    }

    // FSR 1 (the display's EASU and RCAS at full sharpening), 2x up.
    if (display.fsr_available()) {
        Picture p(kOut / 2, kOut / 2);
        for (uint32_t y = 0; y < p.h; ++y)
            for (uint32_t x = 0; x < p.w; ++x) p.grey(x, y, (x >= 4) != (y >= 5) || x == y ? 200 : 50);
        const Frame f = g.upload(p);
        qilin::host::Picture fsr = look;
        fsr.smooth = true;
        fsr.fsr = true;
        fsr.sharpness = 1.0f;
        display.set_picture(fsr);
        const Picture r = shown(display, f);
        display.set_picture(look);
        // RCAS limits its sharpening so the result never clips (AMD's lobe limit: nothing driven to 0 or 255), and
        // where the source is flat around a pixel (EASU's 4x4 taps and RCAS's cross) nothing changes.
        int lo = 255, hi = 0;
        bool flat_kept = true;
        for (uint32_t y = 0; y < kOut; ++y)
            for (uint32_t x = 0; x < kOut; ++x) {
                for (int c = 0; c < 3; ++c) lo = std::min(lo, int(r.at(x, y)[c])), hi = std::max(hi, int(r.at(x, y)[c]));
                const int sx = int(x / 2), sy = int(y / 2);
                const uint8_t v = p.at(uint32_t(sx), uint32_t(sy))[0];
                bool flat = true;
                for (int j = sy - 2; j <= sy + 2; ++j)
                    for (int i = sx - 2; i <= sx + 2; ++i)
                        flat &= p.at(uint32_t(std::clamp(i, 0, int(p.w) - 1)), uint32_t(std::clamp(j, 0, int(p.h) - 1)))[0] == v;
                if (flat) flat_kept &= near(r.at(x, y)[0], v);
            }
        std::printf("post_test: fsr 2x of a 50/200 picture spans %d..%d\n", lo, hi);
        if (lo == 0 || hi == 255 || !flat_kept)
            for (uint32_t y = 0; y < kOut; ++y) {
                for (uint32_t x = 0; x < kOut; ++x) std::printf(" %3u", r.at(x, y)[0]);
                std::printf("\n");
            }
        expect(lo > 0 && hi < 255, "fsr: RCAS's sharpening never clips");
        expect(flat_kept, "fsr: flat areas kept");
        expect(lo < 100 && hi > 150, "fsr: the edges kept");
    } else {
        std::printf("post_test: FSR needs compute on the display's queue: not checked\n");
    }

    test_fsr3(g, display.fsr_available());

    if (failures) {
        std::printf("post_test: %d failures\n", failures);
        return 1;
    }
    std::printf("post_test: all passed on %s\n", display.device_name().c_str());
    return 0;
}
