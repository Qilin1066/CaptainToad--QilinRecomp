// FSR 3's upscaled picture takes the place of the game's smaller scene until the frame is shown. What the game still does
// with the scene meanwhile, in its own coordinates: a draw that reads the target it draws into, and a copy of it.
// Exit 77 (skipped) where there's no Vulkan 1.3 device, or it can't do FSR 3.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "nx/fsr3_config.hpp"
#include "nx/render/pipelines.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"

namespace {

#include "test_spv.inc"

using namespace nx::render;

constexpr uint32_t kW = 256, kH = 144;  // shown; the scene is half of it each way
constexpr TextureId kScene = 0x100, kDepth = 0x200, kCopy = 0x300;
constexpr ProgramId kFlat = 1, kTextured = 2;
const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};
const nx::gpu::TextureBinding kTex[] = {{2, 256, nx::gpu::kSampler2D, 0, 0xFFFFFFFFu, 8, 1, 0}};

alignas(16) const float g_vertices[4][8] = {
    {-1, -1, 0, 1, 0, 0, 0.5f, 1}, {1, -1, 0, 1, 1, 0, 0.5f, 1}, {1, 1, 0, 1, 1, 1, 0.5f, 1}, {-1, 1, 0, 1, 0, 1, 0.5f, 1}};
alignas(16) const float g_green[4] = {0, 1, 0, 1};
alignas(16) const uint16_t g_indices[] = {0, 1, 2, 0, 2, 3};

// Every image's size, and the copies that reach past an image's end.
struct Sizes {
    PFN_vkCreateImage create = nullptr;
    PFN_vkCmdCopyImage copy = nullptr;
    std::map<VkImage, VkExtent3D> of;
    uint32_t images = 0, copies = 0, past = 0;
} sizes;
VKAPI_ATTR VkResult VKAPI_CALL made(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* a, VkImage* out) {
    const VkResult r = sizes.create(device, info, a, out);
    if (r == VK_SUCCESS) sizes.of[*out] = info->extent, ++sizes.images;
    return r;
}
VKAPI_ATTR void VKAPI_CALL copied(VkCommandBuffer cmd, VkImage from, VkImageLayout fl, VkImage to, VkImageLayout tl, uint32_t n, const VkImageCopy* r) {
    const auto past = [](VkImage image, const VkOffset3D& at, const VkExtent3D& e, uint32_t level) {
        const auto s = sizes.of.find(image);
        return s != sizes.of.end() && (uint32_t(at.x) + e.width > std::max(s->second.width >> level, 1u) ||
                                       uint32_t(at.y) + e.height > std::max(s->second.height >> level, 1u));
    };
    for (uint32_t k = 0; k < n; ++k) {
        ++sizes.copies;
        sizes.past += past(from, r[k].srcOffset, r[k].extent, r[k].srcSubresource.mipLevel) ||
                      past(to, r[k].dstOffset, r[k].extent, r[k].dstSubresource.mipLevel);
    }
    sizes.copy(cmd, from, fl, to, tl, n, r);
}

int failures = 0;
void expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("fsr3_scene_test: FAILED %s\n", what);
    ++failures;
}

}  // namespace

