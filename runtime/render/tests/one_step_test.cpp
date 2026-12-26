// set_one_step(): a game's last draw, which enlarges its picture into the window texture, left to the display. The pictures have
// to be the ones without it but for the rounding, with a pass less, whatever the next frame does with the target the picture was
// drawn in. Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "cover.hpp"
#include "nx/render/pipelines.hpp"
#include "nx/render/present.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "vk_count.hpp"

namespace {

#include "test_spv.inc"

using namespace nx::render;

constexpr uint32_t kWidth = 96, kHeight = 48, kSmall = 32;  // the window's, the picture's (kSmall x kSmall / 2)
constexpr TextureId kWindow = 0x100, kPicture = 0x200, kOther = 0x300;
constexpr ProgramId kFlat = 1, kCopy = 2, kTextured = 3;
const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};
const nx::gpu::TextureBinding kTex[] = {{2, 256, nx::gpu::kSampler2D, 0, 0xFFFFFFFFu, 8, 1, 0}};

int g_failed = 0;
void check(bool right, const char* what) {
    if (right) return;
    ++g_failed;
    std::printf("one_step_test: %s: wrong\n", what);
}

int most_apart(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 256;
    int most = 0;
    for (size_t k = 0; k < a.size(); ++k)
        if (k % 4 != 3) most = std::max(most, std::abs(int(a[k]) - int(b[k])));
    return most;
}

float g_all[3][8] = {{-1, -1, 0, 1, 1, 1, 1, 1}, {3, -1, 0, 1, 1, 1, 1, 1}, {-1, 3, 0, 1, 1, 1, 1, 1}};
float g_part[3][8] = {{-1, -1, 0, 1, 1, 1, 1, 1}, {0.4f, -1, 0, 1, 1, 1, 1, 1}, {-1, 0.7f, 0, 1, 1, 1, 1, 1}};
float g_beside[3][8] = {{-1, -1, 0, 1, 1, 1, 1, 1}, {2.5f, -1, 0, 1, 1, 1, 1, 1}, {-1, 2.5f, 0, 1, 1, 1, 1, 1}};
float g_tints[8][4];

struct Frame {
    std::shared_ptr<CommandList> list = std::make_shared<CommandList>();
    int tints = 0;
    template <class... C>
    void add(C&&... c) {
        (list->commands.push_back(std::forward<C>(c)), ...);
    }
    void into(TextureId target, uint32_t w, uint32_t h, uint32_t view = 0) {
        add(SetRenderTargets{{target}, 0, {TargetView{0, 0, view}}}, SetViewport{0, 0, float(w), float(h)}, SetScissor{{0, 0, w, h}});
    }
    void draw(ProgramId program, const float (*corners)[8]) {
        add(BindProgram{program}, BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(corners), sizeof g_all}, Draw{4, 0, 3, 0, 1});
    }
    void tint(float r, float g, float b) {
        float* const to = g_tints[tints++];
        to[0] = r, to[1] = g, to[2] = b, to[3] = 1;
        add(BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(to), 16});
    }
    // The picture: a ground over all of it (or not: what the last frame left), and something on it.
    void picture(bool ground, float shade) {
        into(kPicture, kSmall, kSmall / 2);
        if (ground) tint(0.1f, shade, 0.4f), draw(kFlat, g_all);
        tint(shade, 0.7f, 0.2f), draw(kFlat, g_part);
    }
    void read(TextureId id) { add(BindTexture{nx::gpu::Stage::fragment, 0, uint64_t(id == kPicture ? 0 : 1)}); }
    void enlarge(uint32_t view, ProgramId program = kCopy, const float (*corners)[8] = g_all) {
        into(kWindow, kWidth, kHeight, view);
        read(kPicture);
        draw(program, corners);
    }
};

struct Shown {
    std::vector<uint8_t> window, shot;
    uint64_t passes = 0;
};

}  // namespace

