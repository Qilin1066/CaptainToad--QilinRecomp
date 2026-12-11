// The renderer on a headless display: synthetic command lists replayed, the window texture presented and read back
// from the display, pixel by pixel. Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"
#include "render_internal.hpp"

namespace {

using namespace nx::render;

constexpr uint32_t kW = 64, kH = 32;
constexpr uint32_t kRgba8 = 0x25, kDepth32f = 0x34;
constexpr TextureId kWindow = 0x1000, kTarget = 0x2000, kTiled = 0x3000, kPitch = 0x4000, kDepth = 0x5000;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("render_test: FAILED %s\n", what);
        ++failures;
    }
}

bool vulkan_13_device() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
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

struct Pixel {
    uint8_t r, g, b, a;
};

Pixel at(const std::vector<uint8_t>& img, uint32_t x, uint32_t y) {
    const uint8_t* p = img.data() + (size_t(y) * kW + x) * 4;
    return {p[0], p[1], p[2], p[3]};
}

bool close_to(uint8_t a, uint8_t b) { return (a > b ? a - b : b - a) <= 1; }

// The display shows no alpha (it draws the picture opaque): colour only.
bool is(const std::vector<uint8_t>& img, uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b) {
    const Pixel p = at(img, x, y);
    const bool ok = close_to(p.r, r) && close_to(p.g, g) && close_to(p.b, b);
    if (!ok)
        std::printf("render_test: pixel (%u, %u) is %u %u %u, expected %u %u %u\n", x, y, p.r, p.g, p.b, r, g, b);
    return ok;
}

std::shared_ptr<const CommandList> list(std::vector<Command> commands) {
    auto l = std::make_shared<CommandList>();
    l->commands = std::move(commands);
    return l;
}

void run(std::vector<Command> commands) {
    const std::shared_ptr<const CommandList> lists[] = {list(std::move(commands))};
    submit(lists);
}

TextureDesc target_desc(uint32_t format, uint32_t w, uint32_t h, bool window) {
    TextureDesc d;
    d.nvn_format = format;
    d.width = w, d.height = h;
    d.render_target = true;
    d.window = window;
    return d;
}

Rect whole() { return {0, 0, 1u << 16, 1u << 16}; }

// Maxwell's GOB (64 bytes by 8 rows) as bit fields: byte x's bits 0-3, row bit 0, x bit 4, row bits 1-2, x bit 5.
uint32_t gob_bits(uint32_t x, uint32_t y) {
    return (x & 15) | (y & 1) << 4 | (x >> 4 & 1) << 5 | (y >> 1 & 3) << 6 | (x >> 5 & 1) << 8;
}

uint8_t tiled_value(uint32_t x, uint32_t y, int c) {
    const uint8_t v[4] = {uint8_t(x * 15), uint8_t(y * 7), uint8_t(200 - x - y), 255};
    return v[c];
}

}  // namespace

