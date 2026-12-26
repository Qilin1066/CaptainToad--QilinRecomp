// The recorder (src/recording.hpp): some frames of a small scene whose vertices, colours and texture lie in memory of their
// own and change from frame to frame are drawn and recorded; the tool given as the argument (toad_replay_bench) plays the
// file, and has to come to the same pictures. Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "nx/render/pipelines.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "qilin/path.hpp"
#include "recording.hpp"

#if defined(_WIN32)
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace {

#include "test_spv.inc"

using namespace nx::render;
using namespace nx::render::detail;

constexpr uint32_t kSize = 64, kFrames = 8, kFrom = 3;
constexpr TextureId kWindow = 0x100, kPicture = 0x200;
constexpr ProgramId kFlat = 1, kTextured = 2;
const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};
const nx::gpu::TextureBinding kTex[] = {{2, 256, nx::gpu::kSampler2D, 0, 0xFFFFFFFFu, 8, 1, 0}};

// Where a game's heap lies, so far from this program's own memory that the tool finds it free as well.
uint8_t* own_memory(size_t size) {
    void* const at = reinterpret_cast<void*>(uintptr_t{0x3000000000});
#if defined(_WIN32)
    return static_cast<uint8_t*>(VirtualAlloc(at, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void* const got = mmap(at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return got == at ? static_cast<uint8_t*>(got) : nullptr;
#endif
}

uint64_t checksum(const std::vector<uint8_t>& bytes, uint64_t h) {
    for (size_t k = 0; k + 8 <= bytes.size(); k += 8) {
        uint64_t v;
        std::memcpy(&v, bytes.data() + k, 8);
        h = mixed(h, v);
    }
    return h;
}

void set_environment(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::puts("recording_test: needs the player's path"), 2;
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::puts("recording_test: no Vulkan 1.3 here, skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    uint8_t* const memory = own_memory(1 << 20);
    if (!memory) return std::puts("recording_test: the test's address isn't free, skipped"), 77;
    std::error_code ec;
    const auto folder = std::filesystem::temp_directory_path(ec) / ("toad_recording_test_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder, ec);
    const std::string file = qilin::utf8_path(folder / "frames.rec"), out = qilin::utf8_path(folder / "played.txt");
    set_environment("TOAD_RENDER_RECORD", file + "@" + std::to_string(kFrom) + ":" + std::to_string(kFrames));

    PipelineOptions pipelines;
    pipelines.missing = MissingPipeline::wait;
    pipelines.disk_cache = pipelines.prewarm = pipelines.manifest = pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = options.height = kSize;
    qilin::host::Display display(options);
    attach(display);
    set_window_origin(1), set_depth_mode(1);

    nx::gpu::ShaderInfo vs, flat, textured;
    vs.stage = nx::gpu::Stage::vertex, vs.spirv = kFlatVert, vs.input_mask = 3;
    flat.stage = nx::gpu::Stage::fragment, flat.spirv = kFlatFrag, flat.uniform_buffers = kTint;
    textured.stage = nx::gpu::Stage::fragment, textured.spirv = kTexturedFrag, textured.textures = kTex;
    const ShaderStage flat_stages[] = {{&vs, nullptr}, {&flat, nullptr}}, textured_stages[] = {{&vs, nullptr}, {&textured, nullptr}};
    create_program(kFlat, flat_stages);
    create_program(kTextured, textured_stages);
    TextureDesc window;
    window.nvn_format = 0x25, window.width = window.height = kSize, window.render_target = window.window = true;
    create_texture(kWindow, window);
    uint8_t* const texels = memory + 0x10000;
    TextureDesc picture;
    picture.nvn_format = 0x25, picture.width = picture.height = 32, picture.stride = 128, picture.memory = texels, picture.storage_size = 4096;
    for (size_t k = 0; k < picture.storage_size; ++k) texels[k] = uint8_t(k * 7);
    create_texture(kPicture, picture);
    register_texture(1, 0, kPicture, {});
    register_sampler(2, 0, {});

    auto* const vertices = reinterpret_cast<float*>(memory);
    auto* const tint = reinterpret_cast<float*>(memory + 0x8000);
    auto* const indices = reinterpret_cast<uint16_t*>(memory + 0x9000);
    for (uint16_t k = 0; k < 4; ++k) indices[k] = k;
    uint64_t pictures = 1;
    for (uint32_t frame = 1; frame <= kFrom + kFrames + 1; ++frame) {
        const float x = -1 + 0.1f * float(frame);
        const float corners[4][2] = {{x, -0.5f}, {x + 0.8f, -0.5f}, {x + 0.8f, 0.5f}, {x, 0.5f}};
        for (size_t k = 0; k < 4; ++k) {
            const float v[8] = {corners[k][0], corners[k][1], 0, 1, k == 1 || k == 2 ? 1.0f : 0.0f, k >= 2 ? 1.0f : 0.0f, 0.5f, 1};
            std::memcpy(vertices + k * 8, v, sizeof v);
        }
        for (size_t k = 0; k < 4; ++k) tint[k] = 1.0f - 0.05f * float(frame * (k + 1) % 9);
        if (frame == kFrom + 4) {
            for (size_t k = 0; k < 4096; ++k) texels[k] = uint8_t(255 - texels[k]);
            texture_written(kPicture);
        }
        auto l = std::make_shared<CommandList>();
        l->commands = {SetRenderTargets{{kWindow}, 0, {}}, SetViewport{0, 0, kSize, kSize}, SetScissor{{0, 0, kSize, kSize}},
                       ClearColor{0, {0.1f, 0.2f, 0.3f, 1}, 0xF}, BindProgram{frame % 2 ? kFlat : kTextured}, SetTexturePool{1}, SetSamplerPool{2},
                       BindTexture{nx::gpu::Stage::fragment, 0, 0},
                       BindVertexBuffer{0, memory, 128}, l->keep(SetVertexAttribs{{{0x2e, 0, 0}, {0x2e, 0, 16}}}),
                       l->keep(SetVertexStreams{{{32, 0}}})};
        // (Bound before the recording starts and not again: it has to begin with what is held.)
        if (frame < kFrom) l->commands.push_back(BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(tint), 16});
        l->commands.push_back(DrawIndexed{7, 1, 8, reinterpret_cast<const uint8_t*>(indices), 0, 4, 0, 1});
        const std::shared_ptr<const CommandList> lists[] = {l};
        submit(lists);
        present(kWindow);
        pump();
        finish_to(0);
        if (frame > kFrom && frame <= kFrom + kFrames) pictures = checksum(screenshot().rgba, pictures);
    }
    detach();

    const std::string call = "\"" + std::string(argv[1]) + "\" \"" + file + "\" --rounds 1 --picture-every 1 > \"" + out + "\"";
#if defined(_WIN32)
    const int code = std::system(("\"" + call + "\"").c_str());
#else
    const int code = std::system(call.c_str());
#endif
    char want[32];
    std::snprintf(want, sizeof want, "pictures %016llx", static_cast<unsigned long long>(pictures));
    std::string line;
    int rounds = 0, right = 0;
    for (std::ifstream in(out); std::getline(in, line);)
        if (line.starts_with("round")) ++rounds, right += line.find(want) != line.npos;
    if (code || rounds != 2 || right != 2) {
        std::printf("recording_test: the player answered %d; %d of %d rounds with %s:\n", code, right, rounds, want);
        for (std::ifstream in(out); std::getline(in, line);) std::printf("  %s\n", line.c_str());
        return 1;
    }
    std::filesystem::remove(folder / "frames.rec", ec), std::filesystem::remove(folder / "played.txt", ec), std::filesystem::remove(folder, ec);
    std::puts("recording_test: all passed");
    return 0;
}
