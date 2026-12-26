// The renderer on a headless display: synthetic command lists replayed, the window texture presented and read back
// from the display, pixel by pixel. Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "nx/gpu/format.hpp"
#include "nx/gpu/texture.hpp"
#include "nx/render/pipelines.hpp"
#include "nx/render/present.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"
#include "render_internal.hpp"
#include "scene_motion.hpp"
#include "texture_data.hpp"
#include "timing.hpp"

namespace {

#include "test_spv.inc"
// The gpu library's alpha test shaders (alpha x / 8 at pixel column x, through its alpha test pass).
#include "../../gpu/tests/alpha_test_spv.inc"

using namespace nx::render;

constexpr uint32_t kW = 64, kH = 32;
constexpr uint32_t kRgba8 = 0x25, kDepth32f = 0x34;
constexpr TextureId kWindow = 0x1000, kTarget = 0x2000, kTiled = 0x3000, kPitch = 0x4000, kDepth = 0x5000;
constexpr TextureId kQuadrants = 0x6000, kImage = 0x7000, kTexels = 0x8000, kBacked = 0x9000,
                    kCleared = 0xA000, kVisiblePitch = 0xB000, kVisibleTiled = 0xC000, kCubeArray = 0xD000,
                    kVolume = 0xD100, kLayers = 0xD200;
constexpr uint32_t kRgba32f = 0x2e;  // vertex attributes
constexpr ProgramId kFlat = 1, kTextured = 2, kFill = 3, kInst = 4, kFillBuffer = 5, kBuffer = 6, kSwap = 7,
                    kCopies = 8, kCube = 9, kAlpha = 10, kBanks = 11;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("render_test: FAILED %s\n", what);
        ++failures;
    }
}

void check_texture_storage() {
    using detail::HostFormat;
    using detail::LinearData;
    using detail::linear_data;
    HostFormat format;
    format.vk = VK_FORMAT_R8_UNORM;
    format.bytes = 1;
    format.upload = true;
    const std::array<uint8_t, 18> pitched{1, 2, 3, 99, 99, 4, 5, 6, 99, 99, 7, 8, 9, 99, 99, 10, 11, 12};
    TextureDesc desc;
    desc.dim = Dim::D2Array;
    desc.width = 3;
    desc.height = 2;
    desc.depth = 2;
    desc.stride = 5;
    desc.memory = pitched.data();
    desc.storage_size = pitched.size();
    const std::vector<uint8_t> expected{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    LinearData out;
    expect(linear_data(desc, format, out) && out.bytes == expected && out.regions.size() == 1 &&
               out.regions[0].imageSubresource.layerCount == 2, "pitched upload contains all rows of both layers");
    desc.storage_size -= 1;
    expect(!linear_data(desc, format, out) && out.bytes.empty() && out.regions.empty(),
           "short pitched storage leaves no partially prepared upload");
    desc.stride = 3;
    desc.memory = expected.data();
    desc.storage_size = expected.size();
    expect(linear_data(desc, format, out) && out.bytes == expected, "tight pitched storage copies both layers in one range");
    desc.width = 1u << 30;
    desc.height = 1u << 29;
    desc.depth = 1;
    desc.stride = 0;
    expect(!linear_data(desc, format, out) && out.bytes.empty(), "large dimensions with tiny guest storage are rejected");

    nx::gpu::TextureDesc tiled_desc;
    tiled_desc.width = tiled_desc.height = 8;
    tiled_desc.levels = 2;
    tiled_desc.block_width = tiled_desc.block_height = 4;
    tiled_desc.bytes_per_element = 8;
    const nx::gpu::TextureLayout layout = nx::gpu::describe_texture(tiled_desc);
    std::vector<uint8_t> compressed(layout.tiled_size);
    for (const auto& level : layout.levels) {
        std::vector<uint8_t> solid_red(level.linear_layer_size, 0);
        for (size_t j = 0; j < solid_red.size(); j += 8) solid_red[j + 1] = 0xF8;
        expect(nx::gpu::swizzle(solid_red, std::span(compressed).subspan(level.tiled_offset, level.tiled_size), level.surface),
               "solid color fixture fills a compressed mip");
    }
    desc = {};
    desc.width = desc.height = 8;
    desc.levels = 2;
    desc.memory = compressed.data();
    desc.storage_size = compressed.size();
    format.vk = VK_FORMAT_R8G8B8A8_UNORM;
    format.nvn = 0x41;
    format.bytes = 8;
    format.block_width = format.block_height = 4;
    format.decode = uint8_t(nx::gpu::Decode::bc);
    expect(linear_data(desc, format, out) && out.regions.size() == 2 && out.bytes.size() == 320 &&
               out.regions[0].bufferOffset == 0 && out.regions[1].bufferOffset == 256,
           "the complete decoded mip chain uses one correctly sized upload buffer");
    bool red = out.bytes.size() == 320;
    for (size_t i = 0; red && i < out.bytes.size(); i += 4)
        red &= out.bytes[i] == 255 && out.bytes[i + 1] == 0 && out.bytes[i + 2] == 0 && out.bytes[i + 3] == 255;
    expect(red, "both compressed levels decode into their planned byte ranges");

    // Tight BC1 data can be decoded straight from guest storage, including the last array layer.
    const std::array<uint8_t, 16> two_blocks{0, 0xF8, 0, 0, 0, 0, 0, 0, 0x1F, 0, 0, 0, 0, 0, 0, 0};
    desc = {};
    desc.dim = Dim::D2Array;
    desc.width = desc.height = 4;
    desc.depth = 2;
    desc.stride = 8;
    desc.memory = two_blocks.data();
    desc.storage_size = two_blocks.size();
    expect(linear_data(desc, format, out) && out.bytes.size() == 128 &&
               out.bytes[0] == 255 && out.bytes[2] == 0 &&
               out.bytes[64] == 0 && out.bytes[66] == 255 &&
               out.regions.size() == 1 && out.regions[0].imageSubresource.layerCount == 2,
           "tight compressed storage decodes both layers directly");
}

void check_timing() {
    namespace fs = std::filesystem;
    auto file = fs::temp_directory_path() / fs::path(u8"qilin-timing-\u4fdd\u5b58-");
    file += std::to_string(std::random_device{}()) + ".csv";
#if defined(_WIN32)
    const wchar_t* prior = _wgetenv(L"TOAD_GPU_TIMING");
    const std::wstring original = prior ? prior : L"";
    const bool set = _wputenv_s(L"TOAD_GPU_TIMING", file.c_str()) == 0;
#else
    const char* prior = std::getenv("TOAD_GPU_TIMING");
    const std::optional<std::string> original = prior ? std::optional<std::string>(prior) : std::nullopt;
    const bool set = setenv("TOAD_GPU_TIMING", file.c_str(), 1) == 0;
#endif
    expect(set, "set a Unicode path for GPU timing");
    if (!set) return;
    {
        nx::render::detail::FrameTiming timing({}, 2);
        timing.reaped(1);
        timing.begin(VK_NULL_HANDLE, 0, 1);
        timing.begin(VK_NULL_HANDLE, 1, 1);
        timing.begin(VK_NULL_HANDLE, 1, 1);
        timing.reaped(0);
        timing.reaped(0);
        timing.presented(1, 0, {});
        timing.presented(2, 2'000'000, {});
        timing.presented(3, 1'000'000, {});
        for (uint64_t frame = 4; frame <= 24; ++frame)
            timing.presented(frame, frame * 1'000'000, {.posted_ns = frame * 1'000'000, .flipped_ns = frame * 1'000'000});
        timing.add_present(1, 3'000'000);
        timing.reaped(1);
        timing.break_interval();
        timing.presented(25, 100'000'000, {.posted_ns = 101'000'000, .flipped_ns = 102'000'000});
        timing.presented(26, 103'000'000, {.posted_ns = 103'000'000, .flipped_ns = 106'000'000});
    }
#if defined(_WIN32)
    _wputenv_s(L"TOAD_GPU_TIMING", original.c_str());
#else
    if (original) setenv("TOAD_GPU_TIMING", original->c_str(), 1);
    else unsetenv("TOAD_GPU_TIMING");
#endif
    std::ifstream csv(file);
    std::string row;
    expect(std::getline(csv, row) && row.starts_with("frame,wall_ms"), "timing CSV header");
    expect(std::getline(csv, row) && row.starts_with("1,0.000,0.000,0.000,2,0.000,3.000,"),
           "timing retains a pending frame for late results and counts each active slot once");
    expect(std::getline(csv, row) && row.starts_with("2,2.000,"), "timing measures an interval from time zero");
    expect(std::getline(csv, row) && row.starts_with("3,0.000,"), "timing does not wrap when a timestamp goes backwards");
    bool in_order = true;
    for (uint64_t frame = 4; frame <= 24; ++frame)
        in_order &= bool(std::getline(csv, row)) && row.starts_with(std::to_string(frame) + ",");
    expect(in_order, "timing keeps its rows in frame order");
    expect(std::getline(csv, row) && row.starts_with("25,0.000,0.000,") && row.ends_with(",0.000"),
           "the first frame after a pause does not include the wall, guest or flip interval");
    expect(std::getline(csv, row) && row.starts_with("26,3.000,2.000,") && row.ends_with(",4.000") &&
               !std::getline(csv, row), "profiling resumes timing from the first unpaused frame");
    csv.close();
    std::error_code ec;
    fs::remove(file, ec);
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

// Programs as the shader pack would give them, with the test's own SPIR-V (tests/shaders) and the bindings it uses.
const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};  // fragment c[3]: 18 * 1 + 1 + 3
const nx::gpu::TextureBinding kTex[] = {{2, 256, nx::gpu::kSampler2D, 0, 0xFFFFFFFFu, 8, 1, 0}};  // bound (-1): c[2]
const nx::gpu::TextureBinding kCubeTex[] = {{2, 256, nx::gpu::kSamplerCube, 0, 0xFFFFFFFFu, 8, 1, 0}};
const nx::gpu::StorageBuffer kColour[] = {{1, 0, 0, 0, 0x310, 0}};  // compute storage binding 0: c[0] 0x310
const nx::gpu::TextureBinding kImg[] = {{3, 0, nx::gpu::kSampler2D, 0, 2, 8, 1, 0}};
const nx::gpu::TextureBinding kTexelImage[] = {{3, 32, nx::gpu::kSamplerBuffer, 0, 2, 8, 1, 1u << 10}};
const nx::gpu::TextureBinding kTexelTexture[] = {{2, 384, nx::gpu::kSamplerBuffer, 0, 2, 8, 1, 0}};
const nx::gpu::StorageBuffer kWritten[] = {{1, 0, 0, 0, 0x310, 1}};  // flags bit 0: the shader writes it

nx::gpu::ShaderInfo info(nx::gpu::Stage stage, std::span<const uint32_t> spirv) {
    nx::gpu::ShaderInfo i;
    i.stage = stage;
    i.spirv = spirv;
    return i;
}

// Vertices: position (x, y, z, 1) and colour, 32 bytes each; a quad's four corners in order.
// Quads given with y down (-1 the top row, as the expected pixels are written), stored in NVN's clip space (+y up).
struct Vertices {
    std::vector<float> data;
    void quad(float x0, float y0, float x1, float y1, float z, float r, float g, float b, float a) {
        const float xs[4] = {x0, x1, x1, x0}, ys[4] = {-y0, -y0, -y1, -y1};
        for (int k = 0; k < 4; ++k) data.insert(data.end(), {xs[k], ys[k], z, 1, r, g, b, a});
    }
    const uint8_t* bytes() const { return reinterpret_cast<const uint8_t*>(data.data()); }
    uint64_t size() const { return data.size() * sizeof(float); }
};

PFN_vkCreateBufferView create_buffer_view;
uint32_t buffer_views_created = 0;
PFN_vkCmdBindPipeline bind_pipeline;
uint32_t pipelines_bound = 0;
// Binds of the pipeline that is bound already. (Another one may follow for the same state: a fast link's optimized
// replacement, taken as soon as a worker has it, so between any two draws.)
uint32_t pipelines_rebound = 0;
VkCommandBuffer last_bind_cmd = VK_NULL_HANDLE;
VkPipeline last_bind = VK_NULL_HANDLE;
PFN_vkUpdateDescriptorSets update_descriptors;
PFN_vkCmdBindDescriptorSets bind_descriptors;
uint32_t descriptor_batches = 0, texel_writes = 0, descriptor_sets_bound = 0;

VKAPI_ATTR void VKAPI_CALL count_descriptor_binds(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                                  VkPipelineLayout layout, uint32_t first, uint32_t count,
                                                  const VkDescriptorSet* sets, uint32_t offsets,
                                                  const uint32_t* dynamic_offsets) {
    descriptor_sets_bound += count;
    bind_descriptors(cmd, point, layout, first, count, sets, offsets, dynamic_offsets);
}

VKAPI_ATTR void VKAPI_CALL count_descriptor_update(VkDevice device, uint32_t count, const VkWriteDescriptorSet* writes,
                                                   uint32_t copies, const VkCopyDescriptorSet* copy_info) {
    ++descriptor_batches;
    for (uint32_t i = 0; i < count; ++i)
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) ++texel_writes;
    update_descriptors(device, count, writes, copies, copy_info);
}