int main() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::puts("one_step_test: no Vulkan 1.3 here, skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    {
        using nx::render::detail::plain_copy;
        const auto copy = plain_copy(kCopyFrag);
        check(copy && copy->location == 0 && copy->set == 2 && copy->binding == 256, "a shader that only copies");
        check(!plain_copy(kTexturedFrag) && !plain_copy(kFlatFrag) && !plain_copy(kPlaceFrag) && !plain_copy(kPlaceVert) && !plain_copy({}), "others, which don't");
        for (size_t k = 0; k < std::size(kCopyFrag); ++k)  // (damaged anywhere: some answer, no crash)
            for (const uint32_t w : {0u, 0xFFFFFFFFu, 0x00020000u, uint32_t(kCopyFrag[k] ^ 1)}) {
                std::vector<uint32_t> damaged(std::begin(kCopyFrag), std::end(kCopyFrag));
                damaged[k] = w;
                (void)plain_copy(damaged);
            }
    }
    PipelineOptions pipelines;
    pipelines.missing = MissingPipeline::wait;
    pipelines.disk_cache = pipelines.prewarm = pipelines.manifest = pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = kWidth, options.height = kHeight;
    qilin::host::Display display(options);
    attach(display);
    set_window_origin(1), set_depth_mode(1);
    vk_count::watch(display.gpu().device);

    nx::gpu::ShaderInfo flat_vs, place_vs, flat, copy, textured;
    flat_vs.stage = nx::gpu::Stage::vertex, flat_vs.spirv = kFlatVert, flat_vs.input_mask = 3;
    place_vs.stage = nx::gpu::Stage::vertex, place_vs.spirv = kPlaceVert, place_vs.input_mask = 1;
    flat.stage = nx::gpu::Stage::fragment, flat.spirv = kFlatFrag, flat.uniform_buffers = kTint, flat.fragment_output_map = 0xF;
    copy.stage = nx::gpu::Stage::fragment, copy.spirv = kCopyFrag, copy.textures = kTex, copy.fragment_output_map = 0xF;
    textured.stage = nx::gpu::Stage::fragment, textured.spirv = kTexturedFrag, textured.textures = kTex, textured.fragment_output_map = 0xF;
    const ShaderStage flat_stages[] = {{&flat_vs, nullptr}, {&flat, nullptr}}, copy_stages[] = {{&place_vs, nullptr}, {&copy, nullptr}},
                      textured_stages[] = {{&flat_vs, nullptr}, {&textured, nullptr}};
    create_program(kFlat, flat_stages);
    create_program(kCopy, copy_stages);
    create_program(kTextured, textured_stages);
    TextureDesc window;
    window.nvn_format = 0x25, window.width = kWidth, window.height = kHeight, window.render_target = window.window = true;
    create_texture(kWindow, window);
    TextureDesc small;
    small.nvn_format = 0x3d, small.width = kSmall, small.height = kSmall / 2, small.render_target = true;  // (10 bits a colour)
    create_texture(kPicture, small);
    create_texture(kOther, small);
    register_texture(1, 0, kPicture, {});
    register_texture(1, 1, kOther, {});
    SamplerDesc between;
    between.min_filter = between.mag_filter = 1;
    register_sampler(2, 0, between);

    const auto play = [&](bool one_step, uint32_t view, int what) {
        set_one_step(one_step);
        std::vector<Shown> all;
        for (int n = 0; n < 7; ++n) {
            Frame f;
            f.add(f.list->keep(SetVertexAttribs{{{0x2e, 0, 0}, {0x2e, 0, 16}}}), f.list->keep(SetVertexStreams{{{32, 0}}}), SetTexturePool{1}, SetSamplerPool{2});
            const float shade = 0.15f * float(n);
            if (what == 1 && n) f.read(kPicture), f.into(kOther, kSmall, kSmall / 2), f.draw(kCopy, g_all);  // (read before it is drawn into)
            f.picture(!n || what != 2, shade);  // (2: drawn over what the last frame left)
            if (what == 1 && n) f.read(kOther), f.draw(kCopy, g_part);
            f.enlarge(view, what == 3 ? kTextured : kCopy, what == 4 ? g_beside : g_all);
            if (what == 5) f.tint(1, 1, 1), f.draw(kFlat, g_part);
            const std::shared_ptr<const CommandList> lists[] = {f.list};
            vk_count::reset();
            submit(lists);
            if (what == 6) pump(), finish_to(0);  // (what was put off is done before the game is told so)
            present(kWindow);
            pump();
            Shown s;
            s.passes = vk_count::counts().passes;
            finish_to(0);
            s.window = display.read_back();
            s.shot = screenshot().rgba;
            all.push_back(std::move(s));
        }
        return all;
    };
    const auto compare = [&](const char* what, uint32_t view, int how, uint64_t fewer) {
        const auto before = play(false, view, how), after = play(true, view, how);
        int apart = 0, shots = 0;
        bool passes = true, changes = false;
        for (size_t n = 0; n < before.size(); ++n) {
            apart = std::max(apart, most_apart(before[n].window, after[n].window));
            shots = std::max(shots, most_apart(before[n].shot, after[n].shot));
            passes = passes && (n < 2 || before[n].passes == after[n].passes + fewer);  // (once the targets are there)
            changes = changes || (n && most_apart(before[n].window, before[n - 1].window) > 8);
        }
        std::printf("%s: apart by %d, screenshots by %d, passes %llu and %llu\n", what, apart, shots, static_cast<unsigned long long>(before.back().passes),
                    static_cast<unsigned long long>(after.back().passes));
        check(changes, what);
        check(apart <= 1 && shots <= 1, what);
        check(passes, what);
    };
    compare("the last draw left to the display", 0, 0, 1);
    compare("written as sRGB", 0x38, 0, 1);
    compare("the next frame goes on with the picture", 0, 2, 1);
    compare("the next frame reads the picture first", 0, 1, 1);
    compare("another shader", 0, 3, 0);
    compare("not over the whole window", 0, 4, 0);
    compare("something drawn over it", 0, 5, 0);
    compare("waited for before it is shown", 0, 6, 0);
    {
        // Something of the present path's or the display's has to have the window's picture.
        int filtered = 0;
        set_present_filter([&](VkCommandBuffer, const PresentFrame& f) { return ++filtered, f; });
        compare("with a filter", 0, 0, 0);
        check(filtered == 14, "every picture goes through the filter");
        set_present_filter([&](VkCommandBuffer, const PresentFrame& f) { return ++filtered, f; }, [](uint32_t w, uint32_t h, uint32_t lines) { return w == kSmall && h == kSmall / 2 && lines == kHeight; });
        compare("with a filter that does nothing now", 0, 0, 1);
        check(filtered == 21, "... and isn't asked to");
        set_present_filter({});
        qilin::host::Picture nearest;
        nearest.scaling = qilin::host::Scaling::integer;
        display.set_picture(nearest);
        compare("whole multiples of the picture as it is", 0, 0, 1);
        display.set_picture({});
    }
    {
        // Shown again after the picture's settings changed, as a menu over the paused game does it.
        play(false, 0x38, 0);
        qilin::host::Picture crt;
        crt.look = qilin::host::Look::crt;
        display.set_picture(crt), display.present_again();
        const auto wanted = display.read_back();
        display.set_picture({});
        play(true, 0x38, 0);
        display.set_picture(crt), display.present_again();
        const int apart = most_apart(wanted, display.read_back());
        std::printf("shown again with another look: apart by %d\n", apart);
        check(apart <= 2, "shown again with another look");
        display.set_picture({}), display.present_again();
    }
    vk_count::unwatch();
    detach();
    if (g_failed) return 1;
    std::puts("one_step_test: all passed");
    return 0;
}