int main() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::puts("fsr3_scene_test: no Vulkan 1.3 here, skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    PipelineOptions pipelines;
    pipelines.missing = MissingPipeline::wait;
    pipelines.disk_cache = pipelines.prewarm = pipelines.manifest = pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = kW, options.height = kH;
    qilin::host::Display display(options);
    nx::fsr3_startup_config = {display.gpu().fsr3_storage_images ? 2.0f : 0.0f, false, false};
    if (!nx::fsr3_config().enabled()) {
        std::puts("fsr3_scene_test: no FSR 3 on this device, skipped");
        return 77;
    }
    attach(display);
    set_window_origin(1), set_depth_mode(1);
    sizes.create = std::exchange(vkCreateImage, made);
    sizes.copy = std::exchange(vkCmdCopyImage, copied);

    nx::gpu::ShaderInfo vs, flat, textured;
    vs.stage = nx::gpu::Stage::vertex, vs.spirv = kFlatVert, vs.input_mask = 3;
    flat.stage = nx::gpu::Stage::fragment, flat.spirv = kFlatFrag, flat.uniform_buffers = kTint;
    textured.stage = nx::gpu::Stage::fragment, textured.spirv = kTexturedFrag, textured.textures = kTex;
    const ShaderStage flat_stages[] = {{&vs, nullptr}, {&flat, nullptr}}, textured_stages[] = {{&vs, nullptr}, {&textured, nullptr}};
    create_program(kFlat, flat_stages);
    create_program(kTextured, textured_stages);
    TextureDesc target;
    target.nvn_format = 0x25, target.width = kW / 2, target.height = kH / 2, target.render_target = true;
    create_texture(kScene, target), create_texture(kCopy, target);
    target.nvn_format = 0x34;
    create_texture(kDepth, target);
    register_texture(1, 0, kScene, {});
    register_sampler(2, 0, {});

    // The scene: red, its right half green. Then the scene is upscaled, drawn over itself, and copied by the game.
    const auto frame = [&](bool reads_itself) {
        auto l = std::make_shared<CommandList>();
        const Command quad = DrawIndexed{4, 1, sizeof g_indices, reinterpret_cast<const uint8_t*>(g_indices), 0, 6, 0, 1};
        nx::SceneCapture scene;
        scene.color = kScene, scene.depth = kDepth, scene.output_width = kW, scene.output_height = kH;
        scene.camera = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, -10};
        scene.projection = {1, 0, 0, 0, 0, 1.78f, 0, 0, 0, 0, -1.002f, -2.002f, 0, 0, -1, 0};
        scene.near_plane = 1, scene.far_plane = 1000, scene.fov_y = 1;
        CopyTexture copy;
        copy.src = kScene, copy.dst = kCopy;
        copy.src_rect = copy.dst_rect = {0, 0, kW / 2, kH / 2};
        l->commands = {SetTexturePool{1},
                       SetSamplerPool{2},
                       BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(g_green), sizeof g_green},
                       BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(g_vertices), sizeof g_vertices},
                       l->keep(SetVertexAttribs{{{0x2e, 0, 0}, {0x2e, 0, 16}}}),
                       l->keep(SetVertexStreams{{{32, 0}}}),
                       SceneDepth{kDepth},
                       l->keep(SetRenderTargets{{kScene}, kDepth, {}}),
                       SetViewport{0, 0, kW / 2, kH / 2},
                       SetScissor{{0, 0, kW / 2, kH / 2}},
                       ClearColor{0, {1, 0, 0, 1}, 0xF},
                       ClearDepthStencil{},
                       BindProgram{kFlat},
                       SetScissor{{kW / 4, 0, kW / 4, kH / 2}},
                       quad,
                       l->keep(SetRenderTargets{{kScene}, 0, {}}),
                       SetScissor{{0, 0, kW / 2, kH / 2}},
                       l->keep(std::move(scene))};
        if (reads_itself)
            l->commands.insert(l->commands.end(), {BindProgram{kTextured}, BindTexture{nx::gpu::Stage::fragment, 0, 0}, quad});
        l->commands.push_back(l->keep(std::move(copy)));
        const std::shared_ptr<const CommandList> lists[] = {l};
        submit(lists);
        present(kCopy);
        pump();
        finish();
        return screenshot();
    };
    const auto is = [](const Screenshot& s, uint32_t x, uint32_t y, bool green) {  // (away from the filtered edge)
        if (s.width != kW / 2 || s.height != kH / 2) return false;
        const uint8_t* p = &s.rgba[(size_t(y) * s.width + x) * 4];
        return green ? p[0] < 40 && p[1] > 15 : p[0] > 215 && p[1] < 40;
    };
    const Screenshot plain = frame(false);
    expect(is(plain, 8, 8, false) && is(plain, 50, 60, false) && is(plain, 78, 8, true) && is(plain, 120, 64, true),
           "the game's copy of the scene is all of it, not its corner");
    frame(true), frame(true), frame(true);
    const uint32_t images = sizes.images, copies = sizes.copies;
    // (The test's shader spreads its texture over 64x32 of the target's pixels: 32x16 of the game's.)
    const Screenshot itself = frame(true);
    expect(is(itself, 8, 8, false) && is(itself, 24, 8, true) && is(itself, 24, 4, true), "a draw that reads the upscaled scene it draws into");
    expect(sizes.copies > copies, "(the scene was copied for that draw)");
    expect(sizes.images == images, "that copy's image is made once, not at every draw");
    expect(!sizes.past, "no copy reaches past its image");

    vkCreateImage = sizes.create, vkCmdCopyImage = sizes.copy;
    detach();
    if (failures) return 1;
    std::puts("fsr3_scene_test: all passed");
    return 0;
}