int main() {
    if (!vulkan_13_device()) {
        std::puts("render_test: no Vulkan 1.3 device, skipped");
        return 77;
    }
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = kW, options.height = kH;
    options.picture.scaling = qilin::host::Scaling::stretch;
    options.picture.smooth = false;
    qilin::host::Display display(options);
    attach(display);

    // 1. Clears: the whole window texture red, then a scissored green rectangle; a depth target alongside.
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    create_texture(kDepth, target_desc(kDepth32f, kW, kH, false));
    run({
        SetRenderTargets{{kWindow}, kDepth},
        SetViewport{0, 0, float(kW), float(kH)},
        SetScissor{whole()},
        ClearColor{0, {1, 0, 0, 1}, 0xF},
        ClearDepthStencil{0.5f, true, 0, 0},
        SetScissor{{16, 8, 16, 8}},
        ClearColor{0, {0, 1, 0, 1}, 0xF},
        ClearColor{0, {0, 0, 1, 1}, 0x0},  // no channels: nothing
        SetScissor{whole()},
    });
    present(kWindow);
    pump();
    finish();
    expect(presented() == 1, "one present counted");
    {
        const auto img = display.read_back();
        expect(is(img, 0, 0, 255, 0, 0) && is(img, 63, 31, 255, 0, 0), "clear: whole target red");
        expect(is(img, 16, 8, 0, 255, 0) && is(img, 31, 15, 0, 255, 0), "clear: scissored rectangle green");
        expect(is(img, 15, 8, 255, 0, 0) && is(img, 32, 15, 255, 0, 0) && is(img, 16, 16, 255, 0, 0),
               "clear: nothing outside the scissor");
    }

    // 2. Copies: a render target cleared blue with a yellow corner, copied at the same size and scaled (a blit).
    create_texture(kTarget, target_desc(kRgba8, 32, 16, false));
    run({
        SetRenderTargets{{kTarget}, 0},
        ClearColor{0, {0, 0, 1, 1}, 0xF},
        SetScissor{{0, 0, 4, 4}},
        ClearColor{0, {1, 1, 0, 1}, 0xF},
        SetScissor{whole()},
        SetRenderTargets{{kWindow}, 0},
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        CopyTexture{kTarget, kWindow, 0, 0, {0, 0, 32, 16}, {32, 16, 32, 16}},
        CopyTexture{kTarget, kWindow, 0, 0, {0, 0, 8, 8}, {0, 0, 16, 16}},  // 2x: the corner 8x8
        CopyTexture{kTarget, kWindow, 0, 0, {-4, 0, 8, 4}, {16, 0, 8, 4}},  // clipped to 4 columns
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 32, 16, 255, 255, 0) && is(img, 35, 19, 255, 255, 0), "copy: yellow corner moved");
        expect(is(img, 36, 16, 0, 0, 255) && is(img, 63, 31, 0, 0, 255), "copy: blue rest moved");
        expect(is(img, 31, 31, 0, 0, 0) && is(img, 40, 15, 0, 0, 0), "copy: nothing outside the region");
        expect(is(img, 0, 0, 255, 255, 0) && is(img, 7, 7, 255, 255, 0) && is(img, 8, 8, 0, 0, 255) &&
                   is(img, 15, 15, 0, 0, 255),
               "blit: the corner doubled");
        expect(is(img, 16, 0, 255, 255, 0) && is(img, 19, 3, 255, 255, 0) && is(img, 20, 0, 0, 0, 0),
               "copy: negative source x clipped");
    }

    // 3. Uploads: a 16x16 block-linear texture (blocks of 2 GOBs) and a pitch texture with padded rows, copied in.
    std::vector<uint8_t> tiled(2 * 512);  // 64 bytes (16 texels) wide, 16 rows: one block of 2 GOBs
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x)
            for (int c = 0; c < 4; ++c) tiled[(y / 8) * 512 + gob_bits(x * 4 + c, y % 8)] = tiled_value(x, y, c);
    TextureDesc td;
    td.nvn_format = kRgba8;
    td.width = td.height = 16;
    td.memory = tiled.data();
    td.storage_size = tiled.size();
    td.block_height_log2 = 1;
    create_texture(kTiled, td);
    std::vector<uint8_t> pitch(4 * 48, 0xEE);  // 8x4 texels, rows of 48 bytes (32 used)
    auto fill_pitch = [&](uint8_t base) {
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 8; ++x) {
                uint8_t* p = pitch.data() + y * 48 + x * 4;
                p[0] = uint8_t(base + x * 20), p[1] = uint8_t(base + y * 40), p[2] = 77, p[3] = 255;
            }
    };
    fill_pitch(10);
    TextureDesc pd;
    pd.nvn_format = kRgba8;
    pd.width = 8, pd.height = 4;
    pd.memory = pitch.data();
    pd.storage_size = pitch.size();
    pd.stride = 48;
    create_texture(kPitch, pd);
    run({
        CopyTexture{kTiled, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}},
        CopyTexture{kPitch, kWindow, 0, 0, {0, 0, 8, 4}, {48, 0, 8, 4}},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        bool ok = true;
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x)
                ok &= is(img, x, y, tiled_value(x, y, 0), tiled_value(x, y, 1), tiled_value(x, y, 2));
        expect(ok, "upload: block-linear texture deswizzled");
        ok = true;
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 8; ++x) ok &= is(img, 48 + x, y, uint8_t(10 + x * 20), uint8_t(10 + y * 40), 77);
        expect(ok, "upload: pitch texture");
    }

    // 4. texture_written: the pitch texture's memory changed, uploaded again before its next use.
    fill_pitch(100);
    texture_written(kPitch);
    run({CopyTexture{kPitch, kWindow, 0, 0, {0, 0, 8, 4}, {48, 0, 8, 4}}});
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 48, 0, 100, 100, 77) && is(img, 55, 3, 240, 220, 77), "texture_written: new texels");
    }

    // 5. The window texture announced again (replaced: its image is made anew at first use), then a game thread
    //    submits and presents ten frames and waits for them (finish) while the main thread pumps.
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    const uint64_t before = presented();
    std::atomic<bool> game_done{false};
    std::thread game([&] {
        for (int k = 1; k <= 10; ++k) {
            run({SetRenderTargets{{kWindow}, 0}, ClearColor{0, {0, float(k) / 10.0f, 0, 1}, 0xF}});
            present(kWindow);
        }
        finish();
        game_done = true;
    });
    while (!game_done) pump();
    game.join();
    expect(presented() == before + 10, "thread: ten presents counted by the time finish returned");
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 255, 0) && is(img, 60, 30, 0, 255, 0), "thread: the last frame shown");
    }

    // 6. Textures destroyed: their images go once the GPU is done.
    const uint64_t live = live_images();
    destroy_texture(kTarget);
    destroy_texture(kTiled);
    pump();
    finish();
    expect(live_images() == live - 2, "destroy: two images fewer");

    detach();
    finish();  // detached: returns at once
    if (failures) {
        std::printf("render_test: %d failed\n", failures);
        return 1;
    }
    std::puts("render_test: all passed");
    return 0;
}