VKAPI_ATTR void VKAPI_CALL count_pipeline_bind(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipeline pipeline) {
    ++pipelines_bound;
    if (cmd == last_bind_cmd && pipeline == last_bind) ++pipelines_rebound;
    last_bind_cmd = cmd, last_bind = pipeline;
    bind_pipeline(cmd, point, pipeline);
}

VKAPI_ATTR VkResult VKAPI_CALL count_buffer_view(VkDevice device, const VkBufferViewCreateInfo* info,
                                               const VkAllocationCallbacks* allocation, VkBufferView* view) {
    ++buffer_views_created;
    return create_buffer_view(device, info, allocation, view);
}

VKAPI_ATTR VkResult VKAPI_CALL readback_out_of_memory(VkDevice, const VkMemoryAllocateInfo*,
                                                         const VkAllocationCallbacks*, VkDeviceMemory*) {
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

void test_scene_reprojection() {
    using nx::render::detail::scene_frame_timing;
    const auto fast = scene_frame_timing(20'000'000, 10'000'000, 120, true);
    const auto delayed = scene_frame_timing(2'000'000'000, 10'000'000, 120, true);
    expect(std::abs(fast.milliseconds - 1000.0f / 120.0f) < 1e-4f && fast.milliseconds == delayed.milliseconds &&
               !fast.reset && !delayed.reset, "replay upscaling uses the frame grid regardless of render speed");
    const auto live = scene_frame_timing(43'000'000, 10'000'000, 60, false);
    expect(live.milliseconds == 33 && !live.reset, "live upscaling uses the measured scene interval");
    const auto resumed = scene_frame_timing(2'000'000'000, 10'000'000, 60, false);
    expect(std::abs(resumed.milliseconds - 1000.0f / 60.0f) < 1e-4f && resumed.reset,
           "a long live pause resets temporal history and restarts with the nominal interval");

    nx::SceneCapture current;
    current.camera = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    current.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1.02f, -2.02f, 0, 0, -1, 0};
    auto previous = current;
    const auto project = [&](const detail::Reprojection& m, float depth) {
        constexpr float x = kW / 2.0f, y = kH / 2.0f;
        const auto row = [&](int i) { return m[i] * x + m[i + 1] * y + m[i + 2] * depth + m[i + 3]; };
        return std::array{row(0) / row(12) - x, row(4) / row(12) - y};
    };
    auto motion = detail::scene_reprojection(current, previous, kW, kH, true);
    expect(motion && std::abs(project(*motion, 0.505f)[0]) < 0.01f &&
               std::abs(project(*motion, 0.505f)[1]) < 0.01f,
           "camera motion: a static camera has zero motion");
    previous.camera[3] = previous.camera[7] = 0.5f;
    motion = detail::scene_reprojection(current, previous, kW, kH, true);
    expect(motion && std::abs(project(*motion, 0.505f)[0] - 8) < 0.01f &&
               std::abs(project(*motion, 0.505f)[1] + 4) < 0.01f,
           "camera motion: the previous view's translation maps to pixels with Y down");
    current.projection[10] = previous.projection[10] = -1.01f;
    current.projection[11] = previous.projection[11] = -1.01f;
    motion = detail::scene_reprojection(current, previous, kW, kH, false);
    expect(motion && std::abs(project(*motion, 0.505f)[0] - 8) < 0.01f,
           "camera motion: NVN's zero-to-one clip depth reprojects the same position");
    auto scaled = current;
    for (float& part : scaled.projection) part *= 1e-20f;
    motion = detail::scene_reprojection(scaled, scaled, kW, kH, false);
    expect(motion && std::abs(project(*motion, 0.505f)[0]) < 0.01f,
           "camera motion: homogeneous scaling does not make a valid projection singular");

    detail::SceneHistory history;
    current.depth = 3;
    current.color = 4;
    expect(history.observe(current, 1, kW, kH, false, motion) && !motion, "camera history starts on the first capture");
    auto duplicate = current;
    duplicate.camera[3] = 0.5f;
    expect(!history.observe(duplicate, 1, kW, kH, false, motion), "a later capture cannot replace the one used for the frame");
    expect(history.observe(current, 2, kW, kH, false, motion) && motion &&
           std::abs(project(*motion, 0.505f)[0]) < 0.01f, "camera history uses the first capture of the previous frame");
    current.depth = 5;
    expect(history.observe(current, 3, kW, kH, false, motion) && !motion, "replacing the depth texture resets camera history");
    expect(history.observe(current, 5, kW, kH, false, motion) && !motion, "a gap resets camera history");
    current.projection = {};
    expect(!detail::scene_reprojection(current, previous, kW, kH, true),
           "camera motion: missing projection cannot use history");
}

}  // namespace

int main() {
    using nx::render::detail::scaled_present_crop;
    const Rect scaled_crop = scaled_present_crop({1, 1, 1, 1}, 4, 4, 6, 6);
    expect(scaled_crop.x == 1 && scaled_crop.y == 1 && scaled_crop.w == 2 && scaled_crop.h == 2,
           "present crop: scale both edges of a fractional crop");
    const Rect clipped_crop = scaled_present_crop({3, 3, UINT32_MAX, UINT32_MAX}, 4, 4, 6, 6);
    expect(clipped_crop.x == 4 && clipped_crop.y == 4 && clipped_crop.w == 2 && clipped_crop.h == 2,
           "present crop: clip large dimensions before scaling");
    const Rect small_crop = scaled_present_crop({1, 1, 1, 1}, 8, 8, 2, 2);
    expect(small_crop.x == 0 && small_crop.y == 0 && small_crop.w == 1 && small_crop.h == 1,
           "present crop: retain at least one pixel at reduced resolution");
    check_texture_storage();
    check_timing();
    if (failures) return 1;
    test_scene_reprojection();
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
    // Each check reads the picture of one frame: every draw waits for its pipeline (pipeline_test covers the others).
    nx::render::PipelineOptions pipelines;
    pipelines.missing = nx::render::MissingPipeline::wait;
    pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    attach(display);
    expect(screenshot().rgba.empty(), "no screenshot before a frame is presented");
    set_window_origin(1);  // NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT, as the game sets it
    set_anisotropy(16);    // (the samplers below are made with it: none is mipmapped, so none changes)
    // The post hooks: a present filter that passes the frame through, counting, and the view-retired hook.
    uint64_t filtered = 0, retired_views = 0;
    set_present_filter([&](VkCommandBuffer cmd, const PresentFrame& f) {
        filtered += cmd && f.image && f.view && f.width == kW && f.height == kH ? 1 : 0;
        return f;
    });
    set_view_retired([&](VkImageView view) { retired_views += view ? 1 : 0; });

    const TextureId oversized = 0xFEED;
    const uint64_t before_oversized = live_images();
    create_texture(oversized, target_desc(kRgba8, UINT32_MAX, kH, false));
    run({SetRenderTargets{{oversized}, 0, {}}, ClearColor{0, {1, 0, 0, 1}, 0xF}});
    finish();
    expect(live_images() == before_oversized, "oversized textures are declined before image creation");
    create_texture(oversized, target_desc(kRgba8, kW, kH, false));
    run({SetRenderTargets{{oversized}, 0, {}}, ClearColor{0, {1, 0, 0, 1}, 0xF}});
    finish();
    expect(live_images() == before_oversized + 1, "a valid replacement of a declined texture can render");
    destroy_texture(oversized);

    // 1. Clears: the whole window texture red, then a scissored green rectangle; a depth target alongside.
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    create_texture(kDepth, target_desc(kDepth32f, kW, kH, false));
    run({
        SetRenderTargets{{kWindow}, kDepth, {}},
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
    const auto allocate = vkAllocateMemory;
    vkAllocateMemory = readback_out_of_memory;
    const bool recovered = screenshot().rgba.empty();
    const auto debug_buffer = qilin::host::Buffer::try_host_readable(
        display.gpu(), 64, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    vkAllocateMemory = allocate;
    expect(recovered, "a screenshot allocation failure leaves rendering available");
    expect(!debug_buffer.buffer, "a debug readback allocation failure is recoverable");
    const Screenshot shot = screenshot();
    expect(shot.width == kW && shot.height == kH && shot.rgba.size() == size_t(kW) * kH * 4 &&
           is(shot.rgba, 0, 0, 255, 0, 0) && is(shot.rgba, 16, 8, 0, 255, 0),
           "the screenshot preserves the game image and channel order");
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
        SetRenderTargets{{kTarget}, 0, {}},
        ClearColor{0, {0, 0, 1, 1}, 0xF},
        SetScissor{{0, 0, 4, 4}},
        ClearColor{0, {1, 1, 0, 1}, 0xF},
        SetScissor{whole()},
        SetRenderTargets{{kWindow}, 0, {}},
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        CopyTexture{kTarget, kWindow, 0, 0, {0, 0, 32, 16}, {32, 16, 32, 16}, 0, 1, 0, 1, 0},
        CopyTexture{kTarget, kWindow, 0, 0, {0, 0, 8, 8}, {0, 0, 16, 16}, 0, 1, 0, 1, 0},  // 2x: the corner 8x8
        CopyTexture{kTarget, kWindow, 0, 0, {-4, 0, 8, 4}, {16, 0, 8, 4}, 0, 1, 0, 1, 0},  // clipped to 4 columns
        CopyTexture{kTarget, kWindow, 0, 0, {0, 0, 4, 4}, {24, 0, 4, 4}, 0, 0, 0, 1, 0},  // empty layer range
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
        expect(is(img, 25, 1, 0, 0, 0), "copy: a layer range with zero depth leaves the destination alone");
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
        CopyTexture{kTiled, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0},
        CopyTexture{kPitch, kWindow, 0, 0, {0, 0, 8, 4}, {48, 0, 8, 4}, 0, 1, 0, 1, 0},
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
    run({CopyTexture{kPitch, kWindow, 0, 0, {0, 0, 8, 4}, {48, 0, 8, 4}, 0, 1, 0, 1, 0}});
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 48, 0, 100, 100, 77) && is(img, 55, 3, 240, 220, 77), "texture_written: new texels");
    }

    // 5. The window texture announced again (replaced: its image is made anew at first use), then a game thread
    //    submits and presents ten frames, one ahead at most, and waits for them (finish) while the main thread pumps,
    //    sleeping in pump_wait while there's nothing to do.
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    const uint64_t before = presented();
    // Grow the producer batch before the first drain. Its final state must still win after the swap.
    for (unsigned i = 0; i < 256; ++i) run({SetScissor{{0, 0, 1, 1}}});
    run({SetScissor{whole()}});
    set_frames_ahead(1);  // low latency: a present waits until the one before it is replayed
    std::atomic<bool> game_done{false};
    std::thread game([&] {
        for (int k = 1; k <= 10; ++k) {
            run({SetRenderTargets{{kWindow}, 0, {}}, ClearColor{0, {0, float(k) / 10.0f, 0, 1}, 0xF}});
            present(kWindow);
        }
        finish();
        game_done = true;
    });
    while (!game_done) pump_wait(2000);  // (a main loop that sleeps while there's nothing to do)
    game.join();
    set_frames_ahead(2);
    expect(presented() == before + 10, "thread: ten presents counted by the time finish returned");
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 255, 0) && is(img, 60, 30, 0, 255, 0), "thread: the last frame shown");
    }

    set_frames_ahead(1);
    const uint64_t pending = fence() + 2;
    game_done = false;
    std::thread pending_game([&] {
        present(kWindow);
        present(kWindow);
        game_done = true;
    });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (fence() < pending && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    expect(fence() == pending && !game_done, "the second pending frame waits under the one-frame limit");
    set_frames_ahead(2);
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!game_done && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    expect(game_done, "a higher limit releases a waiting present before another frame is replayed");
    pump();
    pending_game.join();

    // 7. Draws. The flat program (vertex colour times a tint in the fragment stage's uniform buffer 0) on the window
    //    texture over a dark green clear: a red quad (QUADS, converted), green triangles from 8-bit indices
    //    (converted), and a half-transparent blue quad blended.
    set_depth_mode(1);  // NVN_DEPTH_MODE_NEAR_IS_ZERO: clip depth 0..1 as Vulkan's
    static const nx::gpu::ShaderInfo flat_vs = [] {
        auto i = info(nx::gpu::Stage::vertex, kFlatVert);
        i.input_mask = 3;
        return i;
    }();
    static const nx::gpu::ShaderInfo flat_fs = [] {
        auto i = info(nx::gpu::Stage::fragment, kFlatFrag);
        i.uniform_buffers = kTint;
        return i;
    }();
    static const nx::gpu::ShaderInfo textured_fs = [] {
        auto i = info(nx::gpu::Stage::fragment, kTexturedFrag);
        i.textures = kTex;
        return i;
    }();
    static const nx::gpu::ShaderInfo fill_cs = [] {
        auto i = info(nx::gpu::Stage::compute, kFillComp);
        i.local_size = {8, 8, 1};
        i.storage_buffers = kColour;
        i.images = kImg;
        return i;
    }();
    const ShaderStage flat[] = {{&flat_vs, nullptr}, {&flat_fs, nullptr}};
    const ShaderStage textured[] = {{&flat_vs, nullptr}, {&textured_fs, nullptr}};
    const ShaderStage fill[] = {{&fill_cs, nullptr}};
    create_program(kFlat, flat);
    create_program(kTextured, textured);
    create_program(kFill, fill);

    Vertices v;
    v.quad(-1, -1, 0, 1, 0.5f, 1, 0, 0, 1);       // 0-3: left half, red
    v.quad(0, -1, 1, 0, 0.5f, 0, 1, 0, 1);        // 4-7: top right, green (drawn as indexed triangles)
    v.quad(0, 0, 1, 1, 0.5f, 0, 0, 1, 0.5f);      // 8-11: bottom right, blue, alpha 0.5
    v.quad(-1, -1, 1, 1, 0.5f, 1, 0, 0, 1);       // 12-15: everything, red, z 0.5
    v.quad(-1, -1, 1, 1, 0.7f, 0, 1, 0, 1);       // 16-19: everything, green, z 0.7
    v.quad(-1, -1, 0, 1, 0.3f, 0, 0, 1, 1);       // 20-23: left half, blue, z 0.3
    v.quad(-1, -1, 1, 1, 0.0f, 1, 1, 1, 1);       // 24-27: everything, white
    v.quad(-1, 0.5f, -0.5f, 1, 0.0f, 0, 1, 1, 1); // 28-31: bottom left 16x8, cyan
    v.quad(-0.5f, -0.5f, 0.5f, 0.5f, 0.0f, 1, 1, 1, 1);  // 32-35: line loop
    const uint8_t indices[] = {4, 5, 6, 4, 6, 7};
    alignas(16) float tint[4] = {1, 1, 1, 1};
    const float yellow[4] = {1, 1, 0, 1};
    std::vector<uint8_t> yellow_bytes(sizeof yellow);
    std::memcpy(yellow_bytes.data(), yellow, sizeof yellow);
    const uint32_t indirect[4] = {4, 1, 28, 0};
    SetDepthStencil depth_less;
    depth_less.depth_test = true, depth_less.depth_func = 2;  // LESS  // count, instances, first vertex, first instance
    const std::vector<Command> setup = {
        SetRenderTargets{{kWindow}, 0, {}},
        SetViewport{0, 0, float(kW), float(kH)},
        SetScissor{whole()},
        BindProgram{kFlat},
        BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(tint), sizeof tint},
        BindVertexBuffer{0, v.bytes(), v.size()},
        SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
        SetVertexStreams{{{32, 0}}},
    };
    auto with_setup = [&](std::vector<Command> commands) {
        std::vector<Command> all = setup;
        all.insert(all.end(), commands.begin(), commands.end());
        return all;
    };
    run(with_setup({
        ClearColor{0, {0, 0.4f, 0, 1}, 0xF},
        Draw{7, 0, 4, 0, 1},
        DrawIndexed{4, 0, indices, sizeof indices, 0, 6, 0, 1},
        SetColorState{1},
        SetBlend{0, 5, 6, 5, 6, 1, 1},
        Draw{7, 8, 4, 0, 1},
        SetColorState{0},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 31, 31, 255, 0, 0), "draw: red quad on the left half");
        expect(is(img, 32, 0, 0, 255, 0) && is(img, 63, 15, 0, 255, 0), "draw: indexed 8-bit triangles, top right");
        expect(is(img, 32, 16, 0, 51, 128) && is(img, 63, 31, 0, 51, 128), "draw: blended blue over dark green");
    }

    run(with_setup({ClearColor{0, {0, 0, 0, 1}, 0xF}, Draw{2, 32, 4, 0, 1}}));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        bool left_edge = false;
        for (uint32_t x = 15; x <= 17; ++x) left_edge |= is(img, x, 16, 255, 255, 255);
        expect(left_edge && is(img, 32, 16, 0, 0, 0), "draw: line loop closes its left edge without filling");
    }

    static const nx::gpu::UniformBuffer kBanksUniforms[] = {{0, 19, 0, 0}, {0, 21, 2, 0}};
    static const nx::gpu::ShaderInfo banks_fs = [] {
        auto i = info(nx::gpu::Stage::fragment, kBanksFrag);
        i.uniform_buffers = kBanksUniforms;
        return i;
    }();
    const ShaderStage banks[] = {{&flat_vs, nullptr}, {&banks_fs, nullptr}};
    create_program(kBanks, banks);
    std::array<uint8_t, 128> storage{};
    run(with_setup({
        BindProgram{kBanks},
        BindStorageBuffer{nx::gpu::Stage::fragment, 0, storage.data(), 42},
        BindTexture{nx::gpu::Stage::fragment, 0, 17},
        SetScissor{{0, 0, kW / 2, kH}},
        Draw{7, 24, 4, 0, 1},
        BindStorageBuffer{nx::gpu::Stage::fragment, 0, storage.data(), 98},
        BindTexture{nx::gpu::Stage::fragment, 0, 211},
        SetScissor{{int32_t(kW / 2), 0, kW / 2, kH}},
        Draw{7, 24, 4, 0, 1},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 8, 8, 42, 17, 0) && is(img, 48, 8, 98, 211, 0),
               "draw: changing a binding preserves each draw's generated uniform banks");
    }
    destroy_program(kBanks);

    // 8. A depth test (less, against 1.0): red at z 0.5 everywhere, green at 0.7 rejected, blue at 0.3 on the left.
    //    Then the tint changed inline (UpdateUniformBuffer) and a white quad drawn through a scissor: yellow there
    //    only, the earlier draws keeping the old tint. Then an indirect draw of a cyan corner (yellow-tinted: green).
    run(with_setup({
        SetRenderTargets{{kWindow}, kDepth, {}},
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        ClearDepthStencil{1.0f, true, 0, 0},
        depth_less,
        Draw{7, 12, 4, 0, 1},
        Draw{7, 16, 4, 0, 1},
        Draw{7, 20, 4, 0, 1},
        SetDepthStencil{},
        UpdateUniformBuffer{reinterpret_cast<uint8_t*>(tint), yellow_bytes},
        SetScissor{{40, 4, 8, 8}},
        Draw{7, 24, 4, 0, 1},
        SetScissor{whole()},
        DrawIndirect{7, reinterpret_cast<const uint8_t*>(indirect), 1, 16},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 0, 255) && is(img, 31, 20, 0, 0, 255), "depth: the nearer blue quad on the left");
        expect(is(img, 36, 20, 255, 0, 0) && is(img, 63, 31, 255, 0, 0), "depth: red kept, green rejected");
        expect(is(img, 40, 4, 255, 255, 0) && is(img, 47, 11, 255, 255, 0), "update: the new tint, scissored");
        expect(is(img, 39, 4, 255, 0, 0) && is(img, 48, 11, 255, 0, 0), "scissor: nothing outside");
        expect(is(img, 0, 24, 0, 255, 0) && is(img, 15, 31, 0, 255, 0) && is(img, 16, 31, 0, 0, 255),
               "indirect: the corner");
    }

    // 9. A texture through the pools: a 2x2 pitch texture (red, green / blue, white) at texture pool index 5, a
    //    nearest sampler at sampler pool index 3, bound by handle (5 | 3 << 20) and sampled over the window.
    std::vector<uint8_t> quadrants(64, 0);
    const uint8_t texels[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
    for (int k = 0; k < 4; ++k) std::memcpy(quadrants.data() + (k / 2) * 32 + (k % 2) * 4, texels[k], 4);
    TextureDesc qd;
    qd.nvn_format = kRgba8;
    qd.width = qd.height = 2;
    qd.memory = quadrants.data();
    qd.storage_size = quadrants.size();
    qd.stride = 32;
    create_texture(kQuadrants, qd);
    TextureView view;
    view.nvn_format = kRgba8;
    register_texture(1, 5, kQuadrants, view);
    register_sampler(2, 3, SamplerDesc{});
    run(with_setup({
        BindProgram{kTextured},
        SetTexturePool{1},
        SetSamplerPool{2},
        BindTexture{nx::gpu::Stage::fragment, 0, 5 | 3u << 20},
        Draw{7, 12, 4, 0, 1},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 5, 20, 0, 0, 255) &&
                   is(img, 40, 20, 255, 255, 255),
               "texture: the four quadrants");
    }
    // 9b. A draw sampling its own target (the window at pool index 6): it reads the window as it was (a copy), so
    //     the quadrants stay, rather than a stand-in's zeros.
    register_texture(1, 6, kWindow, view);
    run(with_setup({
        BindProgram{kTextured},
        SetTexturePool{1},
        SetSamplerPool{2},
        BindTexture{nx::gpu::Stage::fragment, 0, 6 | 3u << 20},
        Draw{7, 12, 4, 0, 1},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 5, 20, 0, 0, 255) &&
                   is(img, 40, 20, 255, 255, 255),
               "feedback: a draw sampling its own target reads it as it was");
    }

    // 9c. A 2D array of six layers sampled as a cube (NVN's texture views allow it; the game's ambient cubes are
    //     such arrays): its texels, not a stand-in's zeros.
    {
        static const nx::gpu::ShaderInfo cube_fs = [] {
            auto i = info(nx::gpu::Stage::fragment, kCubeFrag);
            i.textures = kCubeTex;
            return i;
        }();
        static const nx::gpu::ShaderInfo cube_vs = [] {
            auto i = info(nx::gpu::Stage::vertex, kFlatVert);
            i.input_mask = 3;
            return i;
        }();
        const ShaderStage cube[] = {{&cube_vs, nullptr}, {&cube_fs, nullptr}};
        create_program(kCube, cube);
    }
    std::vector<uint8_t> faces(8192);  // 4x4 texels a layer, one GOB each (and room to spare): all green
    for (size_t k = 0; k < faces.size(); k += 4) faces[k] = 0, faces[k + 1] = 255, faces[k + 2] = 0, faces[k + 3] = 255;
    TextureDesc cd;
    cd.nvn_format = kRgba8;
    cd.dim = Dim::D2Array;
    cd.width = cd.height = 4;
    cd.depth = 6;
    cd.memory = faces.data();
    cd.storage_size = faces.size();
    create_texture(kCubeArray, cd);
    register_texture(1, 7, kCubeArray, view);
    run(with_setup({
        BindProgram{kCube},
        SetTexturePool{1},
        SetSamplerPool{2},
        BindTexture{nx::gpu::Stage::fragment, 0, 7 | 3u << 20},
        Draw{7, 12, 4, 0, 1},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 255, 0) && is(img, 40, 20, 0, 255, 0), "cube: a 2D array of six layers sampled as one");
    }
    destroy_program(kCube);
    destroy_texture(kCubeArray);

    // 9c'. One pass into eight targets, each a view of one layer (the game's volumes, drawn a slice a target): a 3D
    //      texture of eight slices and a square 2D array of eight layers. Slice or layer 0 is copied out (green),
    //      so every target drew into its own and none into 0 but target 0.
    for (const bool volume : {true, false}) {
        const TextureId id = volume ? kVolume : kLayers;
        TextureDesc vd = target_desc(kRgba8, 16, 16, false);
        vd.dim = volume ? Dim::D3 : Dim::D2Array;
        vd.depth = 8;
        create_texture(id, vd);
        SetRenderTargets targets{std::vector<TextureId>(8, id), 0, {}};
        for (uint32_t k = 0; k < 8; ++k) targets.views[k] = TargetView{0, k};
        std::vector<Command> commands{targets, ClearColor{0, {0, 1, 0, 1}, 0xF}};
        for (uint32_t k = 1; k < 8; ++k) commands.push_back(ClearColor{k, {0, 0, 1, 1}, 0xF});
        commands.push_back(SetRenderTargets{{kWindow}, 0, {}});
        commands.push_back(ClearColor{0, {1, 0, 0, 1}, 0xF});
        commands.push_back(CopyTexture{id, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0});
        run(commands);
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 0, 0, 0, 255, 0) && is(img, 15, 15, 0, 255, 0) && is(img, 16, 0, 255, 0, 0),
               volume ? "targets: eight slices of a 3D texture, slice 0 its own"
                      : "targets: eight layers of a 2D array, layer 0 its own");
        destroy_texture(id);
    }

    // 9d. The alpha test: a fragment program with the translator's pass (alpha x / 8 at pixel column x). GREATER
    //     than 0.5 keeps columns 5 and up; then ALWAYS (the colour state's default) keeps them all.
    {
        static const nx::gpu::ShaderInfo alpha_fs = [] {
            auto i = info(nx::gpu::Stage::fragment, kAlphaTestFrag);
            i.flags = nx::gpu::kHasAlphaTest;
            return i;
        }();
        static const nx::gpu::ShaderInfo alpha_vs = [] {
            auto i = info(nx::gpu::Stage::vertex, kFlatVert);
            i.input_mask = 3;
            return i;
        }();
        const ShaderStage alpha[] = {{&alpha_vs, nullptr}, {&alpha_fs, nullptr}};
        create_program(kAlpha, alpha);
    }
    SetColorState greater;
    greater.alpha_func = 5;  // GREATER
    run(with_setup({
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        BindProgram{kAlpha},
        greater,
        SetAlphaRef{0.5f},
        Draw{7, 12, 4, 0, 1},
        SetColorState{},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 0, 5, 0, 0, 0) && is(img, 4, 5, 0, 0, 0), "alpha test: alpha 0.5 and under discarded");
        expect(is(img, 5, 5, 255, 255, 255) && is(img, 40, 20, 255, 255, 255), "alpha test: greater than 0.5 kept");
    }
    run(with_setup({
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        BindProgram{kAlpha},
        SetAlphaRef{0.5f},
        Draw{7, 12, 4, 0, 1},
    }));
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 0, 5, 255, 255, 255) && is(img, 40, 20, 255, 255, 255), "alpha test: ALWAYS keeps alpha 0");
    }
    destroy_program(kAlpha);

    // 10. A masked clear (green only over blue: cyan), then a dispatch filling a 16x16 image (its left half the
    //     colour in a storage buffer, magenta; its right half cyan) copied into the corner.
    TextureDesc id = target_desc(kRgba8, 16, 16, false);
    create_texture(kImage, id);
    register_texture(1, 7, kImage, view);
    alignas(16) float magenta[4] = {1, 0, 1, 1};
    run({
        SetRenderTargets{{kWindow}, 0, {}},
        SetScissor{whole()},
        ClearColor{0, {0, 0, 1, 1}, 0xF},
        ClearColor{0, {1, 1, 1, 1}, 0x2},
        BindProgram{kFill},
        SetTexturePool{1},
        BindImage{nx::gpu::Stage::compute, 0, 7},
        BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(magenta), sizeof magenta},
        Dispatch{2, 2, 1},
        CopyTexture{kImage, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 20, 20, 0, 255, 255) && is(img, 63, 0, 0, 255, 255), "masked clear: green only");
        expect(is(img, 0, 0, 255, 0, 255) && is(img, 7, 15, 255, 0, 255), "dispatch: storage buffer colour");
        expect(is(img, 8, 0, 0, 255, 255) && is(img, 15, 15, 0, 255, 255), "dispatch: right half");
    }
    destroy_program(kFlat);
    destroy_program(kTextured);
    destroy_program(kFill);
    destroy_texture(kQuadrants);
    destroy_texture(kImage);
    pump();
    finish();

    // 11. Instancing: one 16-pixel-wide quad drawn four times, its offset per instance (stream 2) and its colour per
    //     two instances (stream 1, divisor 2): red, red, blue, blue across the window.
    static const nx::gpu::ShaderInfo inst_vs = [] {
        auto i = info(nx::gpu::Stage::vertex, kInstVert);
        i.input_mask = 7;
        return i;
    }();
    const ShaderStage inst[] = {{&inst_vs, nullptr}, {&flat_fs, nullptr}};
    create_program(kInst, inst);
    Vertices column;
    column.quad(-1, -1, -0.5f, 1, 0, 1, 1, 1, 1);
    const float offsets[4][4] = {{0, 0, 0, 0}, {0.5f, 0, 0, 0}, {1, 0, 0, 0}, {1.5f, 0, 0, 0}};
    const float colours[2][4] = {{1, 0, 0, 1}, {0, 0, 1, 1}};
    alignas(16) float white[4] = {1, 1, 1, 1};
    run({
        SetRenderTargets{{kWindow}, 0, {}},
        SetViewport{0, 0, float(kW), float(kH)},
        SetScissor{whole()},
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        BindProgram{kInst},
        BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(white), sizeof white},
        BindVertexBuffer{0, column.bytes(), column.size()},
        BindVertexBuffer{1, reinterpret_cast<const uint8_t*>(colours), sizeof colours},
        BindVertexBuffer{2, reinterpret_cast<const uint8_t*>(offsets), sizeof offsets},
        SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 1, 0}, {kRgba32f, 2, 0}}},
        SetVertexStreams{{{32, 0}, {16, 2}, {16, 1}}},
        Draw{7, 0, 4, 0, 4},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 0, 5, 255, 0, 0) && is(img, 31, 25, 255, 0, 0), "divisor: instances 0 and 1 red");
        expect(is(img, 32, 5, 0, 0, 255) && is(img, 63, 25, 0, 0, 255), "divisor: instances 2 and 3 blue");
    }

    // 12. Buffer textures: a dispatch writes four texels into an image buffer (written back to its memory once the
    //     GPU is done), then a draw samples them as a buffer texture, a texel per 16 columns.
    std::vector<uint8_t> texel_memory(16, 0);
    TextureDesc bd;
    bd.nvn_format = kRgba8;
    bd.dim = Dim::Buffer;
    bd.width = 4;
    bd.memory = texel_memory.data();
    bd.storage_size = texel_memory.size();
    create_texture(kTexels, bd);
    register_texture(1, 9, kTexels, view);
    static const nx::gpu::ShaderInfo fill_buffer_cs = [] {
        auto i = info(nx::gpu::Stage::compute, kFillBufferComp);
        i.local_size = {4, 1, 1};
        i.images = kTexelImage;
        return i;
    }();
    static const nx::gpu::ShaderInfo buffer_fs = [] {
        auto i = info(nx::gpu::Stage::fragment, kBufferFrag);
        i.textures = kTexelTexture;
        return i;
    }();
    const ShaderStage fill_buffer[] = {{&fill_buffer_cs, nullptr}};
    const ShaderStage buffer[] = {{&flat_vs, nullptr}, {&buffer_fs, nullptr}};
    create_program(kFillBuffer, fill_buffer);
    create_program(kBuffer, buffer);
    bind_pipeline = vkCmdBindPipeline;
    vkCmdBindPipeline = count_pipeline_bind;
    update_descriptors = vkUpdateDescriptorSets;
    vkUpdateDescriptorSets = count_descriptor_update;
    bind_descriptors = vkCmdBindDescriptorSets;
    vkCmdBindDescriptorSets = count_descriptor_binds;
    run({
        BindProgram{kFillBuffer},
        SetTexturePool{1},
        BindImage{nx::gpu::Stage::compute, 0, 9},
        Dispatch{1, 1, 1},
        Dispatch{1, 1, 1},
    });
    pump();
    finish();
    expect(pipelines_bound == 1, "dispatch: both dispatches reuse one pipeline bind");
    expect(descriptor_batches == 1, "dispatch: both dispatches reuse one descriptor update");
    expect(descriptor_sets_bound == 2, "dispatch: the shared uniform and image sets are bound once each");
    pipelines_bound = pipelines_rebound = descriptor_batches = descriptor_sets_bound = 0;
    last_bind_cmd = VK_NULL_HANDLE, last_bind = VK_NULL_HANDLE;
    {
        const uint8_t want[16] = {255, 0, 0, 255, 255, 255, 0, 255, 0, 255, 255, 255, 255, 0, 255, 255};
        expect(std::memcmp(texel_memory.data(), want, 16) == 0, "write-back: the image buffer's texels in memory");
    }
    create_buffer_view = vkCreateBufferView;
    vkCreateBufferView = count_buffer_view;
    run({
        SetRenderTargets{{kWindow}, 0, {}},
        SetScissor{whole()},
        BindProgram{kBuffer},
        SetTexturePool{1},
        BindTexture{nx::gpu::Stage::fragment, 0, 9},
        BindVertexBuffer{0, v.bytes(), v.size()},
        SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
        SetVertexStreams{{{32, 0}}},
        Draw{7, 12, 4, 0, 1},
        Draw{7, 12, 4, 0, 1},
        SetViewport{0, 0, float(kW), float(kH - 1)},
        Draw{7, 12, 4, 0, 1},
        SetViewport{0, 0, float(kW), float(kH)},
    });
    pump();
    vkCreateBufferView = create_buffer_view;
    vkCmdBindPipeline = bind_pipeline;
    vkUpdateDescriptorSets = update_descriptors;
    vkCmdBindDescriptorSets = bind_descriptors;
    if (pipelines_bound != 1) std::printf("render_test: draw: %u pipelines bound, %u twice\n", pipelines_bound, pipelines_rebound);
    expect(pipelines_rebound == 0 && (pipelines_bound == 1 || pipelines_bound == 2),
           "draw: no draw binds the bound pipeline again (one more may replace a fast link)");
    expect(descriptor_batches == 2 && texel_writes == 1,
           "draw: changing the viewport updates the support buffer without rewriting the texture set");
    expect(descriptor_sets_bound == 3, "draw: changing the support buffer does not rebind the texture set");
    expect(buffer_views_created == 1, "buffer texture: all draws reuse one view");
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 0, 5, 255, 0, 0) && is(img, 15, 25, 255, 0, 0) && is(img, 16, 5, 255, 255, 0) &&
                   is(img, 32, 5, 0, 255, 255) && is(img, 63, 25, 255, 0, 255),
               "buffer texture: four texels across");
    }

    // 13. A storage buffer the shader writes: red and blue swapped by a dispatch, in memory once finish() returns,
    //     then used as the flat program's tint over a white quad.
    alignas(16) float swapped[8] = {1, 0.5f, 0, 1};
    static const nx::gpu::ShaderInfo swap_cs = [] {
        auto i = info(nx::gpu::Stage::compute, kSwapComp);
        i.local_size = {1, 1, 1};
        i.storage_buffers = kWritten;
        return i;
    }();
    const ShaderStage swap[] = {{&swap_cs, nullptr}};
    create_program(kSwap, swap);
    auto& storage_limit = display.gpu().properties.limits.maxStorageBufferRange;
    const uint32_t saved_storage_limit = std::exchange(storage_limit, uint32_t(4 * sizeof(float)));
    run({
        BindProgram{kSwap},
        BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(swapped), sizeof swapped},
        Dispatch{1, 1, 1},
    });
    pump();
    swapped[4] = 7;  // a guest write after upload, before the shader's writes are copied back
    finish();
    storage_limit = saved_storage_limit;
    expect(swapped[0] == 0 && swapped[1] == 0.5f && swapped[2] == 1 && swapped[3] == 1,
           "write-back: the storage buffer in memory");
    expect(swapped[4] == 7, "write-back: bytes outside the storage descriptor stay untouched");
    create_program(kFlat, flat);
    run({
        SetRenderTargets{{kWindow}, 0, {}},
        SetScissor{whole()},
        BindProgram{kFlat},
        BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(swapped), sizeof swapped},
        BindVertexBuffer{0, v.bytes(), v.size()},
        SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
        SetVertexStreams{{{32, 0}}},
        Draw{7, 24, 4, 0, 1},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 128, 255) && is(img, 60, 30, 0, 128, 255), "write-back: the swapped colour drawn");
    }
    // 14. A geometry shader (each triangle twice, the copy moved right by half the target, red and blue swapped): the
    //     red left-half quad comes out blue on both halves. Then polygon modes: a quad's outline (LINE) and its
    //     corners (POINT), the corners at pixel centres. Each only where the device has the feature.
    const qilin::host::Gpu& gpu = display.gpu();
    static const nx::gpu::ShaderInfo copies_gs = info(nx::gpu::Stage::geometry, kCopiesGeom);
    const ShaderStage copies[] = {{&flat_vs, nullptr}, {&copies_gs, nullptr}, {&flat_fs, nullptr}};
    create_program(kCopies, copies);
    auto px = [](float x) { return x / 32.0f - 1.0f; };   // pixel x (64 wide) to clip x
    auto py = [](float y) { return y / 16.0f - 1.0f; };   // pixel y (32 high) to clip y
    Vertices outline;
    outline.quad(px(8.5f), py(8.5f), px(24.5f), py(16.5f), 0, 1, 1, 1, 1);   // 0-3
    outline.quad(px(40.5f), py(8.5f), px(56.5f), py(16.5f), 0, 1, 1, 1, 1);  // 4-7
    const std::vector<Command> flat_setup = {
        SetRenderTargets{{kWindow}, 0, {}},
        SetViewport{0, 0, float(kW), float(kH)},
        SetScissor{whole()},
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(white), sizeof white},
        SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
        SetVertexStreams{{{32, 0}}},
    };
    if (gpu.geometry_shader) {
        std::vector<Command> c = flat_setup;
        c.insert(c.end(), {BindProgram{kCopies}, BindVertexBuffer{0, v.bytes(), v.size()}, Draw{7, 0, 4, 0, 1}});
        run(std::move(c));
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 0, 255) && is(img, 31, 31, 0, 0, 255) && is(img, 32, 5, 0, 0, 255) &&
                   is(img, 63, 31, 0, 0, 255),
               "geometry: the triangles twice, blue");
    } else {
        std::puts("render_test: no geometry shaders on this device, section 14a skipped");
    }
    if (gpu.fill_mode_non_solid) {
        std::vector<Command> c = flat_setup;
        c.insert(c.end(), {BindProgram{kFlat}, BindVertexBuffer{0, outline.bytes(), outline.size()},
                           SetPolygon{0, 1, 1, 0}, Draw{7, 0, 4, 0, 1}, SetPolygon{0, 1, 0, 0}, Draw{7, 4, 4, 0, 1},
                           SetPolygon{0, 1, 2, 0}});
        run(std::move(c));
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 16, 8, 255, 255, 255) && is(img, 8, 12, 255, 255, 255), "line mode: the outline");
        expect(is(img, 20, 10, 0, 0, 0), "line mode: nothing inside");
        if (gpu.point_polygons) {
            expect(is(img, 40, 8, 255, 255, 255) && is(img, 56, 16, 255, 255, 255), "point mode: the corners");
            expect(is(img, 48, 8, 0, 0, 0) && is(img, 48, 12, 0, 0, 0), "point mode: no edges, nothing inside");
        } else {  // Metal
            expect(is(img, 48, 12, 255, 255, 255), "point mode on a device without it: drawn filled");
        }
    } else {
        std::puts("render_test: no point and line polygon modes on this device, section 14b skipped");
    }

    // 15. A texture with guest memory (zeros) cleared green on the GPU, then its memory announced written (a pool
    //     flushed whole): what was drawn stays, the stale guest copy isn't uploaded over it.
    std::vector<uint8_t> backing(16 * 64, 0);
    TextureDesc kd;
    kd.nvn_format = kRgba8;
    kd.width = kd.height = 16;
    kd.memory = backing.data();
    kd.storage_size = backing.size();
    kd.stride = 64;
    create_texture(kBacked, kd);
    run({SetRenderTargets{{kBacked}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF}});
    texture_written(kBacked);
    run({SetRenderTargets{{kWindow}, 0, {}}, ClearColor{0, {0, 0, 0, 1}, 0xF},
         CopyTexture{kBacked, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0}});
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 0, 0, 0, 255, 0) && is(img, 15, 15, 0, 255, 0) && is(img, 16, 0, 0, 0, 0),
               "drawn texture: a flush over its memory leaves what was drawn");
    }
    destroy_texture(kBacked);

    // 16. ClearTexture: a whole level blue (a transfer clear), a region red, and a corner's green channel only
    //     (both drawn), then copied into the window's corner.
    create_texture(kCleared, target_desc(kRgba8, 16, 16, false));
    auto words = [](float r, float g, float b, float a) {
        return std::array<uint32_t, 4>{std::bit_cast<uint32_t>(r), std::bit_cast<uint32_t>(g),
                                       std::bit_cast<uint32_t>(b), std::bit_cast<uint32_t>(a)};
    };
    auto clear_texture = [&](Rect rect, std::array<uint32_t, 4> value, uint32_t mask) {
        ClearTexture c;
        c.texture = kCleared;
        c.rect = rect;
        std::memcpy(c.value, value.data(), sizeof c.value);
        c.mask = mask;
        return c;
    };
    run({
        clear_texture({0, 0, 16, 16}, words(0, 0, 1, 1), 0xF),
        clear_texture({4, 4, 8, 8}, words(1, 0, 0, 1), 0xF),
        clear_texture({-2, -2, 6, 6}, words(1, 1, 1, 1), 0x2),
        SetRenderTargets{{kWindow}, 0, {}},
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        CopyTexture{kCleared, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 12, 12, 0, 0, 255) && is(img, 4, 0, 0, 0, 255) && is(img, 15, 15, 0, 0, 255),
               "clear texture: the whole level blue");
        expect(is(img, 4, 4, 255, 0, 0) && is(img, 11, 11, 255, 0, 0), "clear texture: the region red");
        expect(is(img, 0, 0, 0, 255, 255) && is(img, 3, 3, 0, 255, 255), "clear texture: green only, clipped");
        expect(is(img, 16, 0, 0, 0, 0), "clear texture: nothing outside");
    }
    destroy_texture(kCleared);
    pump();
    finish();

    //     A new target of the same size, in the memory the old one's image likely leaves (its frame is done):
    //     read before anything is drawn into it, it is zeros, not the old one's texels.
    create_texture(kCleared, target_desc(kRgba8, 16, 16, false));
    run({
        SetRenderTargets{{kWindow}, 0, {}},
        ClearColor{0, {1, 1, 1, 1}, 0xF},
        CopyTexture{kCleared, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 0, 0, 0, 0, 0) && is(img, 8, 8, 0, 0, 0) && is(img, 15, 15, 0, 0, 0),
               "new texture: zeros until drawn into");
        expect(is(img, 16, 0, 255, 255, 255), "new texture: nothing outside");
    }
    destroy_texture(kCleared);

    // 17. Textures in a CPU-visible pool: what the GPU drew goes back into their memory once the frame is done, in
    //     rows `stride` apart for a pitch texture and tiled for a block-linear one (a byte's GOB address).
    {
        std::vector<uint8_t> vis_pitch(8 * 48, 0), vis_tiled(512 * 2, 0);
        TextureDesc pv;
        pv.nvn_format = kRgba8;
        pv.width = 8, pv.height = 8;
        pv.memory = vis_pitch.data(), pv.storage_size = vis_pitch.size(), pv.stride = 48;
        pv.render_target = pv.cpu_visible = true;
        TextureDesc tv = pv;
        tv.width = 20, tv.height = 4;  // 80-byte rows: two GOBs across, one high
        tv.memory = vis_tiled.data(), tv.storage_size = vis_tiled.size(), tv.stride = 0, tv.block_height_log2 = 0;
        create_texture(kVisiblePitch, pv);
        create_texture(kVisibleTiled, tv);
        run({SetRenderTargets{{kVisiblePitch}, 0}, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF},
             SetRenderTargets{{kVisibleTiled}, 0}, ClearColor{0, {1, 0, 1, 1}, 0xF}});
        pump();
        finish();
        const auto texel = [](const std::vector<uint8_t>& m, uint64_t at, uint8_t r, uint8_t g, uint8_t b) {
            return m[at] == r && m[at + 1] == g && m[at + 2] == b && m[at + 3] == 255;
        };
        expect(texel(vis_pitch, 0, 0, 255, 0) && texel(vis_pitch, 7 * 48 + 28, 0, 255, 0) && vis_pitch[32] == 0,
               "CPU-visible vis_pitch target: drawn texels in its memory, row padding untouched");
        // Texel (19, 3): byte 76 of row 3, in the second GOB (512 bytes on).
        expect(texel(vis_tiled, 0, 255, 0, 255) && texel(vis_tiled, 512 + gob_bits(76 - 64, 3), 255, 0, 255),
               "CPU-visible block-linear target: drawn texels vis_tiled into its memory");

        std::fill(vis_pitch.begin(), vis_pitch.end(), uint8_t{0x6b});
        run({CopyTexture{0, kVisiblePitch, 0, 0, whole(), whole()}});
        finish();
        expect(std::ranges::all_of(vis_pitch, [](uint8_t byte) { return byte == 0x6b; }),
               "a dropped texture copy does not overwrite guest-visible memory");

        std::vector<uint8_t> replacement(vis_pitch.size(), 0x72);
        run({SetRenderTargets{{kVisiblePitch}, 0}, SetScissor{whole()}, ClearColor{0, {1, 0, 0, 1}, 0xF}});
        pv.memory = replacement.data();
        pv.levels = 2;
        create_texture(kVisiblePitch, pv);
        run({CopyTexture{kVisiblePitch, kVisibleTiled, 0, 0, {0, 0, 4, 4}, {0, 0, 4, 4}, 0, 1, 0, 1, 0}});
        finish();
        expect(std::ranges::all_of(replacement, [](uint8_t byte) { return byte == 0x72; }),
               "readback from a replaced texture never writes into its replacement");

        ClearTexture mip;
        mip.texture = kVisiblePitch;
        mip.level = 1;
        mip.rect = whole();
        run({mip});
        finish();
        expect(std::ranges::all_of(replacement, [](uint8_t byte) { return byte == 0x72; }),
               "clearing a lower mip leaves the base image's guest backing alone");
        destroy_texture(kVisiblePitch);
        destroy_texture(kVisibleTiled);
    }

    // Draw through an sRGB view, then switch to the same image's base format and draw on the right half.
    // The display reads stored values: 0.5 becomes 188 through sRGB and 128 through UNORM.
    {
        SetRenderTargets srgb{{kWindow}, 0, {}};
        srgb.views[0].nvn_format = 0x38;  // NVN_FORMAT_RGBA8_SRGB
        Vertices grey;
        grey.quad(-1, -1, 1, 1, 0, 0.5f, 0.5f, 0.5f, 1);
        run({srgb,
             SetViewport{0, 0, float(kW), float(kH)},
             SetScissor{whole()},
             ClearColor{0, {0, 0, 0, 1}, 0xF},
             BindProgram{kFlat},
             BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(white), sizeof white},
             BindVertexBuffer{0, grey.bytes(), grey.size()},
             SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
             SetVertexStreams{{{32, 0}}},
             Draw{7, 0, 4},
             SetScissor{{0, 0, 4, 4}},
             ClearColor{0, {0.25f, 0, 0, 1}, 0x1},
             SetRenderTargets{{kWindow}, 0, {}},
             SetScissor{{kW / 2, 0, kW / 2, kH}},
             Draw{7, 0, 4}});
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 8, 8, 188, 188, 188), "sRGB attachment view encodes the draw");
        expect(is(img, 1, 1, 137, 188, 188), "masked clear encodes only the written channel");
        expect(is(img, 48, 8, 128, 128, 128), "switching back to the UNORM attachment view");
    }

    for (ProgramId p : {kFlat, kInst, kFillBuffer, kBuffer, kSwap, kCopies}) destroy_program(p);
    destroy_texture(kTexels);
    pump();
    finish();

    // 6. Textures destroyed: their images go once the GPU is done.
    const uint64_t live = live_images();
    destroy_texture(kTarget);
    destroy_texture(kTiled);
    pump();
    finish();
    expect(live_images() == live - 2, "destroy: two images fewer");

    constexpr TextureId bgra_window = 0xB6AA;
    create_texture(bgra_window, target_desc(0x9a, kW, kH, true));  // NVN_FORMAT_BGRA8
    run({SetRenderTargets{{bgra_window}, 0, {}}, SetScissor{whole()}, ClearColor{0, {1, 0, 0.5f, 1}, 0xF}});
    present(bgra_window);
    finish();
    const auto bgra = screenshot();
    expect(bgra.rgba.size() == size_t(kW) * kH * 4 && is(bgra.rgba, 0, 0, 255, 0, 128),
           "BGRA screenshots put red and blue in PNG order");
    destroy_texture(bgra_window);
    finish();

    const uint64_t successful = presented();
    const auto before_missing = last_present();
    present(UINT64_MAX);  // no texture has this ID
    finish();
    const auto missing = last_present();
    expect(before_missing.has_image && missing.number == before_missing.number + 1 &&
               !missing.has_image && successful == presented(), "a missing render target advances only the present sequence");
    expect(filtered == presented(), "present filter: given every frame");
    detach();
    expect(retired_views >= 2, "view-retired hook: the present copies' views, at detach");
    display.present_again();
    expect(is(display.read_back(), kW / 2, kH / 2, 0, 0, 0), "the detached display can redraw without a borrowed image");
    set_present_filter({});
    set_view_retired({});
    finish();  // detached: returns at once
    if (failures) {
        std::printf("render_test: %d failed\n", failures);
        return 1;
    }
    std::puts("render_test: all passed");
    return 0;
}
