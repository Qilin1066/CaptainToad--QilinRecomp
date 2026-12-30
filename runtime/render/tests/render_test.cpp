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
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <set>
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
#include "replayer.hpp"
#include "scene_motion.hpp"
#include "texture_ahead.hpp"
#include "texture_data.hpp"
#include "timing.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

#include "test_spv.inc"
// The gpu library's alpha test shaders (alpha x / 8 at pixel column x, through its alpha test pass).
#include "../../gpu/tests/alpha_test_spv.inc"

using namespace nx::render;

constexpr uint32_t kW = 64, kH = 32;
constexpr uint32_t kRgba8 = 0x25, kDepth32f = 0x34;
// LDR void-extent block with a constant green colour.
constexpr std::array<uint8_t, 16> kGreenAstcBlock{0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                                 0, 0, 0xff, 0xff, 0, 0, 0xff, 0xff};
constexpr TextureId kWindow = 0x1000, kTarget = 0x2000, kTiled = 0x3000, kPitch = 0x4000, kDepth = 0x5000, kOwnDepth = 0x5800;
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
               out.regions[0].imageSubresource.layerCount == 2 && out.scratch.capacity() == 0,
           "native pitched upload contains all rows without decoder scratch");
    desc.storage_size -= 1;
    expect(!linear_data(desc, format, out) && out.bytes.empty() && out.regions.empty(),
           "short pitched storage leaves no partially prepared upload");
    const auto refuse = [](size_t) -> uint8_t* { return nullptr; };
    desc.storage_size = pitched.size();
    expect(!linear_data(desc, format, out, refuse) && out.regions.empty(),
           "repacked pitched upload handles a declined allocation");
    std::array<uint8_t, 35> padded{};
    for (size_t i = 0; i < padded.size(); ++i) padded[i] = uint8_t(i + 1);
    desc.width = 8, desc.stride = 9;
    desc.memory = padded.data(), desc.storage_size = padded.size();
    std::vector<uint8_t> staged;
    const auto place = [&](size_t size) { return staged.resize(size), staged.data(); };
    expect(linear_data(desc, format, out, place) && std::ranges::equal(staged, padded) && out.bytes.empty() &&
               out.regions.size() == 1 && out.regions.front().bufferRowLength == 9 &&
               out.regions.front().imageSubresource.layerCount == 2,
           "light padding can be kept in the staging copy across both layers");
    expect(!linear_data(desc, format, out, refuse) && out.regions.empty(),
           "direct pitched upload handles a declined allocation");
    desc.width = 3, desc.depth = 1, desc.stride = 10;
    format.bytes = 3;  // ten bytes is not a whole number of RGB texels
    expect(linear_data(desc, format, out, place) && out.regions.size() == 1 && out.regions.front().bufferRowLength == 0 &&
               staged.size() == 18 && staged[8] == 9 && staged[9] == 11 && staged.back() == 19,
           "pitch that does not contain whole texels still repacks the rows");
    desc.depth = 2;
    format.bytes = 1;
    desc.stride = 3;
    desc.memory = expected.data();
    desc.storage_size = expected.size();
    expect(linear_data(desc, format, out) && out.bytes == expected, "tight pitched storage copies both layers in one range");
    expect(!linear_data(desc, format, out, refuse) && out.regions.empty(),
           "tight upload handles a declined allocation");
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
    // Without decoding, straight to the memory asked for: the same bytes.
    format.nvn = 0x41;
    format.bytes = 8;
    format.block_width = format.block_height = 4;
    const uint8_t decoding = std::exchange(format.decode, uint8_t(nx::gpu::Decode::none));
    expect(linear_data(desc, format, out), "a compressed mip chain is laid out");
    std::vector<uint8_t> placed;
    LinearData direct;
    expect(linear_data(desc, format, direct, [&](size_t size) { return placed.resize(size), placed.data(); }) &&
               placed == out.bytes && direct.bytes.empty() && direct.regions.size() == out.regions.size(),
           "a texture written straight to its upload is the same");
    format.decode = decoding;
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

    placed.clear();
    expect(linear_data(desc, format, direct, [&](size_t size) { return placed.resize(size), placed.data(); }) &&
               direct.bytes.empty() && placed == out.bytes && direct.regions.size() == 2 &&
               direct.regions[1].bufferOffset == out.regions[1].bufferOffset,
           "software BC decoding writes both mips directly to the requested upload memory");
    expect(linear_data(desc, format, direct, refuse) && direct.bytes == out.bytes && direct.regions.size() == 2,
           "declined decoded placement falls back to ordinary CPU memory");

    {
        auto odd_shape = tiled_desc;
        odd_shape.width = odd_shape.height = 5;
        odd_shape.levels = 3;
        const auto odd_layout = nx::gpu::describe_texture(odd_shape);
        std::vector<uint8_t> blocks(odd_layout.tiled_size);
        for (const auto& level : odd_layout.levels) {
            std::vector<uint8_t> solid_red(level.linear_layer_size);
            for (size_t i = 0; i < solid_red.size(); i += 8) solid_red[i + 1] = 0xf8;
            expect(nx::gpu::swizzle(solid_red, std::span(blocks).subspan(level.tiled_offset, level.tiled_size), level.surface),
                   "odd BC fixture fills its tiled mip");
        }
        auto odd = desc;
        odd.width = odd.height = 5;
        odd.levels = 3;
        odd.memory = blocks.data();
        odd.storage_size = blocks.size();
        LinearData reused;
        reused.bytes.resize(132, 0x93);
        std::ranges::fill(reused.scratch.for_write(odd_layout.linear_size), uint8_t{0x93});
        const auto red_texels = [](std::span<const uint8_t> bytes) {
            for (size_t i = 0; i < bytes.size(); i += 4)
                if (bytes[i] != 255 || bytes[i + 1] != 0 || bytes[i + 2] != 0 || bytes[i + 3] != 255) return false;
            return true;
        };
        const std::span<const uint8_t> decoded = linear_data(odd, format, reused) ? std::span(reused.bytes) : std::span<uint8_t>{};
        expect(decoded.size() == 132 && reused.regions.size() == 3 && reused.regions[1].bufferOffset == 112 &&
                   red_texels(decoded.first(100)) && std::ranges::all_of(decoded.subspan(100, 12), [](uint8_t b) { return b == 0; }) &&
                   red_texels(decoded.subspan(112)),
               "reused decode buffers replace all mip texels and zero only the output alignment gap");
    }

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

    desc = {};
    desc.width = desc.height = 4;
    desc.stride = 16;
    desc.memory = kGreenAstcBlock.data();
    desc.storage_size = kGreenAstcBlock.size();
    format.bytes = 16;
    format.decode = uint8_t(nx::gpu::Decode::astc);
    placed.clear();
    expect(linear_data(desc, format, direct, [&](size_t size) { return placed.resize(size), placed.data(); }) &&
               direct.bytes.empty() && placed.size() == 64 && placed[0] == 0 && placed[1] == 255 && placed[3] == 255,
           "software ASTC decoding writes the requested upload memory");
    bool allocated = false;
    expect(!linear_data(desc, format, direct, [&](size_t) { allocated = true; return placed.data(); }, false, 63) &&
               !allocated && direct.bytes.empty() && direct.regions.empty(),
           "over-budget decoded texels are rejected before allocating output");
    format.block_width = 2;
    expect(!linear_data(desc, format, direct, [&](size_t) { allocated = true; return placed.data(); }) && !allocated,
           "a malformed ASTC footprint never exposes unwritten staging bytes");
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
const nx::gpu::TextureBinding kImg[] = {{3, 0, nx::gpu::kSampler2D, 0, 2, 8, 1, nx::gpu::kImageStore}};
const nx::gpu::TextureBinding kTexelImage[] = {{3, 32, nx::gpu::kSamplerBuffer, 0, 2, 8, 1, nx::gpu::kImageStore}};
const nx::gpu::TextureBinding kTexelTexture[] = {{2, 384, nx::gpu::kSamplerBuffer, 0, 2, 8, 1, 0}};
const nx::gpu::StorageBuffer kWritten[] = {{1, 0, 0, 0, 0x310, 1}};  // flags bit 0: the shader writes it

nx::gpu::ShaderInfo info(nx::gpu::Stage stage, std::span<const uint32_t> spirv) {
    nx::gpu::ShaderInfo i;
    i.stage = stage;
    i.spirv = spirv;
    return i;
}

// Memory as the guest's: whole pages of their own, whose faults the watch sees (null: only Windows sees them by itself).
uint8_t* guest_pages([[maybe_unused]] size_t size) {
#if defined(_WIN32)
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    return nullptr;
#endif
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
PFN_vkCmdClearColorImage clear_color_image;
uint32_t transfer_clears = 0;
VKAPI_ATTR void VKAPI_CALL count_transfer_clears(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                                const VkClearColorValue* color, uint32_t count,
                                                const VkImageSubresourceRange* ranges) {
    ++transfer_clears;
    clear_color_image(cmd, image, layout, color, count, ranges);
}
PFN_vkCmdBindPipeline bind_pipeline;
uint32_t pipelines_bound = 0;
// Binds of the pipeline that is bound already. (Another one may follow for the same state: a fast link's optimized
// replacement, taken as soon as a worker has it, so between any two draws.)
uint32_t pipelines_rebound = 0;
VkCommandBuffer last_bind_cmd = VK_NULL_HANDLE;
VkPipeline last_bind = VK_NULL_HANDLE;
PFN_vkCmdCopyImageToBuffer copy_image_to_buffer;
PFN_vkCmdCopyImage copy_image;
uint32_t feedback_copy_calls = 0, feedback_copy_levels = 0;
uint32_t feedback_copy_regions = 0;
VKAPI_ATTR void VKAPI_CALL count_feedback_copies(VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout,
                                                VkImage dst, VkImageLayout dst_layout, uint32_t count, const VkImageCopy* regions) {
    ++feedback_copy_calls;
    feedback_copy_regions += count;
    for (uint32_t i = 0; i < count; ++i) feedback_copy_levels |= 1u << regions[i].srcSubresource.mipLevel;
    copy_image(cmd, src, src_layout, dst, dst_layout, count, regions);
}
PFN_vkCreateBuffer create_recovery_buffer;
uint32_t large_recovery_buffers = 0, large_recovery_copies = 0;
VKAPI_ATTR VkResult VKAPI_CALL count_large_recovery_buffers(VkDevice device, const VkBufferCreateInfo* info,
                                                            const VkAllocationCallbacks* allocator, VkBuffer* buffer) {
    if (info->usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT && info->size == 4u * 1024 * 1024) ++large_recovery_buffers;
    return create_recovery_buffer(device, info, allocator, buffer);
}
uint32_t recovery_copies = 0, recovery_array_mips = 0, refreshed_recovery_mips = 0, pending_recovery_mips = 0;
VKAPI_ATTR VkResult VKAPI_CALL hold_recovery_fence(VkDevice, VkFence) { return VK_NOT_READY; }
VkImageAspectFlags recovery_depth_planes = 0;
VKAPI_ATTR void VKAPI_CALL count_recovery_copy(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                               VkBuffer buffer, uint32_t count, const VkBufferImageCopy* regions) {
    for (uint32_t i = 0; i < count; ++i) {
        const auto extent = regions[i].imageExtent;
        const auto& subresource = regions[i].imageSubresource;
        if (subresource.layerCount == 1 && subresource.mipLevel < 2) {
            if (extent.width == (32u >> subresource.mipLevel) && extent.height == extent.width)
                refreshed_recovery_mips |= 1u << subresource.mipLevel;
            if (extent.width == (64u >> subresource.mipLevel) && extent.height == (16u >> subresource.mipLevel))
                pending_recovery_mips |= 1u << subresource.mipLevel;
        }
        if (extent.width == 1024 && extent.height == 1024 && subresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT)
            ++large_recovery_copies;
        if (extent.width == 8 && extent.height == 8 && extent.depth == 1 && subresource.layerCount == 1) {
            if (subresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) ++recovery_copies;
            else recovery_depth_planes |= subresource.aspectMask;
        }
        if (subresource.layerCount == 2 && extent.depth == 1 && subresource.mipLevel < 2 &&
            extent.width == (8u >> subresource.mipLevel))
            recovery_array_mips |= 1u << subresource.mipLevel;
    }
    copy_image_to_buffer(cmd, image, layout, buffer, count, regions);
}

PFN_vkCmdBindIndexBuffer bind_test_index_buffer;
std::vector<std::pair<VkBuffer, VkDeviceSize>> test_u16_index_binds;

VKAPI_ATTR void VKAPI_CALL capture_u16_index_binds(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) {
    if (type == VK_INDEX_TYPE_UINT16) test_u16_index_binds.emplace_back(buffer, offset);
    bind_test_index_buffer(cmd, buffer, offset, type);
}

PFN_vkUpdateDescriptorSets update_descriptors;
PFN_vkCmdBindDescriptorSets bind_descriptors;
uint32_t descriptor_batches = 0, texel_writes = 0, descriptor_sets_bound = 0;
bool capture_support_offsets = false;
bool capture_split_offsets = false, split_offsets_bound = false;
bool capture_set_ranges = false;
std::vector<std::pair<uint32_t, uint32_t>> set_ranges;
std::vector<uint32_t> support_offsets;
VkDeviceSize static_tint_range = 0;
PFN_vkCmdSetViewport set_test_viewport;
VkViewport last_test_viewport{};

VKAPI_ATTR void VKAPI_CALL capture_viewport(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkViewport* viewports) {
    if (first == 0 && count) last_test_viewport = viewports[0];
    set_test_viewport(cmd, first, count, viewports);
}

VKAPI_ATTR void VKAPI_CALL count_descriptor_binds(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                                  VkPipelineLayout layout, uint32_t first, uint32_t count,
                                                  const VkDescriptorSet* sets, uint32_t offsets,
                                                  const uint32_t* dynamic_offsets) {
    descriptor_sets_bound += count;
    if (capture_set_ranges && point == VK_PIPELINE_BIND_POINT_GRAPHICS) set_ranges.emplace_back(first, count);
    if (capture_split_offsets && point == VK_PIPELINE_BIND_POINT_GRAPHICS && first == 0 && count == 2 && offsets == 3)
        split_offsets_bound = true;
    if (capture_support_offsets && point == VK_PIPELINE_BIND_POINT_GRAPHICS && !first && offsets)
        support_offsets.push_back(dynamic_offsets[0]);
    bind_descriptors(cmd, point, layout, first, count, sets, offsets, dynamic_offsets);
}

VKAPI_ATTR void VKAPI_CALL count_descriptor_update(VkDevice device, uint32_t count, const VkWriteDescriptorSet* writes,
                                                   uint32_t copies, const VkCopyDescriptorSet* copy_info) {
    ++descriptor_batches;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& write = writes[i];
        if (write.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) ++texel_writes;
        if (write.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && write.dstBinding == 22)
            static_tint_range = write.pBufferInfo->range;
    }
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

// What the renderer asks of the driver, counted, and refused where a check says so.
struct Driver {
    PFN_vkCreateImage create_image;
    PFN_vkAllocateMemory allocate;
    PFN_vkCreateImageView create_view;
    PFN_vkCreateSampler create_sampler;
    PFN_vkCmdPipelineBarrier2 barrier;
    PFN_vkCmdBeginRendering begin;
    uint32_t closed = 0, open = 0;  // colour images made: of two formats at most and not for shaders to write, or of any
    std::vector<VkImage> transfer_images;
    uint32_t transfer_views = 0;
    uint32_t barriers = 0, passes = 0, graphics_compute_waits = 0, split_mip_transitions = 0;
    uint32_t shader_read_rebarriers = 0, attachment_reads = 0;
    uint32_t mixed_mip_batches = 0, overlapping_mip_batches = 0, opposing_mip_batches = 0;
    uint32_t disjoint_mip_batches = 0;
    VkExtent2D last_render_extent{};
    VkImageAspectFlags last_depth_clear_aspects = 0;
    VkClearDepthStencilValue last_depth_clear{};
    uint32_t anisotropic_samplers = 0;
    int refuse_memory = 0, refuse_views = 0, refuse_samplers = 0;  // the next so many calls: out of memory
    int unsupported_views = 0;
} driver;

VKAPI_ATTR VkResult VKAPI_CALL watched_image(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* a, VkImage* out) {
    const auto* next = static_cast<const VkBaseInStructure*>(info->pNext);
    const bool list = next && next->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    if (list && !(info->usage & VK_IMAGE_USAGE_STORAGE_BIT)) ++driver.closed;
    else if (info->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ++driver.open;
    const VkResult result = driver.create_image(device, info, a, out);
    constexpr VkImageUsageFlags transfer = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (result == VK_SUCCESS && info->usage == transfer && !info->flags && !info->pNext)
        driver.transfer_images.push_back(*out);
    return result;
}
VKAPI_ATTR VkResult VKAPI_CALL watched_memory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* a, VkDeviceMemory* out) {
    if (driver.refuse_memory > 0 && info->allocationSize >= (64u << 20)) return --driver.refuse_memory, VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return driver.allocate(device, info, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL watched_view(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* a, VkImageView* out) {
    if (std::ranges::find(driver.transfer_images, info->image) != driver.transfer_images.end()) ++driver.transfer_views;
    if (driver.unsupported_views > 0) return --driver.unsupported_views, VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (driver.refuse_views > 0) return --driver.refuse_views, VK_ERROR_OUT_OF_HOST_MEMORY;
    return driver.create_view(device, info, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL watched_sampler(VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* a, VkSampler* out) {
    if (driver.refuse_samplers > 0) return --driver.refuse_samplers, VK_ERROR_OUT_OF_HOST_MEMORY;
    if (info->anisotropyEnable) ++driver.anisotropic_samplers;
    return driver.create_sampler(device, info, a, out);
}
VKAPI_ATTR void VKAPI_CALL watched_barrier(VkCommandBuffer cmd, const VkDependencyInfo* info) {
    ++driver.barriers;
    bool whole = false, partial = false, overlap = false, opposing = false, disjoint = false;
    for (uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i) {
        const auto& barrier = info->pImageMemoryBarriers[i];
        if (barrier.subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS) {
            whole = true;
        } else {
            partial = true;
            for (uint32_t j = 0; j < info->imageMemoryBarrierCount; ++j) {
                const auto& other = info->pImageMemoryBarriers[j];
                overlap |= other.image == barrier.image && other.subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS;
                if (j < i && other.image == barrier.image && barrier.subresourceRange.levelCount == 1 &&
                    other.subresourceRange.levelCount == 1 && other.oldLayout != other.newLayout &&
                    other.oldLayout == barrier.newLayout && other.newLayout == barrier.oldLayout) {
                    const bool same_mip = other.subresourceRange.baseMipLevel == barrier.subresourceRange.baseMipLevel;
                    opposing |= same_mip;
                    disjoint |= !same_mip;
                }
            }
        }
        if (barrier.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            barrier.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            ++driver.shader_read_rebarriers;
        if (barrier.oldLayout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL &&
            barrier.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            ++driver.attachment_reads;
        if (barrier.subresourceRange.levelCount == 1 && barrier.oldLayout != barrier.newLayout &&
            (barrier.oldLayout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL || barrier.newLayout == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL))
            ++driver.split_mip_transitions;
    }
    if (whole && partial) ++driver.mixed_mip_batches;
    if (overlap) ++driver.overlapping_mip_batches;
    if (opposing) ++driver.opposing_mip_batches;
    if (disjoint) ++driver.disjoint_mip_batches;
    for (uint32_t i = 0; i < info->memoryBarrierCount; ++i) {
        const auto& barrier = info->pMemoryBarriers[i];
        if (barrier.srcStageMask == VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT &&
            barrier.dstStageMask == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT)
            ++driver.graphics_compute_waits;
    }
    driver.barrier(cmd, info);
}
VKAPI_ATTR void VKAPI_CALL watched_pass(VkCommandBuffer cmd, const VkRenderingInfo* info) {
    ++driver.passes;
    driver.last_render_extent = info->renderArea.extent;
    driver.last_depth_clear_aspects = 0;
    if (info->pDepthAttachment && info->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
        driver.last_depth_clear_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
        driver.last_depth_clear.depth = info->pDepthAttachment->clearValue.depthStencil.depth;
    }
    if (info->pStencilAttachment && info->pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
        driver.last_depth_clear_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        driver.last_depth_clear.stencil = info->pStencilAttachment->clearValue.depthStencil.stencil;
    }
    driver.begin(cmd, info);
}

// The upload chunks (buffers of 8 MiB) there are.
struct Chunks {
    PFN_vkCreateBuffer create = nullptr;
    PFN_vkDestroyBuffer destroy = nullptr;
    std::set<VkBuffer> made;
} chunks;
VKAPI_ATTR VkResult VKAPI_CALL chunk_made(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* a, VkBuffer* out) {
    const VkResult r = chunks.create(device, info, a, out);
    if (r == VK_SUCCESS && info->size == 8u << 20) chunks.made.insert(*out);
    return r;
}
VKAPI_ATTR void VKAPI_CALL chunk_gone(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* a) {
    chunks.made.erase(buffer);
    chunks.destroy(device, buffer, a);
}

// The buffers' sizes, and the descriptors written that reach past their buffer's end.
struct BufferEnds {
    PFN_vkCreateBuffer create = nullptr;
    PFN_vkUpdateDescriptorSets update = nullptr;
    std::map<VkBuffer, VkDeviceSize> sizes;
    uint32_t seen = 0, past = 0;
} ends;
VKAPI_ATTR VkResult VKAPI_CALL measured_buffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* a, VkBuffer* out) {
    const VkResult r = ends.create(device, info, a, out);
    if (r == VK_SUCCESS) ends.sizes[*out] = info->size;
    return r;
}
VKAPI_ATTR void VKAPI_CALL measured_sets(VkDevice device, uint32_t n, const VkWriteDescriptorSet* w, uint32_t copies, const VkCopyDescriptorSet* c) {
    for (uint32_t i = 0; i < n; ++i)
        for (uint32_t k = 0; w[i].pBufferInfo && k < w[i].descriptorCount; ++k) {
            const VkDescriptorBufferInfo& b = w[i].pBufferInfo[k];
            const auto at = ends.sizes.find(b.buffer);
            if (at == ends.sizes.end() || b.range == VK_WHOLE_SIZE) continue;
            ++ends.seen;
            ends.past += b.offset + b.range > at->second;
        }
    ends.update(device, n, w, copies, c);
}

void watch_driver(bool on) {
    const auto swap = [on](auto& entry, auto& kept, auto ours) {
        if (on) kept = std::exchange(entry, ours);
        else entry = kept;
    };
    swap(vkCreateImage, driver.create_image, watched_image);
    swap(vkAllocateMemory, driver.allocate, watched_memory);
    swap(vkCreateImageView, driver.create_view, watched_view);
    swap(vkCreateSampler, driver.create_sampler, watched_sampler);
    swap(vkCmdPipelineBarrier2, driver.barrier, watched_barrier);
    swap(vkCmdBeginRendering, driver.begin, watched_pass);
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
    const auto reproject = [](const nx::SceneCapture& now, const nx::SceneCapture& before, bool minus_w) {
        detail::SceneHistory history;
        std::optional<detail::Reprojection> result;
        history.observe(before, 1, kW, kH, minus_w, result);
        history.observe(now, 2, kW, kH, minus_w, result);
        return result;
    };
    const auto project = [&](const detail::Reprojection& m, float depth) {
        constexpr float x = kW / 2.0f, y = kH / 2.0f;
        const auto row = [&](int i) { return m[i] * x + m[i + 1] * y + m[i + 2] * depth + m[i + 3]; };
        return std::array{row(0) / row(12) - x, row(4) / row(12) - y};
    };
    auto motion = reproject(current, previous, true);
    expect(motion && std::abs(project(*motion, 0.505f)[0]) < 0.01f &&
               std::abs(project(*motion, 0.505f)[1]) < 0.01f,
           "camera motion: a static camera has zero motion");
    previous.camera[3] = previous.camera[7] = 0.5f;
    motion = reproject(current, previous, true);
    expect(motion && std::abs(project(*motion, 0.505f)[0] - 8) < 0.01f &&
               std::abs(project(*motion, 0.505f)[1] + 4) < 0.01f,
           "camera motion: the previous view's translation maps to pixels with Y down");
    current.projection[10] = previous.projection[10] = -1.01f;
    current.projection[11] = previous.projection[11] = -1.01f;
    motion = reproject(current, previous, false);
    expect(motion && std::abs(project(*motion, 0.505f)[0] - 8) < 0.01f,
           "camera motion: NVN's zero-to-one clip depth reprojects the same position");
    auto scaled = current;
    for (float& part : scaled.projection) part *= 1e-20f;
    motion = reproject(scaled, scaled, false);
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

    auto collapsed = current;
    collapsed.projection[0] = 0;
    expect(history.observe(collapsed, 6, kW, kH, false, motion) && !motion,
           "camera history cannot use a current projection that collapses the horizontal axis");
    expect(history.observe(current, 7, kW, kH, false, motion) && !motion,
           "camera history resets when the previous projection collapsed an axis");
    expect(history.observe(current, 8, kW, kH, false, motion) && motion,
           "camera history rebuilds after two consecutive usable projections");

    auto missing = current;
    missing.projection = {};
    expect(!reproject(missing, current, true),
           "camera motion: missing projection cannot use history");
}

void check_retired_detached_textures(qilin::host::Display& display) {
    constexpr TextureId window = 0xE700, queued = 0xE701, carried = 0xE702, replacement = 0xE703;
    std::array<uint8_t, 4 * 4 * 4> pages{};
    const auto fill = [&](uint8_t r, uint8_t g) {
        for (size_t i = 0; i < pages.size(); i += 4) {
            pages[i] = r;
            pages[i + 1] = g;
            pages[i + 3] = 255;
        }
    };
    const auto draw = [&](TextureId old, TextureId fresh) {
        run({SetRenderTargets{{window}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 0, 0, 1}, 0xF},
             CopyTexture{old, window, 0, 0, {0, 0, 4, 4}, {0, 0, 4, 4}},
             CopyTexture{fresh, window, 0, 0, {0, 0, 4, 4}, {4, 0, 4, 4}}});
        present(window);
        finish();
        return display.read_back();
    };
    const auto address = reinterpret_cast<uint64_t>(pages.data());
    TextureDesc source;
    source.nvn_format = kRgba8;
    source.width = source.height = 4;
    source.memory = pages.data();
    source.storage_size = pages.size();
    source.stride = 16;

    detach();
    create_texture(window, target_desc(kRgba8, kW, kH, true));
    fill(255, 0);
    create_texture(queued, source);
    memory_leaving(address + pages.size() - 1, 1);  // Even partial loss makes this snapshot unreadable.
    fill(0, 255);
    create_texture(carried, source);  // Same host address, a new texture posted after retirement.
    attach(display);
    const auto after_queue = draw(queued, carried);
    expect(is(after_queue, 0, 0, 0, 0, 0) && is(after_queue, 4, 0, 0, 255, 0),
           "detached retirement: queued old memory is withdrawn while its newly mapped replacement renders");

    detach();
    std::array retiring{MemoryRange::from_size(address + pages.size(), 1), MemoryRange::from_size(address + 17, 4),
                        MemoryRange::from_size(address, 32), MemoryRange::from_size(address + 20, 0)};
    memory_leaving(retiring);
    fill(255, 0);
    create_texture(replacement, source);
    attach(display);
    const auto after_reattach = draw(carried, replacement);
    expect(is(after_reattach, 0, 0, 0, 0, 0) && is(after_reattach, 4, 0, 255, 0, 0),
           "detached retirement: carried textures cannot reuse the retired pointer after attachment");
    for (const TextureId id : {queued, carried, replacement, window}) destroy_texture(id);
    finish();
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
        filtered += cmd && f.image && f.view && (f.width == kW || f.width == kW / 2) && f.height == kH ? 1 : 0;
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

    // Keep the exact scissor while changing the origin. The second clear goes to the bottom.
    run({SetScissor{{4, 0, 4, 4}}, ClearColor{0, {0, 1, 0, 1}, 0xF}});
    finish();
    set_window_origin(0);
    run({ClearColor{0, {0, 0, 1, 1}, 0xF}, SetScissor{whole()}});
    present(kWindow);
    pump();
    finish();
    set_window_origin(1);
    {
        const auto img = display.read_back();
        expect(is(img, 5, 1, 0, 255, 0) && is(img, 5, kH - 2, 0, 0, 255),
               "clear: changing window origin invalidates the unchanged scissor");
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
        CopyTexture{kTarget, kWindow, 9, 0, {0, 0, 4, 4}, {24, 4, 4, 4}},
        CopyTexture{kTarget, kWindow, 0, 9, {0, 0, 4, 4}, {28, 4, 4, 4}},
        SetScissor{{62, 0, 2, 4}},
        ClearColor{0, {1, 0, 0, 1}, 0xF},
        SetScissor{whole()},
        CopyTexture{kWindow, kWindow, 0, 0, {62, 0, 8, 4}, {56, 0, 8, 4}},
        CopyTexture{kWindow, kWindow, 0, 0, {61, 0, 8, 4}, {62, 0, 8, 4}},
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
        expect(is(img, 25, 5, 0, 0, 0) && is(img, 29, 5, 0, 0, 0),
               "copy: an invalid source or destination mip leaves the destination alone");
        expect(is(img, 56, 0, 255, 0, 0) && is(img, 57, 3, 255, 0, 0) && is(img, 58, 0, 0, 0, 0),
               "copy: a clipped self-copy transfers the disjoint part of the image");
        expect(is(img, 61, 0, 0, 0, 0) && is(img, 62, 0, 255, 0, 0) && is(img, 63, 3, 255, 0, 0),
               "copy: a clipped self-copy with real overlap leaves the image alone");
    }
    {
        VkFormatProperties features{};
        vkGetPhysicalDeviceFormatProperties(display.gpu().physical, VK_FORMAT_R8G8B8A8_UNORM, &features);
        constexpr VkFormatFeatureFlags blit_features = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        if ((features.optimalTilingFeatures & blit_features) == blit_features) {
            constexpr TextureId line = 0x22300, volume = 0x22301, layers = 0x22302;
            auto desc = target_desc(kRgba8, 8, 1, false);
            desc.dim = Dim::D1;
            create_texture(line, desc);
            desc.height = 8;
            desc.depth = 3;
            desc.dim = Dim::D3;
            create_texture(volume, desc);
            desc.dim = Dim::D2Array;
            create_texture(layers, desc);
            ClearTexture red, blue, green;
            red.texture = line; red.rect = {0, 0, 8, 1}; red.value[0] = red.value[3] = std::bit_cast<uint32_t>(1.0f);
            blue.texture = volume; blue.rect = {0, 0, 8, 8}; blue.value[2] = blue.value[3] = std::bit_cast<uint32_t>(1.0f);
            green.texture = layers; green.rect = blue.rect; green.layers = 3;
            green.value[1] = green.value[3] = std::bit_cast<uint32_t>(1.0f);
            watch_driver(true);
            run({red, blue, green,
                 SetRenderTargets{{kWindow}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 0, 0, 1}, 0xF},
                 CopyTexture{layers, volume, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}, 0, 1, 2, 1},
                 CopyTexture{volume, layers, 0, 0, {0, 0, 4, 4}, {0, 0, 8, 8}, 1, 2, 1, 2},
                 CopyTexture{layers, kWindow, 0, 0, {0, 0, 8, 8}, {16, 0, 8, 8}, 1, 1},
                 CopyTexture{layers, kWindow, 0, 0, {0, 0, 8, 8}, {24, 0, 8, 8}, 2, 1},
                 CopyTexture{line, kWindow, 0, 0, {0, 0, 8, 1}, {0, 0, 8, 1}},
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 4, 4}, {32, 0, 8, 8}, 1, 1},
                 CopyTexture{layers, volume, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}, 0, 1, 1, 1},
                 CopyTexture{layers, volume, 0, 0, {0, 0, 8, 8}, {2, 2, 4, 4}, 0, 2, 0, 2},
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 8, 8}, {0, 8, 8, 8}, 0, 1},
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 8, 8}, {8, 8, 8, 8}, 1, 1},
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 8, 8}, {16, 8, 8, 8}, 2, 1},
                 CopyTexture{volume, layers, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}, 0, 2, 1, 2},
                 CopyTexture{layers, kWindow, 0, 0, {0, 0, 8, 8}, {24, 8, 8, 8}, 1, 1}});
            present(kWindow);
            pump();
            finish();
            const auto img = display.read_back();
            expect(is(img, 7, 0, 255, 0, 0) && is(img, 7, 1, 0, 0, 0),
                   "copy: equally sized 1D and 2D regions use a blit");
            expect(is(img, 19, 3, 0, 0, 255) && is(img, 27, 3, 0, 255, 0),
                   "copy: scaled volume slices reach the selected array layers");
            expect(is(img, 35, 3, 0, 0, 255), "copy: a single scaled volume slice can still go directly to a base layer");
            expect(is(img, 3, 11, 0, 255, 0) && is(img, 0, 8, 0, 0, 255) &&
                   is(img, 11, 11, 0, 0, 255) && is(img, 8, 8, 0, 255, 0) && is(img, 19, 11, 0, 255, 0),
                   "copy: scaled array layers update only the selected volume slices and rectangle");
            expect(is(img, 27, 11, 0, 255, 0) && is(img, 24, 8, 0, 0, 255),
                   "copy: a direct multislice copy preserves the staged blit's result");
            // Reuse the prior submission's staging, then replace it and reuse
            // the replacement in the same submission with different pixels.
            run({SetRenderTargets{{kWindow}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 0, 0, 1}, 0xF},
                 CopyTexture{volume, layers, 0, 0, {0, 0, 4, 4}, {0, 0, 8, 8}, 1, 2, 1, 2},
                 CopyTexture{layers, kWindow, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}, 2, 1},
                 CopyTexture{volume, layers, 0, 0, {0, 0, 2, 2}, {0, 0, 8, 8}, 0, 1, 1, 1},
                 CopyTexture{layers, kWindow, 0, 0, {0, 0, 8, 8}, {8, 0, 8, 8}, 1, 1},
                 CopyTexture{volume, layers, 0, 0, {0, 0, 2, 2}, {0, 0, 8, 8}, 1, 1, 1, 1},
                 CopyTexture{layers, kWindow, 0, 0, {0, 0, 8, 8}, {16, 0, 8, 8}, 1, 1}});
            present(kWindow);
            pump();
            finish();
            const auto repeated = display.read_back();
            expect(is(repeated, 3, 3, 0, 255, 0) && is(repeated, 11, 3, 0, 0, 255) && is(repeated, 19, 3, 0, 255, 0),
                   "copy: reused and replaced staging preserves each transfer's pixels");
            watch_driver(false);
            expect(driver.transfer_images.size() == 2 && !driver.transfer_views,
                   "copy: staging allocates two transfer-only images without creating views");
            driver = {};
            destroy_texture(line), destroy_texture(volume), destroy_texture(layers);
        }
    }

    // Native BC copies allow partial blocks only at both mip edges.
    if (nx::render::detail::host_format(0x42).vk == VK_FORMAT_BC1_RGBA_UNORM_BLOCK) {
        constexpr TextureId src = 0x22305, dst = 0x22306;
        const std::array<uint8_t, 32> src_bytes{};
        const std::array<uint8_t, 48> dst_bytes{};
        TextureDesc desc;
        desc.nvn_format = 0x42;  // BC1 RGBA
        desc.width = desc.height = 6;
        desc.memory = src_bytes.data();
        desc.storage_size = src_bytes.size();
        desc.stride = 16;
        create_texture(src, desc);
        desc.width = 10;
        desc.memory = dst_bytes.data();
        desc.storage_size = dst_bytes.size();
        desc.stride = 24;
        create_texture(dst, desc);
        static PFN_vkCmdCopyImage copy = nullptr;
        static std::vector<VkImageCopy> regions;
        copy = std::exchange(vkCmdCopyImage, +[](VkCommandBuffer cmd, VkImage from, VkImageLayout in,
                                               VkImage to, VkImageLayout out, uint32_t n, const VkImageCopy* copies) {
            regions.insert(regions.end(), copies, copies + n);
            copy(cmd, from, in, to, out, n, copies);
        });
        run({CopyTexture{src, dst, 0, 0, {0, 0, 4, 4}, {0, 0, 4, 4}},
             CopyTexture{src, dst, 0, 0, {4, 4, 4, 4}, {8, 4, 4, 4}},  // clips to both mip edges
             CopyTexture{src, dst, 0, 0, {4, 4, 4, 4}, {8, 4, 2, 2}},  // different requests, equal clipped sizes
             CopyTexture{src, dst, 0, 0, {1, 0, 4, 4}, {4, 0, 4, 4}},  // source offset inside a block
             CopyTexture{src, dst, 0, 0, {0, 0, 4, 4}, {4, 1, 4, 4}},  // destination offset inside a block
             CopyTexture{src, dst, 0, 0, {4, 4, 2, 2}, {4, 4, 2, 2}},  // destination width ends inside the mip
             CopyTexture{src, dst, 0, 0, {0, 0, 4, 2}, {4, 4, 4, 2}}});  // source height ends inside the mip
        finish();
        vkCmdCopyImage = copy;
        const auto edge_copy = [](const VkImageCopy& region) {
            return region.srcOffset.x == 4 && region.dstOffset.x == 8 && region.extent.width == 2 && region.extent.height == 2;
        };
        expect(regions.size() == 3 && regions[0].extent.width == 4 && regions[0].extent.height == 4 &&
                   edge_copy(regions[1]) && edge_copy(regions[2]),
               "copy: native BC permits full and edge blocks and drops interior partial blocks");
        destroy_texture(src), destroy_texture(dst);
    }

    // Resolve a subrange of a multisampled array into an offset in a 3D image.
    {
        constexpr VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageFormatProperties limits{};
        if (vkGetPhysicalDeviceImageFormatProperties(display.gpu().physical, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                     usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, &limits) == VK_SUCCESS &&
            (limits.sampleCounts & VK_SAMPLE_COUNT_4_BIT) && limits.maxArrayLayers >= 3) {
            constexpr TextureId msaa = 0x22303, volume = 0x22304;
            TextureDesc desc = target_desc(kRgba8, 8, 8, false);
            desc.depth = 3;
            desc.dim = Dim::D2MultisampleArray;
            desc.samples = 4;
            create_texture(msaa, desc);
            desc.dim = Dim::D3;
            desc.samples = 1;
            create_texture(volume, desc);
            SetRenderTargets first{{msaa}, 0, {}}, second = first;
            first.views[0].layer = 1;
            second.views[0].layer = 2;
            const CopyTexture resolve{msaa, volume, 0, 0, {0, 0, 12, 8}, {0, 0, 8, 8}, 1, 2, 1, 2};
            run({SetScissor{whole()}, first, ClearColor{0, {1, 0, 0, 1}, 0xF},
                 second, ClearColor{0, {0, 1, 0, 1}, 0xF}, resolve,
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}, 1, 1},
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 8, 8}, {8, 0, 8, 8}, 2, 1},
                 CopyTexture{volume, kWindow, 0, 0, {0, 0, 8, 8}, {16, 0, 8, 8}, 0, 1}});
            present(kWindow);
            pump();
            finish();
            const auto img = display.read_back();
            expect(is(img, 7, 7, 255, 0, 0) && is(img, 15, 7, 0, 255, 0) && is(img, 23, 7, 0, 0, 0),
                   "resolve: matching clipped rectangles transfer each multisampled layer to its own 3D slice");
            destroy_texture(msaa), destroy_texture(volume);
        }
    }

    // A multisampled sRGB window resolves in its storage format and presents through a view of its encoded bytes.
    {
        constexpr VkFormat srgb = VK_FORMAT_R8G8B8A8_SRGB;
        constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageFormatProperties limits{};
        if (vkGetPhysicalDeviceImageFormatProperties(display.gpu().physical, srgb, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                     usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, &limits) == VK_SUCCESS &&
            (limits.sampleCounts & VK_SAMPLE_COUNT_4_BIT)) {
            static std::map<VkImage, VkFormat> formats;
            static PFN_vkCreateImage create;
            static PFN_vkCmdResolveImage resolve;
            static unsigned resolves, matching;
            formats.clear();
            resolves = matching = 0;
            create = std::exchange(vkCreateImage, +[](VkDevice device, const VkImageCreateInfo* info,
                                                      const VkAllocationCallbacks* callbacks, VkImage* out) -> VkResult {
                const VkResult result = create(device, info, callbacks, out);
                if (result == VK_SUCCESS) formats[*out] = info->format;
                return result;
            });
            resolve = std::exchange(vkCmdResolveImage, +[](VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout,
                                                          VkImage dst, VkImageLayout dst_layout, uint32_t count,
                                                          const VkImageResolve* regions) {
                ++resolves;
                if (formats[src] == srgb && formats[dst] == srgb) {
                    ++matching;
                    resolve(cmd, src, src_layout, dst, dst_layout, count, regions);
                }
            });
            constexpr TextureId plain = 0x22305, msaa = 0x22306;
            TextureDesc desc = target_desc(0x38, 12, 8, true);
            create_texture(plain, desc);
            desc.dim = Dim::D2Multisample;
            desc.samples = 4;
            create_texture(msaa, desc);
            const auto draw_window = [&](TextureId target) {
                run({SetScissor{whole()}, SetRenderTargets{{target}, 0, {}}, ClearColor{0, {0.25f, 0.5f, 0.75f, 1}, 0xF}});
                present(target, 0, {2, 2, 8, 4});
                pump();
                finish();
                return screenshot();
            };
            const Screenshot reference = draw_window(plain), resolved = draw_window(msaa);
            vkCreateImage = create;
            vkCmdResolveImage = resolve;
            expect(resolves == 1 && matching == 1, "present: multisampled sRGB uses matching resolve formats");
            if (matching == 1)
                expect(reference.width == 8 && reference.height == 4 && !reference.rgba.empty() &&
                           resolved.width == reference.width && resolved.height == reference.height && resolved.rgba == reference.rgba,
                       "present: resolved and single-sample sRGB crops expose the same encoded pixels");
            destroy_texture(plain);
            destroy_texture(msaa);
        }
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
    std::vector<uint8_t> pitch(3 * 36 + 32, 0xEE);  // 8x4 texels, 36-byte pitch, no padding after the last row
    auto fill_pitch = [&](uint8_t base) {
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 8; ++x) {
                uint8_t* p = pitch.data() + y * 36 + x * 4;
                p[0] = uint8_t(base + x * 20), p[1] = uint8_t(base + y * 40), p[2] = 77, p[3] = 255;
            }
    };
    fill_pitch(10);
    TextureDesc pd;
    pd.nvn_format = kRgba8;
    pd.width = 8, pd.height = 4;
    pd.memory = pitch.data();
    pd.storage_size = pitch.size();
    pd.stride = 36;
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

    {
        constexpr TextureId mapped_target = 0x4F22;
        fill_pitch(30);
        const auto replacement = pitch;
        fill_pitch(100);  // The old backing remains different from the newly mapped pages.
        TextureDesc mapped = pd;
        mapped.memory = replacement.data();
        TextureDesc mapped_render_target = mapped;
        mapped_render_target.render_target = true;
        const TextureCreation changed[]{{kPitch, mapped}, {mapped_target, mapped_render_target}};
        replace_texture_backings(changed);
        run({CopyTexture{kPitch, kWindow, 0, 0, {0, 0, 8, 4}, {48, 0, 8, 4}},
             CopyTexture{mapped_target, kWindow, 0, 0, {0, 0, 8, 4}, {32, 0, 8, 4}}});
        present(kWindow);
        finish();
        const auto img = display.read_back();
        expect(is(img, 48, 0, 30, 30, 77) && is(img, 55, 3, 170, 150, 77),
               "texture remap: sampling sees replacement texels");
        expect(is(img, 32, 0, 30, 30, 77) && is(img, 39, 3, 170, 150, 77),
               "texture remap: a render target acquires its replacement texels before use");
        replace_texture_backings(std::array{TextureCreation{kPitch, pd}});
        destroy_texture(mapped_target);
        finish();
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
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (fence() < pending && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    expect(fence() == pending && !game_done, "the second pending frame waits under the one-frame limit");
    set_frames_ahead(2);
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!game_done && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    expect(game_done, "a higher limit releases a waiting present before another frame is replayed");
    pump();
    pending_game.join();

    // Make the idle loop wait on a fence instead of noticing it in a status poll.
    // A timeout must leave the frame in flight. A successful wait must retire it
    // without querying the same fence again.
    finish();
    present(kWindow);
    pump();
    {
        static PFN_vkWaitForFences wait_fence = nullptr;
        static PFN_vkGetFenceStatus fence_status = nullptr;
        static VkFence signalled = VK_NULL_HANDLE;
        static unsigned waits = 0, redundant_polls = 0;
        wait_fence = std::exchange(vkWaitForFences, +[](VkDevice device, uint32_t n, const VkFence* fences,
                                                       VkBool32 all, uint64_t timeout) {
            if (waits++ == 0) return VK_TIMEOUT;
            const VkResult result = wait_fence(device, n, fences, all, timeout);
            if (result == VK_SUCCESS && n == 1) signalled = fences[0];
            return result;
        });
        fence_status = std::exchange(vkGetFenceStatus, +[](VkDevice device, VkFence queried) {
            if (queried != signalled) return VK_NOT_READY;
            ++redundant_polls;
            return fence_status(device, queried);
        });
        game_done = false;
        std::thread idle_waiter([&] { finish(); game_done = true; });
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!game_done && std::chrono::steady_clock::now() < limit) pump_wait(1000);
        vkGetFenceStatus = fence_status;
        vkWaitForFences = wait_fence;
        expect(game_done && waits >= 2 && signalled && !redundant_polls,
               "idle wait: timeout keeps the frame pending, success retires it without a fence poll");
        if (!game_done) finish();
        idle_waiter.join();
    }

    // Reattach before either waiter can reacquire the mailbox lock. The two
    // presents stay queued, so completing work cannot release these waiters.
    {
        auto& inbox = nx::render::detail::inbox();
        set_frames_ahead(1);
        const uint64_t target = fence() + 2;
        std::atomic<bool> present_returned{false}, finish_returned{false};
        std::thread presenter([&] { present(kWindow); present(kWindow); present_returned = true; });
        const auto wait_until = [](auto ready) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!ready() && std::chrono::steady_clock::now() < until) std::this_thread::yield();
            return ready();
        };
        expect(wait_until([&] { return fence() >= target; }) && !present_returned,
               "reattach: a present is waiting on the old renderer");
        std::thread finisher([&] { finish_to(target); finish_returned = true; });
        expect(wait_until([&] { const std::lock_guard lock(inbox.mutex); return inbox.held(); }),
               "reattach: a fence is waiting on the old renderer");
        {
            const std::lock_guard lock(inbox.mutex);
            inbox.disconnect();
            inbox.attached = true;
            expect(!inbox.held() && inbox.pending_work() == 2, "reattach: the new renderer keeps the work without the old fence target");
        }
        expect(wait_until([&] { return present_returned && finish_returned; }),
               "reattach: old present and fence waiters return even if the renderer is already attached again");
        set_frames_ahead(2);
        presenter.join();
        finish();
        finisher.join();
    }

    // 6. A picture shown at the game's flip: pump_wait comes back before it (the main loop reads the controls meanwhile),
    //    the work after it waits its turn, pump() and finish() bring all of it to its end, and one given up lets the game go.
    {
        using namespace std::chrono_literals;
        const auto now = [] { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count()); };
        const auto shade = [](float green) { run({SetRenderTargets{{kWindow}, 0, {}}, ClearColor{0, {0, green, 0, 1}, 0xF}}); };
        const auto shows = [&](int green) { return is(display.read_back(), 20, 20, 0, uint8_t(green), 0); };
        set_present_at_flip(true);
        const uint64_t shown = presented();
        shade(0.2f);
        const uint64_t flip = now() + 400'000'000;
        present(kWindow, flip);
        shade(0.4f);
        present(kWindow, now());
        int turns = 0;
        bool early = false;
        for (; presented() < shown + 2 && turns < 2000; ++turns) {
            pump_wait(1000);
            early |= presented() > shown && now() < flip;
        }
        // (A turn that waited for the flip took all 400 ms: there were two of them then.)
        expect(turns >= 5 && !early, "a picture before its flip: the main loop goes round, and it isn't shown early");
        expect(presented() == shown + 2 && shows(102), "a picture before its flip: the next one after it");
        shade(0.6f);
        const uint64_t later = now() + 150'000'000;
        present(kWindow, later);
        shade(0.8f);
        pump_wait(1000);
        expect(presented() == shown + 2 || now() >= later, "a picture held");
        finish();
        expect(presented() == shown + 3 && shows(153), "finish() with a picture held: shown, and what follows is drawn");
        present(kWindow);
        pump();
        expect(presented() == shown + 4 && shows(204), "a present without a flip isn't held");
        const uint64_t much_later = now() + 400'000'000;
        present(kWindow, much_later);
        pump_wait(1000), pump_wait(1000);
        expect(presented() == shown + 4 || now() >= much_later, "a picture held for long");
        game_done = false;
        std::thread game_waits([&] {  // (a thread that waits for the GPU hears of it meanwhile)
            finish_to(fence() - 1);
            game_done = true;
        });
        const auto limit = std::chrono::steady_clock::now() + 20s;
        while (!game_done && std::chrono::steady_clock::now() < limit) pump_wait(1000);
        expect(game_done, "a picture held: a thread that waits for the frame's work goes on");
        game_waits.join();
        finish();
        expect(presented() == shown + 5, "a picture held for long: shown at last");
        set_present_at_flip(false);
    }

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
    // The lookup must use stage identity, even when the fragment stage was supplied first.
    const ShaderStage textured[] = {{&textured_fs, nullptr}, {&flat_vs, nullptr}};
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
    bind_test_index_buffer = vkCmdBindIndexBuffer;
    vkCmdBindIndexBuffer = capture_u16_index_binds;
    run(with_setup({
        ClearColor{0, {0, 0.4f, 0, 1}, 0xF},
        Draw{7, 0, 4, 0, 1},
        DrawIndexed{4, 0, sizeof indices, indices, 0, 6, 0, 1},
        SetColorState{1},
        SetBlend{0, 5, 6, 5, 6, 1, 1},
        Draw{7, 8, 4, 0, 1},
        SetColorState{0},
    }));
    present(kWindow);
    pump();
    finish();
    {
        vkCmdBindIndexBuffer = bind_test_index_buffer;
        expect(test_u16_index_binds.size() == 3 && test_u16_index_binds[0] == test_u16_index_binds[2] &&
                   test_u16_index_binds[0] != test_u16_index_binds[1],
               "draw: the eight-bit draw uses a separate 16-bit upload between two draws sharing the quad pattern");
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 31, 31, 255, 0, 0), "draw: red quad on the left half");
        expect(is(img, 32, 0, 0, 255, 0) && is(img, 63, 15, 0, 255, 0), "draw: indexed 8-bit triangles, top right");
        expect(is(img, 32, 16, 0, 51, 128) && is(img, 63, 31, 0, 51, 128), "draw: blended blue over dark green");
    }

    const uint8_t strip_indices[] = {0, 1, 3, 2, 127, 4, 5, 7, 6};
    const uint16_t indexed_quad[] = {4, 5, 6, 7};
    test_u16_index_binds.clear();
    vkCmdBindIndexBuffer = capture_u16_index_binds;
    run(with_setup({
        ClearColor{0, {0, 0, 0, 1}, 0xF},
        DrawIndexed{7, 1, sizeof indexed_quad, reinterpret_cast<const uint8_t*>(indexed_quad), 0, 4, 0, 1},
    }));
    present(kWindow);
    finish();
    vkCmdBindIndexBuffer = bind_test_index_buffer;
    expect(test_u16_index_binds.size() == 1 && is(display.read_back(), kW - 5, 5, 0, 255, 0),
           "draw: a 16-bit indexed quad stays 16-bit after conversion");

    uint16_t alternating_a[] = {0, 1, 2, 0, 2, 3};
    const uint16_t alternating_b[] = {4, 5, 6, 4, 6, 7};
    const uint16_t alternate_update[] = {8, 9, 10, 8, 10, 11};
    const auto* const update_bytes = reinterpret_cast<const uint8_t*>(alternate_update);
    const DrawIndexed draw_a{4, 1, sizeof alternating_a, reinterpret_cast<const uint8_t*>(alternating_a), 0, 6, 0, 1};
    const DrawIndexed draw_b{4, 1, sizeof alternating_b, reinterpret_cast<const uint8_t*>(alternating_b), 0, 6, 0, 1};
    run(with_setup({
        ClearColor{0, {0, 0, 0, 1}, 0xF}, draw_a, draw_b, draw_a,
        UpdateUniformBuffer{reinterpret_cast<uint8_t*>(alternating_a), std::vector<uint8_t>(update_bytes, update_bytes + sizeof alternate_update)},
        draw_a,
    }));
    present(kWindow);
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, kW - 5, 5, 0, 255, 0) && is(img, kW - 5, kH - 5, 0, 0, 255),
               "draw: alternating index uploads are refreshed after a guest write to one of them");
    }

    run(with_setup({
        ClearColor{0, {0, 0, 0, 1}, 0xF}, SetPrimitiveRestart{true, 127},
        DrawIndexed{5, 0, sizeof strip_indices, strip_indices, 0, uint32_t(sizeof strip_indices), 0, 1},
        SetPrimitiveRestart{},
    }));
    present(kWindow);
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, kW - 5, 5, 0, 255, 0) && is(img, kW - 5, kH - 5, 0, 0, 0),
               "draw: widening an eight-bit strip preserves its custom restart marker");
    }

    Vertices short_stream, changed_stream;
    short_stream.quad(-1, -1, 1, 1, 0, 1, 0, 0, 1);
    changed_stream.quad(-1, -1, 1, 1, 0, 0, 1, 0, 1);
    const std::vector<uint8_t> changed_vertices(changed_stream.bytes(), changed_stream.bytes() + changed_stream.size());
    const Draw padded_quad{7, 0, 8, 0, 1};
    run(with_setup({
        ClearColor{0, {0, 0, 1, 1}, 0xF}, BindVertexBuffer{0, short_stream.bytes(), short_stream.size()},
        SetScissor{{0, 0, kW / 2, kH}}, padded_quad, padded_quad,
        UpdateUniformBuffer{reinterpret_cast<uint8_t*>(short_stream.data.data()), changed_vertices},
        SetScissor{{int32_t(kW / 2), 0, kW / 2, kH}}, padded_quad,
    }));
    present(kWindow);
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, kW - 5, 5, 0, 255, 0),
               "draw: a repeated padded vertex stream follows a guest write to the same address");
    }

    {
        constexpr ProgramId changing = 0xB100;
        const auto draws = with_setup({
            BindProgram{changing}, ClearColor{0, {0, 0, 1, 1}, 0xF}, Draw{7, 12, 4, 0, 1}, Draw{7, 12, 4, 0, 1},
        });
        const auto draw_and_read = [&] {
            run(draws);
            present(kWindow);
            finish();
            return display.read_back();
        };
        create_program(changing, flat);
        expect(is(draw_and_read(), 5, 5, 255, 0, 0), "a repeated draw uses the registered program");
        const auto announced = pipeline_stats().programs_created;
        create_program(changing, flat);
        expect(is(draw_and_read(), 5, 5, 255, 0, 0) && pipeline_stats().programs_created == announced,
               "registering identical stages again keeps the working program");
        create_program(changing, fill);
        expect(is(draw_and_read(), 5, 5, 0, 0, 255), "replacing a bound program with a compute stage stops it drawing");
        create_program(changing, flat);
        expect(is(draw_and_read(), 5, 5, 255, 0, 0), "the same program ID can be used for graphics again");
        destroy_program(changing);
        expect(is(draw_and_read(), 5, 5, 0, 0, 255), "destroying a bound program stops it drawing");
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

    // Restarting an indexed line loop must close each segment separately.
    {
        Vertices loops;
        loops.quad(-0.8f, -0.5f, -0.2f, 0.5f, 0, 1, 1, 1, 1);
        loops.quad(0.2f, -0.5f, 0.8f, 0.5f, 0, 1, 1, 1, 1);
        const auto show_loops = [&](std::initializer_list<Command> draws) {
            auto commands = with_setup({ClearColor{0, {0, 0, 0, 1}, 0xF}, BindVertexBuffer{0, loops.bytes(), loops.size()}});
            commands.insert(commands.end(), draws.begin(), draws.end());
            run(commands);
            present(kWindow);
            finish();
            return display.read_back();
        };
        const auto reference = show_loops({Draw{2, 0, 4, 0, 1}, Draw{2, 4, 4, 0, 1}});
        const uint8_t loop_indices8[] = {0, 1, 2, 3, 127, 4, 5, 6, 7};
        expect(show_loops({SetPrimitiveRestart{true, 127},
                           DrawIndexed{2, 0, sizeof loop_indices8, loop_indices8, 0, uint32_t(std::size(loop_indices8))},
                           SetPrimitiveRestart{}}) == reference,
               "draw: eight-bit line loops close at each restart without joining separate segments");
        const uint16_t loop_indices16[] = {300, 0, 1, 2, 3, 300, 300, 0, 300, 4, 5, 6, 7, 300};
        expect(show_loops({SetPrimitiveRestart{true, 300},
                           DrawIndexed{2, 1, sizeof loop_indices16, reinterpret_cast<const uint8_t*>(loop_indices16),
                                       0, uint32_t(std::size(loop_indices16))},
                           SetPrimitiveRestart{}}) == reference,
               "draw: sixteen-bit line loops ignore empty and singleton segments at custom restarts");
    }

    // Give the generated uniform banks their own set, next to the support buffer.
    static constexpr auto split_banks = [] {
        auto words = std::to_array(kBanksFrag);
        for (size_t at = 5; at < words.size(); at += words[at] >> 16) {
            constexpr uint32_t decorate = (4u << 16) | 71u;  // OpDecorate with one literal operand
            if (words[at] == decorate && words[at + 2] == 34) words[at + 3] = 1;  // DescriptorSet
        }
        return words;
    }();
    static const nx::gpu::UniformBuffer kBanksUniforms[] = {{1, 19, 0, 0}, {1, 21, 2, 0}};
    static const nx::gpu::ShaderInfo banks_fs = [] {
        auto i = info(nx::gpu::Stage::fragment, split_banks);
        i.uniform_buffers = kBanksUniforms;
        return i;
    }();
    const ShaderStage banks[] = {{&flat_vs, nullptr}, {&banks_fs, nullptr}};
    create_program(kBanks, banks);
    std::array<uint8_t, 128> storage{};
    capture_split_offsets = true;
    bind_descriptors = std::exchange(vkCmdBindDescriptorSets, count_descriptor_binds);
    run(with_setup({
        BindProgram{kBanks},
        BindStorageBuffer{nx::gpu::Stage::fragment, 0, storage.data(), 42},
        BindTexture{nx::gpu::Stage::fragment, 0, 17},
        SetScissor{{0, 0, kW / 2, kH}},
        Draw{7, 24, 4, 0, 1},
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
    vkCmdBindDescriptorSets = bind_descriptors;
    capture_split_offsets = false;
    descriptor_sets_bound = 0;
    expect(split_offsets_bound, "draw: adjacent dynamic sets share a bind with offsets in set order");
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
    constexpr TextureId feedback_sink = 0x10AB;
    create_texture(feedback_sink, target_desc(kRgba8, kW, kH, false));
    register_texture(1, 6, kWindow, view);
    run(with_setup({
        SetRenderTargets{{feedback_sink}, 0, {}},
        BindProgram{kTextured},
        SetTexturePool{1},
        SetSamplerPool{2},
        BindTexture{nx::gpu::Stage::fragment, 0, 6 | 3u << 20},
        Draw{7, 12, 4, 0, 1},
    }));
    finish();
    copy_image = std::exchange(vkCmdCopyImage, count_feedback_copies);
    feedback_copy_calls = feedback_copy_levels = 0;
    run({SetRenderTargets{{kWindow}, 0, {}}, SetRenderTargets{{kWindow}, 0, {}}, Draw{7, 12, 4, 0, 1}});
    present(kWindow);
    pump();
    finish();
    vkCmdCopyImage = copy_image;
    expect(feedback_copy_calls != 0, "feedback: changing targets rechecks the same pool entry");
    destroy_texture(feedback_sink);
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 5, 20, 0, 0, 255) &&
                   is(img, 40, 20, 255, 255, 255),
               "feedback: a draw sampling its own target reads it as it was");
    }

    // 9b. A texture of the game's own texels, sampled above and drawn into after all: what isn't drawn over is still there.
    {
        const TextureId own = 0x10AC;
        create_texture(own, qd);
        register_texture(1, 13, own, view);
        const std::vector<Command> shown = with_setup({
            SetRenderTargets{{kWindow}, 0, {}},
            BindProgram{kTextured},
            SetTexturePool{1},
            SetSamplerPool{2},
            BindTexture{nx::gpu::Stage::fragment, 0, 13 | 3u << 20},
            Draw{7, 12, 4, 0, 1},
        });
        run(shown);
        run({SetRenderTargets{{own}, 0, {}}, SetScissor{{0, 0, 1, 1}}, ClearColor{0, {1, 1, 0, 1}, 0xF}});
        run(shown);
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 2, 2, 255, 255, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 5, 20, 0, 0, 255) && is(img, 40, 20, 255, 255, 255),
               "a texture with texels of its own can be drawn into later");
        destroy_texture(own);
    }

    // 9b'. The graphics device lost as a frame is submitted, with more behind it in the queue: pump() throws, and on the
    //      device made next the queue goes on where it was, with the program, the pools and the textures of before. The
    //      same where it had no memory for the frame.
    for (const VkResult how : {VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
        const TextureId late = 0x10AD;
        const auto quadrants_from = [&](uint32_t index) {
            return with_setup({
                BindProgram{kTextured},
                SetTexturePool{1},
                SetSamplerPool{2},
                BindTexture{nx::gpu::Stage::fragment, 0, index | 3u << 20},
                Draw{7, 12, 4, 0, 1},
            });
        };
        const TextureId unseen = 0x10AE;  // handed over before the loss, not drawn with until after it
        create_texture(unseen, qd);
        register_texture(1, 11, unseen, view);
        finish();
        const uint64_t shown = presented(), number = last_present().number;
        expect(last_present().has_image, "a successful picture was reported before the device loss");
        run(quadrants_from(5));
        present(kWindow);
        create_texture(late, qd);  // from here on: made after the frame that is lost
        register_texture(1, 8, late, view);
        run(quadrants_from(8));
        present(kWindow);
        const bool was = qilin::host::throw_lost(true);
        qilin::host::lose_next_submit(how);
        bool lost = false;
        try {
            pump();
        } catch (const qilin::host::DeviceLost& e) {
            lost = e.result == how && qilin::host::describe(e).find(qilin::host::result_name(how)) != std::string::npos;
        }
        expect(lost && presented() == shown, "a lost device: pump throws, nothing shown");
        expect(last_present().number == number + 1 && !last_present().has_image,
               "a lost device: the failed present doesn't report the previous picture");
        qilin::host::throw_lost(was);
        detach(true);
        filtered = presented();  // (the lost frame's was filtered, never shown)
        finish();                // (nobody waits for a device that isn't there)
        display.renew_device();
        attach(display);
        expect(last_present().number == number + 1, "the lost frame's present counts as replayed: nobody waits for it");
        pump();
        finish();
        auto img = display.read_back();
        const auto quadrants_shown = [&] {
            return is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 5, 20, 0, 0, 255) && is(img, 40, 20, 255, 255, 255);
        };
        expect(presented() == shown + 1 && quadrants_shown(), "the frame behind it is drawn on the new device, its texture made there");
        run(quadrants_from(5));
        present(kWindow);
        pump();
        finish();
        img = display.read_back();
        expect(quadrants_shown(), "and a texture of before the loss is sampled as it was");
        run(quadrants_from(11));
        present(kWindow);
        pump();
        finish();
        img = display.read_back();
        expect(quadrants_shown(), "and one that nothing had drawn with before the loss has its texels");
        run({CopyTexture{kTiled, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0}});
        present(kWindow);
        pump();
        finish();
        img = display.read_back();
        expect(is(img, 3, 7, tiled_value(3, 7, 0), tiled_value(3, 7, 1), tiled_value(3, 7, 2)), "a tiled one too");
        run({SetRenderTargets{{kTarget}, 0, {}}, ClearColor{0, {0, 0, 0, 1}, 0xF}});  // (its image made again, for 6. below)
        finish();
        destroy_texture(late);
        destroy_texture(unseen);
    }

    // 9b''. What the game set once and doesn't set again holds on the device made next: where the loss came as the frame was
    //       submitted, before the first command of a submission, and in the middle of one (the rest of it still counts).
    {
        static PFN_vkBeginCommandBuffer begin = nullptr;
        static PFN_vkCreateImageView create_view = nullptr;
        const auto lose = [&](const std::function<void()>& mend) {
            const bool was = qilin::host::throw_lost(true);
            bool lost = false;
            try {
                pump();
            } catch (const qilin::host::DeviceLost&) {
                lost = true;
            }
            mend();
            qilin::host::throw_lost(was);
            detach(true);
            filtered = presented();
            finish();
            display.renew_device();
            attach(display);
            return lost;
        };
        const auto drawn = [&] {  // all in white, but for the scissor and the channels
            run({ClearTexture{kWindow, 0, 0, 1, whole(), 0, {0, 0, 0, std::bit_cast<uint32_t>(1.0f)}}, Draw{7, 24, 4, 0, 1}});
            present(kWindow);
            pump();
            finish();
            return display.read_back();
        };
        const Rect left{0, 0, kW / 2, kH}, right{kW / 2, 0, kW / 2, kH};
        alignas(16) static constexpr float full[4] = {1, 1, 1, 1};
        run(with_setup({BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(full), sizeof full}, SetScissor{left}, SetChannelMasks{0xD}, Draw{7, 24, 4, 0, 1}}));
        present(kWindow);
        qilin::host::lose_next_submit();
        bool lost = lose([] {});
        auto img = drawn();
        expect(lost && is(img, 5, 5, 255, 0, 255) && is(img, 40, 5, 0, 0, 0), "a lost device: the state set before it holds after it");

        run({SetChannelMasks{0xA}});
        begin = std::exchange(vkBeginCommandBuffer, +[](VkCommandBuffer, const VkCommandBufferBeginInfo*) -> VkResult { return VK_ERROR_DEVICE_LOST; });
        lost = lose([] { vkBeginCommandBuffer = begin; });
        img = drawn();
        expect(lost && is(img, 5, 5, 0, 255, 0) && is(img, 40, 5, 0, 0, 0), "a lost device: a submission not begun is not lost");

        const TextureId fresh = 0x10AF;
        create_texture(fresh, qd);
        register_texture(1, 12, fresh, view);
        alignas(16) float written[4] = {};
        run({
            BindProgram{kTextured},
            SetTexturePool{1},
            SetSamplerPool{2},
            BindTexture{nx::gpu::Stage::fragment, 0, 12 | 3u << 20},
            Draw{7, 12, 4, 0, 1},
            BindProgram{kFlat},
            SetScissor{right},
            SetChannelMasks{0xC},
            UpdateUniformBuffer{reinterpret_cast<uint8_t*>(written), yellow_bytes},
        });
        create_view = std::exchange(vkCreateImageView, +[](VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView*) -> VkResult {
            return VK_ERROR_DEVICE_LOST;
        });
        lost = lose([] { vkCreateImageView = create_view; });
        img = drawn();
        expect(lost && is(img, 5, 5, 0, 0, 0) && is(img, 40, 5, 0, 0, 255) && written[0] == 1,
               "a lost device: what the rest of a submission sets and writes is kept");
        run({SetChannelMasks{}, SetRenderTargets{{kTarget}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 0, 0, 1}, 0xF}});
        finish();
        destroy_texture(fresh);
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
        SetRenderTargets targets{{id, id, id, id, id, id, id, id}, 0, {}};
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

    // 9c2. A list that calls others (nvnCommandBufferCallCommands): their commands run in their places, a called
    //      list's own calls too, and before the first or after the last command of its own.
    {
        const auto patch = [](Rect r, float red, float green, float blue) {
            return std::vector<Command>{SetScissor{r}, ClearColor{0, {red, green, blue, 1}, 0xF}};
        };
        CommandList inner;
        inner.commands = patch({0, 0, 16, 16}, 1, 0, 0);
        inner.call(list(patch({0, 0, 8, 8}, 0, 1, 0)));  // after its own: seen over it
        CommandList outer;
        outer.call(list({SetRenderTargets{{kWindow}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 0, 1, 1}, 0xF}}));
        outer.call(std::make_shared<const CommandList>(inner));
        for (const Command& c : patch({4, 4, 8, 8}, 1, 1, 0)) outer.commands.push_back(c);
        outer.call(std::make_shared<const CommandList>());  // nothing in it: not kept
        outer.call(nullptr);
        outer.call(list(patch({6, 6, 2, 2}, 1, 1, 1)));
        std::vector<std::span<const Command>> stretches;
        append_stretches(outer, stretches);
        size_t total = 0;
        for (const auto& s : stretches) total += s.size();
        expect(outer.calls.size() == 3 && outer.length() == 11 && total == 11 && stretches.size() == 5,
               "calls: every command once, empty lists left out");
        const std::shared_ptr<const CommandList> lists[] = {std::make_shared<const CommandList>(std::move(outer))};
        submit(lists);
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 0, 0, 0, 255, 0) && is(img, 15, 15, 255, 0, 0) && is(img, 11, 11, 255, 255, 0) &&
                   is(img, 6, 6, 255, 255, 255) && is(img, 16, 16, 0, 0, 255),
               "calls: called lists run in their places");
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
        SetAlphaRef{0.25f},
        SetScissor{{0, int32_t(kH / 2), kW, kH / 2}},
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
        expect(is(img, 2, kH - 5, 0, 0, 0) && is(img, 3, kH - 5, 255, 255, 255),
               "alpha test: a new reference updates the next draw without rebinding colour state");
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

    // 9d2. A shader that writes the depth it was given (a write that is taken out, spirv_patch.hpp) and one that doesn't
    //      are drawn alike: over themselves with LESS nothing, with an offset towards the eye everything.
    {
        static const nx::gpu::ShaderInfo own = info(nx::gpu::Stage::fragment, kOwnDepthFrag);
        static const nx::gpu::ShaderInfo plain_vs = [] {
            auto i = info(nx::gpu::Stage::vertex, kFlatVert);
            i.input_mask = 3;
            return i;
        }();
        const ShaderStage stages[] = {{&plain_vs, nullptr}, {&own, nullptr}};
        create_program(kAlpha, stages);
    }
    create_texture(kOwnDepth, target_desc(kDepth32f, kW, kH, false));
    SetPolygon offset;
    offset.offset_enables = 7;
    for (const auto& [program, bias] : {std::pair{kAlpha, 0.0f}, std::pair{kAlpha, -100000.0f}, std::pair{kFlat, 0.0f}, std::pair{kFlat, -100000.0f}}) {
        run(with_setup({
            SetRenderTargets{{kWindow}, kOwnDepth, {}},
            ClearColor{0, {0, 0, 1, 1}, 0xF},
            ClearDepthStencil{},
            BindProgram{kAlpha},
            SetDepthStencil{true, true, 8, false, {}, {}},
            Draw{7, 12, 4, 0, 1},
            ClearColor{0, {0, 0, 1, 1}, 0xF},
            BindProgram{program},
            offset,
            SetDepthBias{0, bias, 0},
            SetDepthStencil{true, true, 2, false, {}, {}},
            Draw{7, 12, 4, 0, 1},
            SetDepthStencil{},
            SetDepthBias{},
            SetPolygon{},
            SetRenderTargets{{kWindow}, 0, {}},
        }));
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 40, 20, 0, 0, 255) == !bias, program == kAlpha ? "own depth: offset like any other" : "no own depth: offset");
    }
    destroy_program(kAlpha);
    destroy_texture(kOwnDepth);

    // 9e. A fragment input the vertex stage says it doesn't write: (0,0,0,1), as on the console, so black over the blue.
    {
        static const nx::gpu::ShaderInfo silent_vs = [] {
            auto i = info(nx::gpu::Stage::vertex, kFlatVert);
            i.input_mask = 3, i.output_mask = 0;
            return i;
        }();
        static const nx::gpu::ShaderInfo asking_fs = [] {
            auto i = info(nx::gpu::Stage::fragment, kFlatFrag);
            i.input_mask = 1, i.uniform_buffers = kTint;
            return i;
        }();
        const ShaderStage stages[] = {{&silent_vs, nullptr}, {&asking_fs, nullptr}};
        create_program(kAlpha, stages);
    }
    run(with_setup({ClearColor{0, {0, 0, 1, 1}, 0xF}, BindProgram{kAlpha}, Draw{7, 12, 4, 0, 1}}));
    present(kWindow);
    pump();
    finish();
    expect(is(display.read_back(), 40, 20, 0, 0, 0), "a fragment input nobody writes is (0,0,0,1)");
    destroy_program(kAlpha);

    // 10. A masked clear (green only over blue: cyan), then a dispatch filling a 16x16 image (its left half the
    //     colour in a storage buffer, magenta; its right half cyan) copied into the corner.
    TextureDesc id = target_desc(kRgba8, 16, 16, false);
    create_texture(kImage, id);
    register_texture(1, 7, kImage, view);
    alignas(16) float magenta[4] = {1, 0, 1, 1};
    const float green_storage[4] = {0, 1, 0, 1}, red_storage[4] = {1, 0, 0, 1};
    const auto* const green_storage_bytes = reinterpret_cast<const uint8_t*>(green_storage);
    static const nx::gpu::StorageBuffer indirect_colour[] = {{1, 0, 0, 3, 4, 0}};
    static const nx::gpu::StorageBuffer uniform_colour[] = {{1, 0, 0, 0, 0x210, 0}};
    static const nx::gpu::ShaderInfo indirect_fill_cs = [] {
        auto i = fill_cs;
        i.storage_buffers = indirect_colour;
        return i;
    }();
    static const nx::gpu::ShaderInfo uniform_fill_cs = [] {
        auto i = fill_cs;
        i.storage_buffers = uniform_colour;
        return i;
    }();
    constexpr ProgramId indirect_fill = 0x9003, uniform_fill = 0x9004;
    const ShaderStage indirect_stage[] = {{&indirect_fill_cs, nullptr}};
    const ShaderStage uniform_stage[] = {{&uniform_fill_cs, nullptr}};
    create_program(indirect_fill, indirect_stage);
    create_program(uniform_fill, uniform_stage);
    std::array<uint8_t, 16> address{};
    const uint64_t red_pointer = reinterpret_cast<uintptr_t>(red_storage);
    const uint32_t colour_bytes = sizeof red_storage;
    std::memcpy(address.data() + 4, &red_pointer, sizeof red_pointer);
    std::memcpy(address.data() + 12, &colour_bytes, sizeof colour_bytes);
    set_address_resolver([](uint64_t pointer) { return reinterpret_cast<const uint8_t*>(uintptr_t(pointer)); });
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
        Dispatch{2, 2, 1},
        CopyTexture{kImage, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0},
        UpdateUniformBuffer{reinterpret_cast<uint8_t*>(magenta),
                            std::vector<uint8_t>(green_storage_bytes, green_storage_bytes + sizeof green_storage)},
        Dispatch{2, 2, 1},
        CopyTexture{kImage, kWindow, 0, 0, {0, 0, 16, 16}, {32, 0, 16, 16}, 0, 1, 0, 1, 0},
        BindProgram{indirect_fill}, BindUniformBuffer{nx::gpu::Stage::compute, 0, address.data(), address.size()},
        Dispatch{2, 2, 1},
        CopyTexture{kImage, kWindow, 0, 0, {0, 0, 16, 16}, {48, 0, 16, 16}, 0, 1, 0, 1, 0},
        BindProgram{uniform_fill},
        BindUniformBuffer{nx::gpu::Stage::compute, 0, green_storage_bytes, sizeof green_storage},
        Dispatch{2, 2, 1},
        CopyTexture{kImage, kWindow, 0, 0, {0, 0, 16, 16}, {16, 0, 16, 16}, 0, 1, 0, 1, 0},
        BindUniformBuffer{nx::gpu::Stage::compute, 0, nullptr, 0},
    });
    present(kWindow);
    pump();
    finish();
    set_address_resolver(nullptr);
    {
        const auto img = display.read_back();
        expect(is(img, 20, 20, 0, 255, 255) && is(img, 63, 0, 0, 255, 255), "masked clear: green only");
        expect(is(img, 0, 0, 255, 0, 255) && is(img, 7, 15, 255, 0, 255), "dispatch: storage buffer colour");
        expect(is(img, 8, 0, 0, 255, 255) && is(img, 15, 15, 0, 255, 255), "dispatch: right half");
        expect(is(img, 32, 0, 0, 255, 0), "dispatch: an inline write replaces a reused read-only storage copy");
        expect(is(img, 48, 0, 255, 0, 0), "dispatch: storage resolves an address stored at an unaligned uniform offset");
        expect(is(img, 16, 0, 0, 255, 0), "dispatch: the compute uniform binding can be read directly as storage");
    }
    destroy_program(kFlat);
    destroy_program(kTextured);
    destroy_program(kFill);
    destroy_program(indirect_fill);
    destroy_program(uniform_fill);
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
    run({
        ClearColor{0, {0, 1, 0, 1}, 0xF},
        Draw{7, 0, 4, 1, 3},
    });
    present(kWindow);
    pump();
    finish();
    {
        const auto img = display.read_back();
        expect(is(img, 5, 5, 0, 255, 0) && is(img, 20, 5, 0, 0, 255) && is(img, 40, 5, 0, 0, 255) &&
                   is(img, 56, 5, 0, 0, 0),
               "divisor: a nonzero first instance starts at its own colour and exhausted data draws black");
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
    const uint32_t waits_before = driver.graphics_compute_waits;
    watch_driver(true);
    run({
        BindProgram{kFillBuffer},
        SetTexturePool{1},
        BindImage{nx::gpu::Stage::compute, 0, 9},
        Dispatch{1, 1, 1},
        Dispatch{1, 1, 1},
    });
    pump();
    finish();
    watch_driver(false);
    expect(driver.graphics_compute_waits - waits_before == 2, "storage texel writes wait for earlier graphics reads");
    expect(pipelines_bound == 1, "dispatch: both dispatches reuse one pipeline bind");
    // (The set of uniforms alone may be one kept from an earlier draw or dispatch: then it isn't written at all.)
    expect(descriptor_batches == 1 || descriptor_batches == 2, "dispatch: both dispatches reuse the first one's sets, each written once");
    expect(descriptor_sets_bound == 2, "dispatch: the shared uniform and image sets are bound once each");
    pipelines_bound = pipelines_rebound = descriptor_batches = descriptor_sets_bound = 0;
    last_bind_cmd = VK_NULL_HANDLE, last_bind = VK_NULL_HANDLE;
    {
        const uint8_t want[16] = {255, 0, 0, 255, 255, 255, 0, 255, 0, 255, 255, 255, 255, 0, 255, 255};
        expect(std::memcmp(texel_memory.data(), want, 16) == 0, "write-back: the image buffer's texels in memory");
    }
    create_buffer_view = vkCreateBufferView;
    vkCreateBufferView = count_buffer_view;
    capture_support_offsets = true;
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
        Draw{7, 12, 4, 0, 1},
    });
    pump();
    capture_support_offsets = false;
    vkCreateBufferView = create_buffer_view;
    vkCmdBindPipeline = bind_pipeline;
    vkUpdateDescriptorSets = update_descriptors;
    vkCmdBindDescriptorSets = bind_descriptors;
    // (Two when a worker has the optimized pipeline ready between two of the draws: it takes the quick link's place.)
    if (pipelines_bound != 1) std::printf("render_test: draw: %u pipelines bound, %u twice\n", pipelines_bound, pipelines_rebound);
    expect(pipelines_rebound == 0 && (pipelines_bound == 1 || pipelines_bound == 2),
           "draw: no draw binds the bound pipeline again (one more may replace a fast link)");
    expect(descriptor_batches >= 1 && descriptor_batches <= 2 && texel_writes == 1,
           "draw: changing the viewport updates the support buffer without rewriting the texture set");
    expect(descriptor_sets_bound == 4, "draw: changing the support buffer does not rebind the texture set");
    expect(support_offsets.size() == 3 && support_offsets[0] != support_offsets[1] && support_offsets[0] == support_offsets[2],
           "draw: returning to an earlier viewport reuses its support upload");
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
    // The buffer program has sets 0 and 2. Switching away retires slot 2 for the
    // flat program, and switching back must bind both sets without crossing the gap.
    create_program(kFlat, flat);
    set_ranges.clear();
    capture_set_ranges = true;
    vkCmdBindDescriptorSets = count_descriptor_binds;
    const Draw sparse_sets_quad{7, 12, 4, 0, 1};
    run({sparse_sets_quad, BindProgram{kFlat}, sparse_sets_quad, BindProgram{kBuffer}, sparse_sets_quad});
    finish();
    vkCmdBindDescriptorSets = bind_descriptors;
    capture_set_ranges = false;
    expect(set_ranges == std::vector<std::pair<uint32_t, uint32_t>>{{0, 1}, {2, 1}, {0, 1}, {0, 1}, {2, 1}},
           "draw: layout changes bind consecutive sets without crossing an empty slot");
    destroy_program(kFlat);
    {
        constexpr ProgramId uniform_handle_program = 0x801f;
        constexpr TextureId green_texels = 0x8020;
        std::array<uint8_t, 16> green_bytes{0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255};
        auto green_desc = bd;
        green_desc.memory = green_bytes.data();
        create_texture(green_texels, green_desc);
        register_texture(1, 10, green_texels, view);
        static const nx::gpu::TextureBinding handles[] = {{2, 384, nx::gpu::kSamplerBuffer, 0, 3, 1, 1, 0}};
        static const nx::gpu::ShaderInfo uniform_handle_fs = [] {
            auto i = info(nx::gpu::Stage::fragment, kBufferFrag);
            i.textures = handles;
            return i;
        }();
        const ShaderStage stages[] = {{&flat_vs, nullptr}, {&uniform_handle_fs, nullptr}};
        create_program(uniform_handle_program, stages);
        std::array<uint8_t, 9> words{0, 0, 0, 0, 0, 9, 0, 0, 0};
        const auto fragment = nx::gpu::Stage::fragment;
        run({BindProgram{uniform_handle_program},
             BindUniformBuffer{fragment, 0, words.data() + 1, 8},
             SetScissor{{0, 0, kW / 2, kH}}, sparse_sets_quad,
             UpdateUniformBuffer{words.data() + 5, {10, 0, 0, 0}},
             SetScissor{{int32_t(kW / 2), 0, kW / 2, kH}}, sparse_sets_quad,
             BindUniformBuffer{fragment, 0, words.data() + 1, 7},
             SetScissor{{0, 0, kW, 1}}, sparse_sets_quad});
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0),
               "buffer texture: the next draw sees an inline update to an unaligned uniform handle");
        expect(is(img, 5, 0, 0, 0, 0), "buffer texture: a truncated uniform handle reads as zero");
        destroy_program(uniform_handle_program);
        destroy_texture(green_texels);
        run({BindProgram{kBuffer}, SetScissor{whole()},
             BindUniformBuffer{fragment, 0, reinterpret_cast<const uint8_t*>(tint), sizeof tint}});
    }
    set_test_viewport = std::exchange(vkCmdSetViewport, capture_viewport);
    const SetViewport inset{1, 4, float(kW - 2), float(kH - 10)};
    const Draw viewport_quad{7, 12, 4, 0, 1};
    run({inset, viewport_quad});
    finish();
    expect(last_test_viewport.y == inset.y + inset.h && last_test_viewport.height == -inset.h,
           "upper-left window origin starts the viewport at its lower edge");
    set_window_origin(0);
    run({viewport_quad});
    finish();
    expect(last_test_viewport.y == float(kH) - inset.y && last_test_viewport.height == -inset.h,
           "changing window origin updates the same cached viewport");
    run({SetDepthRange{0.25f, 0.75f}, viewport_quad});
    finish();
    expect(last_test_viewport.minDepth == 0.25f && last_test_viewport.maxDepth == 0.75f,
           "changing depth range updates the same cached viewport");
    vkCmdSetViewport = set_test_viewport;
    set_window_origin(1);
    run({SetViewport{0, 0, float(kW), float(kH)}, SetDepthRange{}});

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
    {
        alignas(16) float first[] = {1, 0, 0, 1}, second[] = {1, 0, 0, 1};
        const auto dispatch_swap = [&](float* memory) {
            run({BindProgram{kSwap}, BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(memory), 4 * sizeof(float)},
                 Dispatch{1, 1, 1}});
        };
        dispatch_swap(first);
        const uint64_t first_ticket = fence();
        dispatch_swap(second);
        finish_to(0);
        expect(first[0] == 1 && second[0] == 1, "finish to fence: ticket zero doesn't drain queued work");
        finish_to(first_ticket);
        expect(first[2] == 1 && second[0] == 1, "finish to fence: newer queued dispatch remains unsubmitted");
        finish();
        expect(second[2] == 1, "finish to fence: the later dispatch remains queued in order");

        const auto fence_status = std::exchange(vkGetFenceStatus, hold_recovery_fence);
        dispatch_swap(first);
        present(kWindow);
        const uint64_t submitted_ticket = fence();
        dispatch_swap(second);
        present(kWindow);
        pump();
        finish_to(submitted_ticket);
        expect(first[0] == 1 && second[2] == 1, "finish to fence: newer submitted dispatch remains in flight");
        vkGetFenceStatus = fence_status;
        finish();
        expect(second[0] == 1, "finish to fence: the later submission completes on the full wait");

        alignas(16) float unfenced[] = {1, 0, 0, 1};
        dispatch_swap(first);
        const uint64_t early = fence();
        dispatch_swap(second);
        const uint64_t late = fence();
        dispatch_swap(unfenced);
        std::thread early_waiter([&] { finish_to(early); });
        std::thread late_waiter([&] { finish_to(late); });
        const auto mailbox = [] {
            auto& inbox = nx::render::detail::inbox();
            std::lock_guard lock(inbox.mutex);
            return std::pair{inbox.wait_targets.size(), inbox.pending_work()};
        };
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (mailbox().first != 2 && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
        expect(mailbox().first == 2, "game-thread fences: both waits reached the mailbox");
        pump_wait(1000);
        expect(mailbox().second == 2, "game-thread fences: replay stops at the earliest pending fence");
        finish_to(early);
        expect(first[2] == 1 && second[0] == 1 && unfenced[0] == 1,
               "game-thread fences: the early wait completes its work alone");
        pump_wait(1000);
        expect(mailbox().second == 1, "game-thread fences: the next wait leaves unfenced work queued");
        finish_to(late);
        expect(second[2] == 1 && unfenced[0] == 1, "game-thread fences: the late wait also completes its work alone");
        finish();
        early_waiter.join();
        late_waiter.join();
        expect(unfenced[2] == 1, "game-thread fences: unfenced work remains available for full completion");
    }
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
    {
        std::array<std::array<float, 4>, 10> storage_colours;
        storage_colours.fill({1, 0.5f, 0, 1});
        std::vector<Command> writes{BindProgram{kSwap}};
        const auto append_swap = [&](auto& colour) {
            writes.emplace_back(BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(colour.data()), sizeof colour});
            writes.emplace_back(Dispatch{1, 1, 1});
        };
        for (auto& colour : storage_colours) append_swap(colour);
        append_swap(storage_colours.front());  // revisit an earlier upload after the index has been built
        writes.emplace_back(BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(swapped), sizeof swapped});
        run(writes);
        finish();
        expect(storage_colours.front() == std::array{1.0f, 0.5f, 0.0f, 1.0f} && std::ranges::all_of(
                   std::span(storage_colours).subspan(1), [](const auto& c) { return c == std::array{0.0f, 0.5f, 1.0f, 1.0f}; }),
               "write-back: revisiting the first of many uploads retains its final shader value");
    }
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
    // The same memory first read as a constant, then written by a shader, then read again, every frame: the copy made for
    // the first (of which the frame remembers what it wrote) isn't the one the shader writes into.
    for (int frame = 0; frame < 6; ++frame) {
        swapped[0] = 1, swapped[1] = 0.5f, swapped[2] = 0, swapped[3] = 1;
        run({
            SetRenderTargets{{kWindow}, 0, {}},
            BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(swapped), 4 * sizeof(float)},
            BindVertexBuffer{0, v.bytes(), v.size()},
            SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
            SetVertexStreams{{{32, 0}}},
            BindProgram{kFlat},
            SetScissor{{0, 0, 32, 32}},
            Draw{7, 24, 4, 0, 1},
            BindProgram{kSwap},
            BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(swapped), 4 * sizeof(float)},
            Dispatch{1, 1, 1},
            Barrier{},
            BindProgram{kFlat},
            SetScissor{{32, 0, 32, 32}},
            Draw{7, 24, 4, 0, 1},
        });
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 128, 0) && is(img, 60, 30, 0, 128, 255), "a constant a shader writes to: before and after, every frame");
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
    {
        constexpr TextureId mip_cleared = 0xA001, clipped_dst = 0xA002;
        auto array = target_desc(kRgba8, 16, 16, false);
        array.dim = Dim::D2Array;
        array.levels = array.depth = 2;
        create_texture(mip_cleared, array);
        create_texture(clipped_dst, target_desc(kRgba8, 16, 16, false));
        SetRenderTargets mip_attachment{{mip_cleared}, 0, {}};
        mip_attachment.views[0].level = mip_attachment.views[0].layer = 1;
        const Rect small{0, 0, 8, 8}, large{0, 0, 16, 16};
        ClearTexture blue{mip_cleared, 1, 1, 1, small};
        const auto blue_words = words(0, 0, 1, 1);
        std::memcpy(blue.value, blue_words.data(), sizeof blue.value);
        driver.begin = std::exchange(vkCmdBeginRendering, watched_pass);
        const uint32_t passes_before = driver.passes;
        run({SetScissor{whole()}, mip_attachment, ClearColor{0, {0, 1, 0, 1}, 0xF}, blue,
             CopyTexture{mip_cleared, kWindow, 1, 0, small, small, 1, 1, 0, 1}});
        finish();
        expect(driver.passes == passes_before, "a transfer clear replaces the held clear of exactly the same mip and layer");

        run({clear_texture(large, words(1, 0, 0, 1), 0xF), mip_attachment, ClearColor{0, {0, 1, 0, 1}, 0xF},
             CopyTexture{kCleared, mip_cleared, 0, 1, small, small, 0, 1, 1, 1},
             CopyTexture{mip_cleared, kWindow, 1, 0, small, {8, 0, 8, 8}, 1, 1, 0, 1}});
        finish();
        expect(driver.passes == passes_before, "a transfer copy replaces the held clear of exactly the same mip and layer");
        vkCmdBeginRendering = driver.begin;

        blue.layer = 0;
        run({mip_attachment, ClearColor{0, {0, 1, 0, 1}, 0xF}, blue,
             CopyTexture{mip_cleared, kWindow, 1, 0, small, {16, 0, 8, 8}, 1, 1, 0, 1},
             SetRenderTargets{{clipped_dst}, 0, {}}, ClearColor{0, {0, 1, 0, 1}, 0xF},
             CopyTexture{kCleared, clipped_dst, 0, 0, {8, 0, 16, 16}, large},
             CopyTexture{clipped_dst, kWindow, 0, 0, large, {24, 0, 16, 16}}});
        present(kWindow);
        finish();
        const auto img = display.read_back();
        expect(is(img, 3, 3, 0, 0, 255) && is(img, 11, 3, 255, 0, 0), "the replacement clear and copy reach the window");
        expect(is(img, 19, 3, 0, 255, 0), "clearing a sibling layer preserves the target's held clear");
        expect(is(img, 27, 3, 255, 0, 0) && is(img, 35, 3, 0, 255, 0),
               "a clipped source copy preserves the uncovered part of its destination");
        destroy_texture(mip_cleared);
        destroy_texture(clipped_dst);
    }
    {
        constexpr TextureId recreated = 0xA003, replaced = 0xA004;
        const auto desc = target_desc(kRgba8, 8, 8, false);
        const SetRenderTargets first{{recreated}, 0, {}}, second{{replaced}, 0, {}};
        create_texture(recreated, desc);
        create_texture(replaced, desc);
        driver.begin = std::exchange(vkCmdBeginRendering, watched_pass);
        const uint32_t passes_before = driver.passes;
        run({SetScissor{whole()}, first, ClearColor{0, {1, 0, 0, 1}, 0xF},
             second, ClearColor{0, {1, 0, 0, 1}, 0xF}, SetRenderTargets{}});
        destroy_texture(recreated);
        create_texture(recreated, desc);
        create_texture(replaced, desc);
        run({first, ClearColor{0, {0, 1, 0, 1}, 0xF}, second, ClearColor{0, {0, 0, 1, 1}, 0xF},
             first, ClearColor{0, {1, 1, 0, 1}, 0xF}, SetRenderTargets{}});
        finish();
        expect(driver.passes == passes_before + 2, "only the newest pending clears survive destruction and replacement");
        run({second, ClearColor{0, {0, 1, 1, 1}, 0xF}, SetRenderTargets{}});
        finish();
        expect(driver.passes == passes_before + 3, "a drained texture can queue a new clear on the next submission");
        vkCmdBeginRendering = driver.begin;
        const Rect small{0, 0, 8, 8};
        run({CopyTexture{recreated, kWindow, 0, 0, small, small},
             CopyTexture{replaced, kWindow, 0, 0, small, {8, 0, 8, 8}}});
        present(kWindow);
        finish();
        const auto img = display.read_back();
        expect(is(img, 3, 3, 255, 255, 0) && is(img, 11, 3, 0, 255, 255),
               "reused deferred clear entries address the current textures");
        destroy_texture(recreated);
        destroy_texture(replaced);
    }
    {
        constexpr TextureId first = 0xA005, second = 0xA006, layered = 0xA007;
        auto desc = target_desc(kRgba8, 8, 8, false);
        create_texture(first, desc);
        create_texture(second, desc);
        desc.dim = Dim::D2Array, desc.depth = 2;
        create_texture(layered, desc);
        const SetRenderTargets sparse{{0, 0, first, 0, 0, 0, 0, second}, 0, {}};
        SetRenderTargets aliased{{0, layered, 0, 0, 0, 0, layered}, 0, {}};
        aliased.views[6].layer = 1;
        driver.begin = std::exchange(vkCmdBeginRendering, watched_pass);
        const uint32_t passes_before = driver.passes;
        run({SetScissor{whole()}, sparse, ClearColor{2, {1, 0, 0, 1}, 0xF}, ClearColor{7, {0, 1, 0, 1}, 0xF},
             SetRenderTargets{}});
        finish();
        expect(driver.passes == passes_before + 2, "two clears in sparse slots can both be deferred");
        run({aliased, ClearColor{1, {0, 0, 1, 1}, 0xF}, ClearColor{6, {1, 1, 0, 1}, 0xF},
             SetRenderTargets{}});
        finish();
        expect(driver.passes == passes_before + 3, "clears of two layers in sparse slots run together");
        vkCmdBeginRendering = driver.begin;
        const Rect small{0, 0, 8, 8};
        run({CopyTexture{first, kWindow, 0, 0, small, small},
             CopyTexture{second, kWindow, 0, 0, small, {8, 0, 8, 8}},
             CopyTexture{layered, kWindow, 0, 0, small, {16, 0, 8, 8}},
             CopyTexture{layered, kWindow, 0, 0, small, {24, 0, 8, 8}, 1, 1}});
        present(kWindow);
        finish();
        const auto img = display.read_back();
        expect(is(img, 3, 3, 255, 0, 0) && is(img, 11, 3, 0, 255, 0), "both deferred sparse clears reach the window");
        expect(is(img, 19, 3, 0, 0, 255) && is(img, 27, 3, 255, 255, 0), "both layers of the aliased attachment are cleared");
        for (TextureId texture : {first, second, layered}) destroy_texture(texture);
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

    // A bound view changes the clear type without changing the texture's backing bytes.
    {
        VkFormatProperties uint_props{}, sint_props{};
        vkGetPhysicalDeviceFormatProperties(display.gpu().physical, VK_FORMAT_R8G8B8A8_UINT, &uint_props);
        vkGetPhysicalDeviceFormatProperties(display.gpu().physical, VK_FORMAT_R8G8B8A8_SINT, &sint_props);
        if (uint_props.optimalTilingFeatures & sint_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
            constexpr TextureId integer_cleared = 0xA008;
            std::array<uint8_t, 8 * 8 * 4> pixels{};
            auto desc = target_desc(kRgba8, 8, 8, false);
            desc.cpu_visible = true;
            desc.memory = pixels.data();
            desc.storage_size = pixels.size();
            desc.stride = 8 * 4;
            create_texture(integer_cleared, desc);
            SetRenderTargets unsigned_view{{integer_cleared}, 0, {}};
            unsigned_view.views[0].nvn_format = 0x27;  // RGBA8_UINT
            auto signed_view = unsigned_view;
            signed_view.views[0].nvn_format = 0x28;  // RGBA8_SINT
            const auto has_pixel = [&](size_t x, std::array<uint8_t, 4> value) {
                return std::equal(value.begin(), value.end(), pixels.begin() + x * 4);
            };
            const float nan = std::numeric_limits<float>::quiet_NaN();
            run({unsigned_view, SetScissor{whole()}, ClearColor{0, {44.75f, -1, nan, 255}, 0xF}});
            finish();
            expect(has_pixel(0, {44, 0, 0, 255}), "full unsigned clear truncates fractions and clamps negatives and NaN");

            run({ClearColor{0, {0, 73, 0, 0}, 0x2}});
            finish();
            expect(has_pixel(0, {44, 73, 0, 255}), "masked unsigned clear uses the attachment view's numeric type");

            run({signed_view, SetScissor{{0, 0, 4, 8}}, ClearColor{0, {-7.75f, 17, -127, 126}, 0xF}});
            finish();
            expect(has_pixel(0, {249, 17, 129, 126}) && has_pixel(5, {44, 73, 0, 255}),
                   "a clipped signed clear changes the view type and preserves unscissored texels");

            run({SetRenderTargets{{integer_cleared}, 0, {}}, SetScissor{whole()}, ClearColor{0, {1, 0, 1, 1}, 0xF}});
            finish();
            expect(has_pixel(0, {255, 0, 255, 255}) && has_pixel(5, {255, 0, 255, 255}),
                   "restoring the ordinary view returns to normalized floating-point clears");
            destroy_texture(integer_cleared);
            finish();
        }
    }

    // The guest also has a signed packed 10:10:10:2 target. Its clears must use the integer paths.
    {
        constexpr uint32_t rgb10a2i = 0x6a;
        const auto packed_format = detail::host_format(rgb10a2i);
        const bool signed_packed = packed_format.vk == VK_FORMAT_A2B10G10R10_SINT_PACK32 &&
                                   packed_format.numeric == detail::Numeric::sint;
        expect(signed_packed, "packed RGB10A2I selects signed integer attachment operations");
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(display.gpu().physical, packed_format.vk, &properties);
        if (signed_packed && (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            constexpr TextureId target = 0xA009;
            std::array<uint32_t, 8 * 8> pixels{};
            auto desc = target_desc(rgb10a2i, 8, 8, false);
            desc.cpu_visible = true;
            desc.memory = reinterpret_cast<const uint8_t*>(pixels.data());
            desc.storage_size = sizeof pixels;
            desc.stride = 8 * 4;
            create_texture(target, desc);
            const auto packed = [](int r, int g, int b, int a) {
                return (uint32_t(r) & 1023) | (uint32_t(g) & 1023) << 10 |
                       (uint32_t(b) & 1023) << 20 | (uint32_t(a) & 3) << 30;
            };
            run({SetRenderTargets{{target}, 0, {}}, SetScissor{whole()}, ClearColor{0, {-7.75f, 17, -127, 1}, 0xF}});
            finish();
            expect(pixels[0] == packed(-7, 17, -127, 1), "packed RGB10A2I clears store signed component bits");
            run({SetScissor{{0, 0, 4, 8}}, ClearColor{0, {0, -4.25f, 0, 0}, 0x2}});
            finish();
            expect(pixels[0] == packed(-7, -4, -127, 1) && pixels[4] == packed(-7, 17, -127, 1),
                   "masked RGB10A2I clear preserves the other components and the unscissored texels");
            destroy_texture(target);
            finish();
        } else if (signed_packed) {
            std::puts("render_test: RGB10A2I attachment clears unsupported on this device");
        }
    }

    // An unbacked sampled-only RGB9_E5 texture still needs a transfer clear before reading it.
    {
        constexpr uint32_t rgb9_e5 = 0x40;
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(display.gpu().physical, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &properties);
        constexpr auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                  VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        const auto features = properties.optimalTilingFeatures;
        if ((features & required) == required && !(features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            constexpr TextureId missing = 0xA010, truncated = 0xA011, output = 0xA012;
            std::array<std::array<uint8_t, 4>, 8 * 8> pixels{};
            auto desc = target_desc(kRgba8, 8, 8, false);
            desc.cpu_visible = true;
            desc.memory = reinterpret_cast<const uint8_t*>(pixels.data());
            desc.storage_size = sizeof pixels;
            desc.stride = 8 * 4;
            create_texture(output, desc);
            run({SetRenderTargets{{output}, 0, {}}, SetScissor{whole()}, ClearColor{0, {1, 0, 0, 1}, 0xF}});
            finish();

            TextureDesc rgb9;
            rgb9.nvn_format = rgb9_e5;
            rgb9.width = rgb9.height = 4;
            rgb9.stride = 4 * 4;
            create_texture(missing, rgb9);
            const uint8_t short_data = 0xFF;
            rgb9.memory = &short_data;
            rgb9.storage_size = sizeof short_data;
            create_texture(truncated, rgb9);
            transfer_clears = 0;
            clear_color_image = vkCmdClearColorImage;
            vkCmdClearColorImage = count_transfer_clears;
            run({CopyTexture{missing, output, 0, 0, {0, 0, 4, 4}, {0, 0, 4, 4}},
                 CopyTexture{truncated, output, 0, 0, {0, 0, 4, 4}, {4, 0, 4, 4}}});
            finish();
            vkCmdClearColorImage = clear_color_image;
            expect(transfer_clears == 2, "sampled-only images are cleared when backing data is missing or short");
            expect(std::ranges::all_of(std::span(pixels).first(16), [](const auto& pixel) {
                       return pixel == std::array<uint8_t, 4>{0, 0, 0, 255};
                   }), "copying unbacked sampled-only images gives black RGB and opaque alpha");
            for (TextureId texture : {missing, truncated, output}) destroy_texture(texture);
            finish();
        }
    }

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

        run({SetRenderTargets{{kVisiblePitch}, 0}, SetScissor{whole()}, ClearColor{0, {1, 0, 0, 1}, 0xF}});
        present(kWindow);
        const bool was_throwing = qilin::host::throw_lost(true);
        qilin::host::lose_next_submit(VK_ERROR_DEVICE_LOST);
        bool lost = false;
        try {
            pump();
        } catch (const qilin::host::DeviceLost& error) {
            lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(was_throwing);
        expect(lost, "CPU-visible targets: the newer write is interrupted by device loss");
        detach(true);
        filtered = presented();
        display.renew_device();
        attach(display);
        run({CopyTexture{kVisiblePitch, kWindow, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}},
             CopyTexture{kVisibleTiled, kWindow, 0, 0, {0, 0, 20, 4}, {16, 0, 20, 4}}});
        present(kWindow);
        finish();
        const auto restored = display.read_back();
        expect(is(restored, 7, 7, 0, 255, 0) && is(restored, 35, 3, 255, 0, 255),
               "device recovery restores the last completed pitched and block-linear readbacks");
        // The later destruction check expects this earlier render target to have a live image.
        run({SetRenderTargets{{kTarget}, 0, {}}, ClearColor{0, {0, 0, 0, 1}, 0xF}});

        std::fill(vis_pitch.begin(), vis_pitch.end(), uint8_t{0x6b});
        run({CopyTexture{0, kVisiblePitch, 0, 0, whole(), whole()}});
        finish();
        expect(std::ranges::all_of(vis_pitch, [](uint8_t byte) { return byte == 0x6b; }),
               "a dropped texture copy does not overwrite guest-visible memory");

        watch_driver(true);
        driver.unsupported_views = 1;
        ClearTexture dropped;
        dropped.texture = kVisiblePitch;
        dropped.rect = {0, 0, 1, 1};
        run({dropped});
        finish();
        watch_driver(false);
        expect(!driver.unsupported_views && std::ranges::all_of(vis_pitch, [](uint8_t byte) { return byte == 0x6b; }),
               "a partial clear without an attachment view does not publish a readback");

        static PFN_vkCreateGraphicsPipelines create_clear_pipeline = nullptr;
        static int refused_clear_pipelines = 0;
        refused_clear_pipelines = 0;
        create_clear_pipeline = std::exchange(vkCreateGraphicsPipelines,
            +[](VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* descriptions,
                const VkAllocationCallbacks* allocator, VkPipeline* out) {
                if (count == 1 && descriptions->pColorBlendState && descriptions->pColorBlendState->attachmentCount == 1 &&
                    descriptions->pColorBlendState->pAttachments[0].colorWriteMask == 0xB) {
                    ++refused_clear_pipelines;
                    *out = VK_NULL_HANDLE;
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
                return create_clear_pipeline(device, cache, count, descriptions, allocator, out);
            });
        dropped.mask = 0xB;
        run({SetRenderTargets{{kVisiblePitch}, 0}, SetScissor{whole()},
             ClearColor{0, {0, 1, 0, 1}, 0xB}, dropped});
        finish();
        vkCreateGraphicsPipelines = create_clear_pipeline;
        expect(refused_clear_pipelines == 2 && std::ranges::all_of(vis_pitch, [](uint8_t byte) { return byte == 0x6b; }),
               "refused masked clear pipelines do not publish a guest readback");
        run({dropped});
        finish();
        expect(vis_pitch[0] == 0 && vis_pitch[1] == 0 && vis_pitch[3] == 0,
               "a later partial clear can use a view that failed to open before");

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
        SetRenderTargets lower_mip{{kVisiblePitch}, 0, {}};
        lower_mip.views[0].level = 1;
        run({lower_mip, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF}, ClearColor{0, {1, 0, 0, 1}, 1}});
        finish();
        expect(std::ranges::all_of(replacement, [](uint8_t byte) { return byte == 0x72; }),
               "rendering or masking a clear on a lower attachment mip does not read back level zero");
        destroy_texture(kVisiblePitch);
        destroy_texture(kVisibleTiled);
    }

    // A masked clear writes only its channels and uses the area shared with the smaller depth target.
    {
        constexpr TextureId narrow_depth = 0x22173;
        create_texture(narrow_depth, target_desc(kDepth32f, 16, 12, false));
        SetRenderTargets base{{kWindow}, 0, {}}, together{{kWindow}, narrow_depth, {}};
        run({base, SetScissor{whole()}, ClearColor{0, {0, 0, 1, 1}, 0xF},
             together, ClearColor{0, {0, 1, 0, 1}, 0x2}});
        present(kWindow);
        pump();
        finish();
        const auto image = display.read_back();
        expect(is(image, 15, 11, 0, 255, 255) && is(image, 16, 11, 0, 0, 255) &&
               is(image, 15, 12, 0, 0, 255), "masked color clear uses the shared render area");
        destroy_texture(narrow_depth);
    }

    // Invalid views must not redirect writes into mip zero or the first layer of the window image.
    {
        SetRenderTargets base{{kWindow}, 0, {}}, missing_mip = base, missing_layer = base;
        missing_mip.views[0].level = 99;
        missing_layer.views[0].layer = 99;
        run({base, SetScissor{whole()}, ClearColor{0, {0, 0, 1, 1}, 0xF},
             missing_mip, ClearColor{0, {1, 0, 0, 1}, 0xF},
             missing_layer, ClearColor{0, {0, 1, 0, 1}, 0x2}});
        present(kWindow);
        pump();
        finish();
        expect(is(display.read_back(), 8, 8, 0, 0, 255),
               "invalid mip and layer clears leave the window's base image intact");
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

    // Vertices that stand still move to the graphics card; written again they are drawn as they are now, the first
    // time and every other; written too often they are copied as before.
    if (uint8_t* const guest = guest_pages(65536)) {
        set_keep_buffers(guest, guest + 65536);
        const auto draw = [&] {
            run({SetRenderTargets{{kWindow}, 0, {}}, SetViewport{0, 0, float(kW), float(kH)}, SetScissor{whole()},
                 ClearColor{0, {0, 0, 0, 1}, 0xF}, BindProgram{kFlat},
                 BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(white), sizeof white},
                 BindVertexBuffer{0, guest + 64, 32768}, SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
                 SetVertexStreams{{{32, 0}}}, Draw{7, 0, 4}});
            present(kWindow);
            pump();
            finish();
        };
        const auto paint = [&](float r, float g) {
            Vertices all;
            all.quad(-1, -1, 1, 1, 0, r, g, 0, 1);
            std::memcpy(guest + 64, all.bytes(), all.size());
        };
        const auto shows = [&](uint8_t r, uint8_t g) { return is(display.read_back(), kW / 2, kH / 2, r, g, 0); };
        paint(1, 0);
        for (int k = 0; k < 8; ++k) draw();
        expect(kept_buffers() == 1 && shows(255, 0), "kept: vertices nobody writes are on the card");
        paint(0, 1);
        draw();
        expect(kept_buffers() == 0 && shows(0, 255), "kept: a write is seen at the next draw");
        for (int k = 0; k < 8; ++k) draw();
        expect(kept_buffers() == 1 && shows(0, 255), "kept: and once more when they stand still again");
        bool right = true;
        for (int k = 0; k < 12; ++k) {
            paint(float(k & 1), 1);
            draw();
            right &= shows(k & 1 ? 255 : 0, 255);
        }
        for (int k = 0; k < 8; ++k) draw();
        expect(right && kept_buffers() == 0 && shows(255, 255), "kept: written each frame, copied each frame");
        // Uniforms of a size that isn't whole 16-byte units: the descriptor's range is rounded up, and so is the buffer.
        ends.create = std::exchange(vkCreateBuffer, measured_buffer);
        ends.update = std::exchange(vkUpdateDescriptorSets, measured_sets);
        const float red_tint[] = {1, 0, 0, 1};
        auto* const uniform = guest + 40960;
        std::memcpy(uniform, red_tint, sizeof red_tint);
        Vertices still;
        still.quad(-1, -1, 1, 1, 0, 0.5f, 0.5f, 0.5f, 1);
        // (The buffer's variable named otherwise than by its members: how far the shader reads isn't known then, and the
        // whole buffer is what counts. Known, 16 bytes would be copied.)
        std::vector<uint32_t> named(std::begin(kFlatFrag), std::end(kFlatFrag));
        const uint32_t copied = named[3]++;
        uint32_t pointer = 0, variable = 0;
        for (size_t at = 5; at < named.size(); at += named[at] >> 16) {
            const uint32_t what = named[at] & 0xFFFF;
            if (what == 59 && named[at + 3] == 2) pointer = named[at + 1], variable = named[at + 2];  // OpVariable, Uniform
            if (what != 248) continue;                                                              // OpLabel
            named.insert(named.begin() + std::ptrdiff_t(at) + 2, {4u << 16 | 83, pointer, copied, variable});  // OpCopyObject
            break;
        }
        nx::gpu::ShaderInfo whole_fs = flat_fs;
        whole_fs.spirv = named;
        const ShaderStage whole_program[] = {{&flat_vs, nullptr}, {&whole_fs, nullptr}};
        constexpr ProgramId kWhole = 0x77;
        create_program(kWhole, whole_program);
        const auto draw_whole = [&] {
            run({SetRenderTargets{{kWindow}, 0, {}}, SetViewport{0, 0, float(kW), float(kH)}, SetScissor{whole()},
                 ClearColor{0, {0, 0, 0, 1}, 0xF}, BindProgram{kWhole},
                 BindUniformBuffer{nx::gpu::Stage::fragment, 0, uniform, 4100},
                 BindVertexBuffer{0, still.bytes(), still.size()}, SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
                 SetVertexStreams{{{32, 0}}}, Draw{7, 0, 4}});
            present(kWindow);
        };
        for (int k = 0; k < 8; ++k) {
            draw_whole();
            pump();
            finish();
        }
        expect(kept_buffers() == 1 && ends.seen && is(display.read_back(), kW / 2, kH / 2, 128, 0, 0),
               "kept: uniforms of an odd size are on the card");
        // Leave the earlier frame's shader write pending until the draw actually needs it.
        const auto fence_status = std::exchange(vkGetFenceStatus, hold_recovery_fence);
        const auto swap_and_present = [&](uint8_t* memory) {
            run({BindProgram{kSwap}, BindStorageBuffer{nx::gpu::Stage::compute, 0, memory, sizeof red_tint}, Dispatch{1, 1, 1}});
            present(kWindow);
        };
        alignas(16) float unrelated[] = {1, 0, 0, 1};
        swap_and_present(uniform);
        swap_and_present(reinterpret_cast<uint8_t*>(unrelated));
        pump();
        expect(std::memcmp(uniform, red_tint, sizeof red_tint) == 0, "kept: the shader result is not yet in guest memory");
        draw_whole();
        pump();
        expect(unrelated[0] == 1 && unrelated[2] == 0, "kept: a draw leaves a newer unrelated write pending");
        vkGetFenceStatus = fence_status;
        finish();
        expect(unrelated[0] == 0 && unrelated[2] == 1, "kept: the unrelated write still completes when explicitly waited for");
        expect(kept_buffers() == 0 && is(display.read_back(), kW / 2, kH / 2, 0, 0, 128),
               "kept: a draw sees an earlier frame's shader write instead of the old cached uniform");

        // Two disjoint writes both belong to the wider uniform read. Their slot
        // numbers can wrap, so select the latest one in submission order.
        const float blue_tint[] = {0, 0, 1, 1};
        std::memcpy(uniform + 64, red_tint, sizeof red_tint);
        std::memcpy(uniform + 80, red_tint, sizeof red_tint);
        vkGetFenceStatus = hold_recovery_fence;
        swap_and_present(uniform + 64);
        swap_and_present(uniform + 80);
        pump();
        draw_whole();
        pump();
        expect(std::memcmp(uniform + 64, blue_tint, sizeof blue_tint) == 0 &&
                   std::memcmp(uniform + 80, blue_tint, sizeof blue_tint) == 0,
               "kept: a draw waits for both earlier writes that overlap its uniform");
        vkGetFenceStatus = fence_status;
        finish();

        vkGetFenceStatus = hold_recovery_fence;
        swap_and_present(uniform + 64);
        swap_and_present(uniform + 80);
        pump();
        expect(std::memcmp(uniform + 64, blue_tint, sizeof blue_tint) == 0 &&
                   std::memcmp(uniform + 80, blue_tint, sizeof blue_tint) == 0,
               "finish: both frames still have pending shader writes");
        static PFN_vkWaitForFences wait_for_fences = nullptr;
        static std::set<VkFence> waited;
        wait_for_fences = std::exchange(vkWaitForFences, +[](VkDevice device, uint32_t count, const VkFence* fences,
                                                            VkBool32 all, uint64_t timeout) {
            waited.insert(fences, fences + count);
            return wait_for_fences(device, count, fences, all, timeout);
        });
        finish();
        vkWaitForFences = wait_for_fences;
        vkGetFenceStatus = fence_status;
        expect(waited.size() == 1 && std::memcmp(uniform + 64, red_tint, sizeof red_tint) == 0 &&
                   std::memcmp(uniform + 80, red_tint, sizeof red_tint) == 0,
               "finish: one fence completes both queued frames and publishes their writes");
        waited.clear();
        expect(!ends.past, "kept: no descriptor reaches past its buffer");
        destroy_program(kWhole);
        pump();
        finish();
        vkCreateBuffer = ends.create, vkUpdateDescriptorSets = ends.update;
        set_keep_buffers(nullptr, nullptr);
    }

    // 18. What is asked of the driver, and what it may refuse.
    {
        constexpr TextureId kHalf = 0xE100, kOther = 0xE200, kBig = 0xE300, kLate = 0xE400;
        create_program(kTextured, textured);
        const auto show = [&] {
            present(kWindow);
            pump();
            finish();
            return display.read_back();
        };
        const auto sampled = [&](uint32_t index, Rect where) {
            return std::vector<Command>{BindProgram{kTextured}, SetTexturePool{1}, SetSamplerPool{2}, SetScissor{where},
                                        BindTexture{nx::gpu::Stage::fragment, 0, index | 3u << 20}, Draw{7, 12, 4, 0, 1}};
        };
        const auto both = [](std::vector<Command> a, const std::vector<Command>& b) {
            a.insert(a.end(), b.begin(), b.end());
            return a;
        };
        const Rect left{0, 0, kW / 2, kH}, right{kW / 2, 0, kW / 2, kH};
        watch_driver(true);

        // A texture seen in its own format is made for that one and its sRGB twin; the first view in another (SNORM, whose
        // 127 is 1) makes it one for all, with its texels, and the views the frame has already used stay right.
        std::vector<uint8_t> halves(64, 0);
        for (int k = 0; k < 4; ++k) halves[size_t(k / 2) * 32 + size_t(k % 2) * 4] = 127, halves[size_t(k / 2) * 32 + size_t(k % 2) * 4 + 3] = 127;
        TextureDesc hd = qd;
        hd.memory = halves.data();
        create_texture(kHalf, hd);
        TextureView snorm = view;
        snorm.nvn_format = 0x26;
        register_texture(1, 9, kHalf, view);
        register_texture(1, 10, kHalf, snorm);
        run(with_setup(sampled(9, whole())));
        auto img = show();
        expect(driver.closed == 1 && driver.open == 0 && is(img, 5, 5, 127, 0, 0), "image: made for the formats it is seen in");
        run(with_setup(both(sampled(9, left), sampled(10, right))));
        img = show();
        expect(driver.closed == 1 && driver.open == 1 && is(img, 5, 5, 127, 0, 0) && is(img, 40, 5, 255, 0, 0),
               "image: made for any format at the first view that asks, with what it held");
        run(with_setup(both(sampled(10, left), sampled(9, right))));
        img = show();
        expect(driver.closed + driver.open == 2 && is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 127, 0, 0), "image: and only once");

        // A texture gone takes the descriptor sets that name it, not the others'.
        create_texture(kOther, qd);
        register_texture(1, 11, kOther, view);
        for (int k = 0; k < 4; ++k) run(with_setup(both(sampled(9, left), sampled(11, right)))), show();
        destroy_texture(kOther);
        for (int k = 0; k < 4; ++k) run(with_setup({ClearColor{0, {0, 0, 0, 1}, 0xF}})), show();
        update_descriptors = std::exchange(vkUpdateDescriptorSets, count_descriptor_update);
        descriptor_batches = 0;
        for (int k = 0; k < 4; ++k) run(with_setup(sampled(9, left))), show();
        const uint32_t written = descriptor_batches;
        vkUpdateDescriptorSets = update_descriptors;
        // (One a present is the display's own.)
        expect(written <= 4, "descriptor sets: another texture's end leaves a draw's as they were");

        // No memory for a big image: textures the frame doesn't use give theirs, and come back when they are drawn with.
        create_texture(kOther, qd);
        run(with_setup(sampled(11, whole())));
        show();
        TextureDesc big = target_desc(kRgba8, 4096, 4096, false);
        create_texture(kBig, big);
        const uint64_t before_big = live_images();
        driver.refuse_memory = 2;
        run({SetRenderTargets{{kBig}, 0, {}}, SetScissor{{0, 0, 8, 8}}, ClearColor{0, {1, 0, 0, 1}, 0xF}});
        pump();
        finish();
        expect(!driver.refuse_memory && live_images() < before_big + 1, "no memory: unused textures make room for a new image");
        run(with_setup(sampled(11, whole())));
        img = show();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 5, 20, 0, 0, 255) && is(img, 40, 20, 255, 255, 255),
               "no memory: and are back at their next draw");
        destroy_texture(kBig);

        // The system is short of memory: the chunks a load took go too, and what is drawn next is whole.
        {
            constexpr uint32_t kLoaded = 12;
            constexpr TextureId kFirst = 0x7100000;
            std::vector<uint8_t> all_white(size_t(1024) * 768 * 4, 0xFF);
            TextureDesc loaded = qd;
            loaded.width = 1024, loaded.height = 768, loaded.stride = 4096;
            loaded.memory = all_white.data(), loaded.storage_size = all_white.size();
            chunks.create = std::exchange(vkCreateBuffer, chunk_made);
            chunks.destroy = std::exchange(vkDestroyBuffer, chunk_gone);
            std::vector<Command> load;
            for (uint32_t k = 0; k < kLoaded; ++k) {
                create_texture(kFirst + k, loaded);
                register_texture(1, 20 + k, kFirst + k, view);
                for (Command& c : sampled(20 + k, whole())) load.push_back(c);
            }
            run(with_setup(load));
            show();
            const size_t held = chunks.made.size();
            release_unused();
            const size_t kept = chunks.made.size();
            expect(held >= 5 && kept + 4 <= held, "short of memory: a load's upload chunks are given back");
            run(with_setup(sampled(11, whole())));
            img = show();
            expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 20, 255, 255, 255), "short of memory: and the next picture is whole");
            for (uint32_t k = 0; k < kLoaded; ++k) destroy_texture(kFirst + k);
            finish();
            vkCreateBuffer = chunks.create, vkDestroyBuffer = chunks.destroy;
        }

        // No memory for a view or a sampler, once each: made after all, the picture whole.
        create_texture(kLate, qd);
        register_texture(1, 12, kLate, view);
        SamplerDesc clamped;
        clamped.lod_bias = 0.25f;
        register_sampler(2, 4, clamped);
        driver.refuse_views = driver.refuse_samplers = 1;
        run(with_setup({BindProgram{kTextured}, SetTexturePool{1}, SetSamplerPool{2},
                        BindTexture{nx::gpu::Stage::fragment, 0, 12 | 4u << 20}, Draw{7, 12, 4, 0, 1}}));
        img = show();
        expect(!driver.refuse_views && !driver.refuse_samplers && is(img, 5, 5, 255, 0, 0) && is(img, 40, 20, 255, 255, 255),
               "no memory: a view and a sampler are asked for again");

        // A draw into nothing neither ends the pass nor has its textures made.
        TextureDesc none = qd;
        create_texture(kOther, none);  // (new: its image is yet to be made)
        const uint64_t images_before = live_images();
        driver.passes = 0;
        run(with_setup({ClearColor{0, {0, 0, 1, 1}, 0xF}, BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(white), sizeof white},
                        Draw{7, 0, 4, 0, 1}, SetViewport{0, 0, 0, float(kH)}, BindProgram{kTextured}, SetTexturePool{1}, SetSamplerPool{2},
                        BindTexture{nx::gpu::Stage::fragment, 0, 11 | 3u << 20}, Draw{7, 12, 4, 0, 1},
                        SetViewport{0, 0, float(kW), float(kH)}, BindProgram{kFlat}, Draw{7, 4, 4, 0, 1}}));
        pump();
        finish();
        expect(driver.passes == 1 && live_images() <= images_before, "a draw with an empty viewport leaves the pass alone");
        img = show();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, 40, 5, 0, 255, 0) && is(img, 40, 20, 0, 0, 255), "and the draws around it are there");

        // A stream an instance too short: zeros for the rest, not what the next upload holds.
        const float one_colour[4] = {1, 0, 0, 1};
        run(with_setup({ClearColor{0, {0, 0, 1, 1}, 0xF}, BindVertexBuffer{1, reinterpret_cast<const uint8_t*>(one_colour), sizeof one_colour},
                        SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 1, 0}}}, SetVertexStreams{{{32, 0}, {16, 1}}}, Draw{7, 12, 4, 0, 2}}));
        img = show();
        expect(is(img, 5, 5, 0, 0, 0) && is(img, 60, 30, 0, 0, 0), "an instance past its stream's end reads zeros");

        // Written by a shader in one frame, read as uniforms in the next, both given at once.
        alignas(16) float later[8] = {1, 0.5f, 0, 1};
        run({BindProgram{kSwap}, BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(later), sizeof later},
             Dispatch{1, 1, 1}});
        present(kWindow);
        run(with_setup({BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(later), sizeof later},
                        Draw{7, 24, 4, 0, 1}}));
        img = show();
        expect(is(img, 5, 5, 0, 128, 255), "a shader's write is seen by the frame after it");

        // The display's own part of a present: one stop before its pass, one after.
        driver.barriers = 0;
        display.present_again();
        expect(driver.barriers <= 2, "present: two barrier commands");

        watch_driver(false);
        for (const TextureId gone : {kHalf, kOther, kLate}) destroy_texture(gone);
        destroy_program(kTextured);
        run({CopyTexture{kTiled, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}, 0, 1, 0, 1, 0}});  // (its image back, for 6. below)
        pump();
        finish();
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
    // A window texture is shown itself, with no copy made; the next one drawn into meanwhile doesn't show.
    {
        constexpr TextureId other = 0xB6AB;
        create_texture(other, target_desc(0x9a, kW, kH, true));
        const uint64_t images = live_images();
        run({SetRenderTargets{{other}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF}});
        pump();
        finish();
        expect(live_images() == images + 1, "present: the window texture alone, no image for a copy");
        display.present_again();
        expect(is(display.read_back(), kW / 2, kH / 2, 255, 0, 128), "present: the picture shown again is still the shown one");
        present(other);
        run({SetRenderTargets{{bgra_window}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 0, 1, 1}, 0xF}});
        present(bgra_window, 0, {0, 0, kW / 2, kH});  // (cropped: a copy, of that size)
        pump();
        finish();
        const auto cropped = screenshot();
        expect(cropped.width == kW / 2 && is(cropped.rgba, 0, 0, 0, 0, 255), "present: a crop is copied");
        destroy_texture(other);
        finish();
        expect(screenshot().width == kW / 2, "present: another texture's end leaves the shown picture");
    }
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

    auto& dynamic_limit = display.gpu().properties.limits.maxDescriptorSetUniformBuffersDynamic;
    const auto previous_limit = std::exchange(dynamic_limit, 0);
    attach(display);
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    create_program(kFlat, flat);
    alignas(16) const float wide_tint[1024] = {0, 0, 1, 1};
    static_tint_range = 0;
    update_descriptors = std::exchange(vkUpdateDescriptorSets, count_descriptor_update);
    run(with_setup({
        BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(wide_tint), sizeof wide_tint},
        Draw{7, 24, 4, 0, 1},
    }));
    present(kWindow);
    finish();
    vkUpdateDescriptorSets = update_descriptors;
    expect(static_tint_range == 4 * sizeof(float) && is(display.read_back(), kW / 2, kH / 2, 0, 0, 255),
           "static uniforms: the range ends at the shader's read and the draw uses its tint");
    {
        const uint64_t shown = presented();
        const uint64_t sequence = last_present().number;
        expect(!screenshot().rgba.empty(), "display rejection: the accepted picture can be captured");
        set_present_filter([](VkCommandBuffer, PresentFrame frame) { frame.view = VK_NULL_HANDLE; return frame; });
        present(kWindow);
        finish();
        expect(presented() == shown && last_present().number == sequence + 1 && !last_present().has_image,
               "display rejection: an immediate present retires without a shown picture");
        expect(screenshot().rgba.empty(), "display rejection: an unshown image cannot be captured");

        set_present_at_flip(true);
        const uint64_t flip = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()) + 250'000'000;
        present(kWindow, flip);
        pump_wait(0);
        expect(last_present().number == sequence + 1, "display rejection: the delayed picture is held until its flip");
        finish();
        expect(presented() == shown && last_present().number == sequence + 2 && !last_present().has_image,
               "display rejection: a held present retires without a shown picture");
        set_present_at_flip(false);
        set_present_filter({});
        present(kWindow);
        finish();
        expect(presented() == shown + 1 && last_present().number == sequence + 3 && last_present().has_image,
               "display rejection: the next accepted picture is shown and counted");
        expect(!screenshot().rgba.empty(), "display rejection: capture works again after the next accepted picture");
    }
    destroy_program(kFlat);
    destroy_texture(kWindow);
    finish();
    detach();
    dynamic_limit = previous_limit;

    attach(display);
    constexpr TextureId stable = 0xA850, changed = 0xA851, snapshots_array = 0xA852, snapshots_depth = 0xA853;
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    create_texture(stable, target_desc(kRgba8, 8, 8, false));
    create_texture(changed, target_desc(kRgba8, 8, 8, false));
    TextureDesc array_desc = target_desc(kRgba8, 8, 8, false);
    array_desc.dim = Dim::D2Array, array_desc.depth = array_desc.levels = 2;
    create_texture(snapshots_array, array_desc);
    create_texture(snapshots_depth, target_desc(0x35, 8, 8, false));  // DEPTH24_STENCIL8 or the device's fallback
    create_program(kFlat, flat);
    create_program(kTextured, textured);
    register_texture(1, 2, snapshots_depth, {});
    register_sampler(1, 2, SamplerDesc{});
    driver.begin = std::exchange(vkCmdBeginRendering, watched_pass);
    run({SetRenderTargets{{}, snapshots_depth, {}}, SetScissor{whole()},
         ClearDepthStencil{0.25f, true, 0, 0}, ClearDepthStencil{1.0f, false, 0xA7, 0xFF}});
    finish();
    expect(driver.last_depth_clear_aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) &&
           driver.last_depth_clear.depth == 0.25f && driver.last_depth_clear.stencil == 0xA7,
           "a standalone deferred clear retains independently set depth and stencil values");

    run(with_setup({SetRenderTargets{{}, snapshots_depth, {}}, ClearDepthStencil{1.0f, false, 5, 0xFF},
                    SetRenderTargets{{stable}, snapshots_depth, {}}, SetViewport{0, 0, 8, 8},
                    Draw{7, 12, 4, 0, 1}}));
    finish();
    expect(driver.last_depth_clear_aspects == VK_IMAGE_ASPECT_STENCIL_BIT && driver.last_depth_clear.stencil == 5,
           "taking the next held stencil clear does not reuse the previous depth clear");
    vkCmdBeginRendering = driver.begin;

    const CopyTexture stable_sample{stable, kWindow, 0, 0, {0, 0, 8, 8}, {8, 0, 8, 8}};
    const CopyTexture changed_sample{changed, kWindow, 0, 0, {0, 0, 8, 8}, {16, 0, 8, 8}};
    const CopyTexture array_base{snapshots_array, kWindow, 0, 0, {0, 0, 8, 8}, {24, 0, 8, 8}};
    const CopyTexture array_lower{snapshots_array, kWindow, 1, 0, {0, 0, 4, 4}, {32, 0, 4, 4}, 1, 1};
    constexpr uint32_t one_bits = std::bit_cast<uint32_t>(1.0f);
    const ClearTexture base_mip{snapshots_array, 0, 0, 1, {0, 0, 8, 8}, 0, {one_bits, one_bits, 0, one_bits}};
    const ClearTexture lower_mip{snapshots_array, 1, 1, 1, {0, 0, 4, 4}, 0, {0, 0, one_bits, one_bits}};
    run({SetRenderTargets{{stable}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF},
         SetRenderTargets{{changed}, 0, {}}, ClearColor{0, {1, 0, 0, 1}, 0xF}, stable_sample, changed_sample,
         base_mip, lower_mip, array_base, array_lower, SetRenderTargets{{}, snapshots_depth, {}},
         ClearDepthStencil{1.0f, false, 3, 0xFF},
         ClearDepthStencil{0.75f, true, 4, 0x04}});  // stencil becomes 7 through a masked clear before the depth clear
    SetDepthStencil read_only_depth;
    read_only_depth.depth_test = true;
    read_only_depth.depth_write = false;
    const auto sample_depth_in_place = with_setup({
        SetRenderTargets{{kWindow}, snapshots_depth, {}}, read_only_depth, BindProgram{kTextured},
        SetTexturePool{1}, SetSamplerPool{1}, BindTexture{nx::gpu::Stage::fragment, 0, 2 | 2u << 20},
        Draw{7, 24, 4, 0, 1},
    });
    run(sample_depth_in_place);
    copy_image_to_buffer = std::exchange(vkCmdCopyImageToBuffer, count_recovery_copy);
    for (int frame = 0; frame < 121; ++frame) present(kWindow);
    finish();
    vkCmdCopyImageToBuffer = copy_image_to_buffer;
    expect(recovery_copies == 2 && recovery_array_mips == 3, "the cache captures stable targets and all array mips");
    expect(recovery_depth_planes == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT),
           "the cache captures depth and stencil as separate planes");

    run(sample_depth_in_place);  // read-only binding after the snapshot must leave it usable
    run(with_setup({SetRenderTargets{{stable}, 0, {}}, SetChannelMasks{0}, Draw{7, 24, 4, 0, 1},
                    SetChannelMasks{0xFFFFFFFF}}));
    run({SetRenderTargets{{changed}, 0, {}}, ClearColor{0, {0, 0, 1, 1}, 0xF}});
    finish();
    present(kWindow);
    const bool was_throwing = qilin::host::throw_lost(true);
    qilin::host::lose_next_submit(VK_ERROR_DEVICE_LOST);
    bool lost = false;
    try {
        pump();
    } catch (const qilin::host::DeviceLost& error) {
        lost = error.result == VK_ERROR_DEVICE_LOST;
    }
    qilin::host::throw_lost(was_throwing);
    expect(lost, "GPU-only snapshots: the device was lost");
    detach(true);
    display.renew_device();
    attach(display);
    SetDepthStencil restored_depth;
    restored_depth.depth_test = true, restored_depth.depth_write = false, restored_depth.stencil_test = true;
    restored_depth.front.func = restored_depth.back.func = 3;  // EQUAL (stencil)
    SetStencilValues restored_stencil;
    restored_stencil.front.ref = restored_stencil.back.ref = 7;
    run(with_setup({SetRenderTargets{{kWindow}, snapshots_depth, {}}, SetDepthStencil{restored_depth},
                    restored_stencil, Draw{7, 12, 4, 0, 1}, stable_sample, changed_sample, array_base, array_lower}));
    present(kWindow);
    finish();
    const auto snapshot_picture = display.read_back();
    expect(is(snapshot_picture, 5, 5, 255, 0, 0), "restored depth and stencil both accept the red draw");
    expect(is(snapshot_picture, 15, 7, 0, 255, 0), "a stable GPU-only target is restored from the completed snapshot");
    expect(is(snapshot_picture, 23, 7, 0, 0, 0), "rewriting a target invalidates the previous snapshot");
    expect(is(snapshot_picture, 31, 7, 255, 255, 0) && is(snapshot_picture, 35, 3, 0, 0, 255),
           "the restored snapshot preserves different array layers and mip colours");
    for (TextureId snapshot_id : {stable, changed, snapshots_array, snapshots_depth, kWindow}) destroy_texture(snapshot_id);
    finish();
    detach();
    // Fill the recovery cache, then use a new target after three of those snapshots go cold.
    // The recently used red target should remain recoverable alongside the new green one.
    attach(display);
    constexpr std::array<TextureId, 4> old_snapshots{0xA860, 0xA861, 0xA862, 0xA863};
    constexpr TextureId new_snapshot = 0xA864;
    create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
    constexpr Rect recovery_corner{0, 0, 8, 8};
    const CopyTexture warm_snapshot{old_snapshots[0], kWindow, 0, 0, recovery_corner, {16, 0, 8, 8}};
    const CopyTexture new_sample{new_snapshot, kWindow, 0, 0, recovery_corner, {24, 0, 8, 8}};
    for (TextureId old_snapshot : old_snapshots) {
        create_texture(old_snapshot, target_desc(kRgba8, 1024, 1024, false));
        run({SetRenderTargets{{old_snapshot}, 0, {}}, SetScissor{whole()}, ClearColor{0, {1, 0, 0, 1}, 0xF},
             CopyTexture{old_snapshot, kWindow, 0, 0, recovery_corner, recovery_corner}});
    }
    large_recovery_buffers = large_recovery_copies = 0;
    create_recovery_buffer = std::exchange(vkCreateBuffer, count_large_recovery_buffers);
    copy_image_to_buffer = std::exchange(vkCmdCopyImageToBuffer, count_recovery_copy);
    for (int frame = 0; frame < 121; ++frame) present(kWindow);
    finish();
    vkCreateBuffer = create_recovery_buffer;
    vkCmdCopyImageToBuffer = copy_image_to_buffer;
    expect(large_recovery_copies == old_snapshots.size(), "four large snapshots fill the recovery cache");
    expect(large_recovery_buffers == 1, "completed recovery copies reuse the large staging buffer");

    create_texture(new_snapshot, target_desc(kRgba8, 16, 16, false));
    run({SetRenderTargets{{new_snapshot}, 0, {}}, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF},
         warm_snapshot, new_sample});
    for (int frame = 0; frame < 30; ++frame) present(kWindow);
    finish();
    present(kWindow);
    const bool cache_test_throwing = qilin::host::throw_lost(true);
    qilin::host::lose_next_submit(VK_ERROR_DEVICE_LOST);
    bool cache_test_lost = false;
    try {
        pump();
    } catch (const qilin::host::DeviceLost& error) {
        cache_test_lost = error.result == VK_ERROR_DEVICE_LOST;
    }
    qilin::host::throw_lost(cache_test_throwing);
    expect(cache_test_lost, "full recovery cache: the device was lost");
    detach(true);
    display.renew_device();
    attach(display);
    run({warm_snapshot, new_sample});
    present(kWindow);
    finish();
    const auto rotated_snapshots = display.read_back();
    expect(is(rotated_snapshots, 19, 3, 255, 0, 0), "a recently used snapshot survives cache pressure");
    expect(is(rotated_snapshots, 27, 3, 0, 255, 0), "a cold snapshot makes room for a newly used render target");
    for (TextureId old_snapshot : old_snapshots) destroy_texture(old_snapshot);
    destroy_texture(new_snapshot);
    destroy_texture(kWindow);
    finish();
    detach();

    // Snapshot mip chains at separate checkpoints. A later write can invalidate one
    // captured mip, and a large base mip must not exclude its affordable lower mips.
    attach(display);
    {
        constexpr TextureId retained_mips = 0xA870, large_mips = 0xA871, refreshed_mips = 0xA872, pending_mips = 0xA873;
        auto retained_desc = target_desc(kRgba8, 8, 8, false);
        retained_desc.levels = 2;
        auto large_desc = target_desc(kRgba8, 1536, 1024, false);
        large_desc.levels = 3;
        auto refreshed_desc = target_desc(kRgba8, 32, 32, false);
        refreshed_desc.levels = 2;
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_texture(retained_mips, retained_desc);
        create_texture(large_mips, large_desc);
        const CopyTexture retained_base{retained_mips, kWindow, 0, 0, {0, 0, 4, 4}, {0, 0, 4, 4}};
        const CopyTexture retained_lower{retained_mips, kWindow, 1, 0, {0, 0, 4, 4}, {4, 0, 4, 4}};
        const CopyTexture large_base{large_mips, kWindow, 0, 0, {0, 0, 4, 4}, {8, 0, 4, 4}};
        const CopyTexture large_lower{large_mips, kWindow, 1, 0, {0, 0, 4, 4}, {12, 0, 4, 4}};
        const CopyTexture refreshed_base{refreshed_mips, kWindow, 0, 0, {0, 0, 4, 4}, {16, 0, 4, 4}};
        const CopyTexture refreshed_lower{refreshed_mips, kWindow, 1, 0, {0, 0, 4, 4}, {20, 0, 4, 4}};
        const CopyTexture pending_base{pending_mips, kWindow, 0, 0, {0, 0, 4, 4}, {24, 0, 4, 4}};
        const CopyTexture pending_lower{pending_mips, kWindow, 1, 0, {0, 0, 4, 4}, {28, 0, 4, 4}};
        const ClearTexture busy_base{large_mips, 0, 0, 1, {0, 0, 1536, 1024}, 0, {one_bits, 0, 0, one_bits}};
        run({ClearTexture{retained_mips, 0, 0, 1, {0, 0, 8, 8}, 0, {0, one_bits, 0, one_bits}},
             ClearTexture{retained_mips, 1, 0, 1, {0, 0, 4, 4}, 0, {0, 0, one_bits, one_bits}},
             busy_base, ClearTexture{large_mips, 1, 0, 1, {0, 0, 768, 512}, 0, {one_bits, one_bits, 0, one_bits}},
             retained_lower, large_lower});
        for (int frame = 0; frame < 59; ++frame) present(kWindow);
        run({busy_base});
        for (int frame = 0; frame < 2; ++frame) present(kWindow);
        finish();
        create_texture(refreshed_mips, refreshed_desc);
        run({ClearTexture{refreshed_mips, 0, 0, 1, {0, 0, 32, 32}, 0, {0, one_bits, 0, one_bits}},
             ClearTexture{refreshed_mips, 1, 0, 1, {0, 0, 16, 16}, 0, {0, one_bits, one_bits, one_bits}}, refreshed_lower});
        for (int frame = 0; frame < 30; ++frame) present(kWindow);
        finish();
        run({ClearTexture{refreshed_mips, 0, 0, 1, {0, 0, 32, 32}, 0, {one_bits, 0, one_bits, one_bits}}});
        refreshed_recovery_mips = 0;
        copy_image_to_buffer = std::exchange(vkCmdCopyImageToBuffer, count_recovery_copy);
        for (int frame = 0; frame < 30; ++frame) present(kWindow);
        finish();
        vkCmdCopyImageToBuffer = copy_image_to_buffer;
        expect(refreshed_recovery_mips == 1, "only the invalidated mip is copied again");
        auto pending_desc = target_desc(kRgba8, 64, 16, false);
        pending_desc.levels = 2;
        create_texture(pending_mips, pending_desc);
        run({ClearTexture{pending_mips, 0, 0, 1, {0, 0, 64, 16}, 0, {one_bits, 0, 0, one_bits}},
             ClearTexture{pending_mips, 1, 0, 1, {0, 0, 32, 8}, 0, {one_bits, 0, one_bits, one_bits}}, pending_lower});
        for (int frame = 0; frame < 28; ++frame) present(kWindow);
        finish();
        pending_recovery_mips = 0;
        copy_image_to_buffer = std::exchange(vkCmdCopyImageToBuffer, count_recovery_copy);
        const auto fence_status = std::exchange(vkGetFenceStatus, hold_recovery_fence);
        present(kWindow);
        pump();
        expect(pending_recovery_mips == 3, "both mips are copied into the pending snapshot");
        run({ClearTexture{pending_mips, 0, 0, 1, {0, 0, 64, 16}, 0, {0, one_bits, 0, one_bits}}});
        pump();
        vkGetFenceStatus = fence_status;
        vkCmdCopyImageToBuffer = copy_image_to_buffer;
        run({ClearTexture{retained_mips, 0, 0, 1, {0, 0, 8, 8}, 0, {one_bits, 0, 0, one_bits}}});
        finish();
        present(kWindow);
        const bool partial_was_throwing = qilin::host::throw_lost(true);
        qilin::host::lose_next_submit(VK_ERROR_DEVICE_LOST);
        bool partial_lost = false;
        try {
            pump();
        } catch (const qilin::host::DeviceLost& error) {
            partial_lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(partial_was_throwing);
        expect(partial_lost, "partial mip snapshots: the device was lost");
        detach(true);
        display.renew_device();
        attach(display);
        run({retained_base, retained_lower, large_base, large_lower, refreshed_base, refreshed_lower, pending_base, pending_lower});
        present(kWindow);
        finish();
        const auto mip_recovery = display.read_back();
        expect(is(mip_recovery, 2, 2, 0, 0, 0), "a written base mip is not restored from an old snapshot");
        expect(is(mip_recovery, 6, 2, 0, 0, 255), "an untouched mip survives a write to another mip");
        expect(is(mip_recovery, 10, 2, 0, 0, 0) && is(mip_recovery, 14, 2, 255, 255, 0),
               "a quiet mip can be captured even while the oversized base mip is written");
        expect(is(mip_recovery, 18, 2, 255, 0, 255) && is(mip_recovery, 22, 2, 0, 255, 255),
               "a newly captured mip joins the older valid mip in the cache");
        expect(is(mip_recovery, 26, 2, 0, 0, 0) && is(mip_recovery, 30, 2, 255, 0, 255),
               "a write during readback invalidates only its mip in the pending snapshot");
        for (TextureId saved_target : {retained_mips, large_mips, refreshed_mips, pending_mips, kWindow}) destroy_texture(saved_target);
        finish();
    }
    detach();

    // An array snapshot keeps independent layers even across word boundaries.
    // One layer is busy at capture, and another is overwritten after capture.
    attach(display);
    {
        constexpr TextureId recovery_array = 0xA874, large_recovery_array = 0xA875;
        auto layers_desc = target_desc(kRgba8, 16, 16, false);
        layers_desc.dim = Dim::D2Array;
        layers_desc.depth = 70;
        layers_desc.levels = 2;
        create_texture(recovery_array, layers_desc);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        const CopyTexture saved_layer{recovery_array, kWindow, 1, 0, {0, 0, 8, 8}, {0, 0, 8, 8}, 63, 1};
        const CopyTexture rewritten_layer{recovery_array, kWindow, 1, 0, {0, 0, 8, 8}, {8, 0, 8, 8}, 64, 1};
        const CopyTexture busy_layer{recovery_array, kWindow, 1, 0, {0, 0, 8, 8}, {16, 0, 8, 8}, 65, 1};
        const CopyTexture untouched_layer{recovery_array, kWindow, 1, 0, {0, 0, 8, 8}, {24, 0, 8, 8}, 66, 1};
        const CopyTexture copied_layer{recovery_array, kWindow, 1, 0, {0, 0, 8, 8}, {32, 0, 8, 8}, 67, 1};
        const CopyTexture storage_layer{recovery_array, kWindow, 1, 0, {0, 0, 8, 8}, {40, 0, 8, 8}, 68, 1};
        const CopyTexture large_layer_fit{large_recovery_array, kWindow, 0, 0, {0, 0, 8, 8}, {48, 0, 8, 8}};
        const CopyTexture large_layer_missing{large_recovery_array, kWindow, 0, 0, {0, 0, 8, 8}, {56, 0, 8, 8}, 1, 1};
        const ClearTexture busy_layer_clear{recovery_array, 1, 65, 1, {0, 0, 8, 8}, 0, {one_bits, 0, one_bits, one_bits}};
        run({ClearTexture{recovery_array, 1, 63, 1, {0, 0, 8, 8}, 0, {0, one_bits, 0, one_bits}},
             ClearTexture{recovery_array, 1, 64, 1, {0, 0, 8, 8}, 0, {one_bits, 0, 0, one_bits}},
             busy_layer_clear, ClearTexture{recovery_array, 1, 66, 3, {0, 0, 8, 8}, 0, {0, 0, one_bits, one_bits}},
             saved_layer});
        for (int frame = 0; frame < 29; ++frame) present(kWindow);
        run({busy_layer_clear});
        const auto array_fence_status = std::exchange(vkGetFenceStatus, hold_recovery_fence);
        present(kWindow);
        pump();
        SetRenderTargets rewrite_array_layer{{recovery_array}, 0, {}};
        rewrite_array_layer.views[0] = {1, 64, 0};
        create_program(kFill, fill);
        TextureView storage_slice;
        storage_slice.base_level = 1;
        storage_slice.base_layer = 68;
        register_texture(9, 0, recovery_array, storage_slice);
        run({rewrite_array_layer, SetScissor{whole()}, ClearColor{0, {1, 1, 0, 1}, 0xF},
             CopyTexture{recovery_array, recovery_array, 1, 1, {0, 0, 8, 8}, {0, 0, 8, 8}, 63, 1, 67, 1},
             BindProgram{kFill}, SetTexturePool{9}, BindImage{nx::gpu::Stage::compute, 0, 0},
             BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(tint), sizeof tint}, Dispatch{1, 1, 1}});
        pump();
        vkGetFenceStatus = array_fence_status;
        finish();

        // The pair of 3 MiB layers exceeds the 4 MiB texture budget. Keep
        // the first one, and use the last read to give it this checkpoint.
        auto large_array_desc = target_desc(kRgba8, 1024, 768, false);
        large_array_desc.dim = Dim::D2Array;
        large_array_desc.depth = 2;
        create_texture(large_recovery_array, large_array_desc);
        run({ClearTexture{large_recovery_array, 0, 0, 2, {0, 0, 1024, 768}, 0, {one_bits, one_bits, 0, one_bits}}});
        for (int frame = 0; frame < 29; ++frame) present(kWindow);
        run({large_layer_fit});
        present(kWindow);
        finish();
        present(kWindow);
        const bool array_was_throwing = qilin::host::throw_lost(true);
        qilin::host::lose_next_submit(VK_ERROR_DEVICE_LOST);
        bool array_lost = false;
        try {
            pump();
        } catch (const qilin::host::DeviceLost& error) {
            array_lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(array_was_throwing);
        expect(array_lost, "partial array snapshots: the device was lost");
        detach(true);
        display.renew_device();
        attach(display);
        run({saved_layer, rewritten_layer, busy_layer, untouched_layer, copied_layer, storage_layer,
             large_layer_fit, large_layer_missing});
        present(kWindow);
        finish();
        const auto array_recovery = display.read_back();
        expect(is(array_recovery, 3, 3, 0, 255, 0) && is(array_recovery, 27, 3, 0, 0, 255),
               "quiet array layers on both sides of a write recover independently");
        expect(is(array_recovery, 11, 3, 0, 0, 0), "a later attachment write invalidates only its array layer");
        expect(is(array_recovery, 19, 3, 0, 0, 0), "the layer written on the capture frame is initialized instead");
        expect(is(array_recovery, 35, 3, 0, 0, 0), "a pending copy snapshot rejects an overwritten destination layer");
        expect(is(array_recovery, 43, 3, 0, 0, 0), "a storage image view invalidates only its writable layer");
        expect(is(array_recovery, 51, 3, 255, 255, 0) && is(array_recovery, 59, 3, 0, 0, 0),
               "the recovery budget admits the array layers that fit");
        destroy_texture(large_recovery_array);
        destroy_program(kFill);
        destroy_texture(recovery_array);
        destroy_texture(kWindow);
        finish();
    }
    detach();

    // Binding a texture as a target with every colour channel masked cannot overwrite it.
    // A guest-written texture remains uploadable, and the pass owes no readback.
    attach(display);
    {
        constexpr TextureId read_only_target = 0xA865, kWrittenInPass = 0xA868;
        std::array<uint8_t, 8 * 8 * 4> guest_color{};
        for (size_t i = 0; i < guest_color.size(); i += 4) guest_color[i + 1] = guest_color[i + 3] = 255;
        TextureDesc cpu_target = target_desc(kRgba8, 8, 8, false);
        cpu_target.render_target = false;
        cpu_target.cpu_visible = true;
        cpu_target.memory = guest_color.data();
        cpu_target.storage_size = guest_color.size();
        cpu_target.stride = 32;
        create_texture(read_only_target, cpu_target);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_program(kFlat, flat);
        const uint32_t copies_before = recovery_copies;
        copy_image_to_buffer = std::exchange(vkCmdCopyImageToBuffer, count_recovery_copy);
        run(with_setup({SetRenderTargets{{read_only_target}, 0, {}}, SetChannelMasks{0}, Draw{7, 24, 4, 0, 1},
                        SetChannelMasks{0xFFFFFFFF}}));
        pump();
        for (size_t i = 0; i < guest_color.size(); i += 4) {
            guest_color[i + 1] = 0;
            guest_color[i + 2] = 255;
        }
        finish();
        vkCmdCopyImageToBuffer = copy_image_to_buffer;
        expect(recovery_copies == copies_before && guest_color[2] == 255, "masked-off attachments don't schedule a guest readback");
        for (size_t i = 0; i < guest_color.size(); i += 4) {
            guest_color[i + 1] = 0;
            guest_color[i + 2] = 255;
        }
        texture_written(read_only_target);
        run({CopyTexture{read_only_target, kWindow, 0, 0, recovery_corner, recovery_corner}});
        present(kWindow);
        finish();
        expect(is(display.read_back(), 3, 3, 0, 0, 255), "guest writes still upload after a masked-off attachment draw");
        // Written by the game while a pass on it is open that has drawn nothing into it: under what the pass draws next.
        create_texture(kWrittenInPass, cpu_target);
        run({SetRenderTargets{{kWrittenInPass}, 0, {}}, SetScissor{whole()}, SetChannelMasks{0}, Draw{7, 24, 4, 0, 1},
             SetChannelMasks{0xFFFFFFFF}});
        texture_written(kWrittenInPass);
        run({SetScissor{{0, 0, 4, 8}}, ClearColor{0, {1, 0, 0, 1}, 0xF}, SetScissor{whole()},
             CopyTexture{kWrittenInPass, kWindow, 0, 0, {0, 0, 8, 8}, {0, 0, 8, 8}}});
        present(kWindow);
        finish();
        {
            const auto img = display.read_back();
            expect(is(img, 1, 3, 255, 0, 0) && is(img, 6, 3, 0, 0, 255),
                   "guest texels written during an open pass go under what it draws");
        }
        destroy_texture(kWrittenInPass);
        destroy_texture(read_only_target);
        destroy_texture(kWindow);
        destroy_program(kFlat);
        finish();
    }
    detach();

    // Sampling another mip from two attachments still needs two legal image layouts.
    // After a feedback copy, only real writes should dirty the cached mip levels.
    attach(display);
    {
        constexpr TextureId first_mips = 0xA866, second_mips = 0xA867;
        constexpr ProgramId both_mips = 0xA866;
        auto mip_desc = target_desc(kRgba8, 16, 16, false);
        mip_desc.levels = 3;
        create_texture(first_mips, mip_desc);
        create_texture(second_mips, mip_desc);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_program(kTextured, textured);
        static const nx::gpu::TextureBinding both_bindings[] = {
            {2, 256, nx::gpu::kSampler2D, 0, 2, 8, 1, 0},
            {2, 257, nx::gpu::kSampler2D, 0, 2, 10, 1, 0},
        };
        static const nx::gpu::ShaderInfo both_fs = [] {
            auto i = info(nx::gpu::Stage::fragment, kTwoMipsFrag);
            i.textures = both_bindings;
            i.fragment_output_map = 0xF;
            return i;
        }();
        const ShaderStage both_stages[] = {{&flat_vs, nullptr}, {&both_fs, nullptr}};
        create_program(both_mips, both_stages);

        SamplerDesc lod_one;
        lod_one.min_filter = 2;
        lod_one.min_lod = lod_one.max_lod = 1;
        register_sampler(3, 1, lod_one);
        register_sampler(3, 2, SamplerDesc{});
        register_texture(3, 1, first_mips, {});
        register_texture(3, 2, second_mips, {});
        run({ClearTexture{first_mips, 1, 0, 1, {0, 0, 8, 8}, 0, {one_bits, 0, 0, 0}},
             ClearTexture{second_mips, 1, 0, 1, {0, 0, 8, 8}, 0, {0, one_bits, 0, one_bits}}});
        finish();

        copy_image = std::exchange(vkCmdCopyImage, count_feedback_copies);
        feedback_copy_calls = feedback_copy_levels = 0;
        const uint32_t split_before = driver.split_mip_transitions;
        const uint32_t mixed_before = driver.mixed_mip_batches, overlap_before = driver.overlapping_mip_batches;
        watch_driver(true);
        const auto fixed_feedback = with_setup({
                        SetRenderTargets{{first_mips, second_mips, kWindow}, 0, {}}, SetViewport{0, 0, 16, 16},
                        BindProgram{both_mips}, SetTexturePool{3}, SetSamplerPool{3},
                        BindTexture{nx::gpu::Stage::fragment, 0, 1 | 1u << 20},
                        BindTexture{nx::gpu::Stage::fragment, 1, 2 | 1u << 20},
                        Draw{7, 24, 4, 0, 1}});
        run(fixed_feedback);
        finish();
        watch_driver(false);
        expect(driver.split_mip_transitions - split_before == 4,
               "both feedback images transition their attachment mip in and out of the pass");
        expect(driver.mixed_mip_batches > mixed_before && driver.overlapping_mip_batches == overlap_before,
               "a whole-image barrier shares a batch with disjoint mip transitions");
        expect(feedback_copy_calls == 0, "two disjoint feedback mips can be sampled without any image copy");

        watch_driver(true);
        const uint32_t fixed_before = driver.split_mip_transitions;
        SamplerDesc fractional = lod_one;
        fractional.min_lod = fractional.max_lod = 1.5f;
        register_sampler(3, 1, fractional);
        run(fixed_feedback);
        finish();
        expect(driver.split_mip_transitions == fixed_before && feedback_copy_calls > 0,
               "replacing the sampler with a fractional LOD uses a copy");
        register_sampler(3, 1, lod_one);
        feedback_copy_calls = 0;
        run(fixed_feedback);
        finish();
        watch_driver(false);
        // The preceding draw left both targets in attachment layout, so only the split's return transitions count.
        expect(driver.split_mip_transitions == fixed_before + 2 && feedback_copy_calls == 0,
               "restoring an integer LOD restores both split mip views");

        const auto masked_feedback = with_setup({
            SetRenderTargets{{first_mips}, 0, {}}, SetViewport{0, 0, 16, 16}, BindProgram{kTextured},
            SetTexturePool{3}, SetSamplerPool{3}, BindTexture{nx::gpu::Stage::fragment, 0, 1 | 2u << 20},
            SetChannelMasks{0}, Draw{7, 24, 4, 0, 1}, SetChannelMasks{0xFFFFFFFF},
        });
        run(masked_feedback);
        finish();
        feedback_copy_calls = feedback_copy_levels = 0;
        const uint32_t rebarriers_before = driver.shader_read_rebarriers;
        watch_driver(true);
        run(masked_feedback);
        finish();
        watch_driver(false);
        expect(feedback_copy_calls == 0, "a masked-off feedback draw reuses the existing copy");
        expect(driver.shader_read_rebarriers == rebarriers_before, "an unchanged feedback image stays readable without another barrier");

        run({ClearTexture{first_mips, 2, 0, 1, {0, 0, 4, 4}, 0, {0, 0, one_bits, one_bits}}});
        run(masked_feedback);
        finish();
        expect(feedback_copy_calls == 1 && feedback_copy_levels == 4, "clearing one mip updates only that mip in the feedback copy");

        create_program(kFlat, flat);
        SetRenderTargets lower_level{{first_mips}, 0, {}};
        lower_level.views[0].level = 1;
        feedback_copy_calls = feedback_copy_levels = 0;
        run(with_setup({lower_level, SetViewport{0, 0, 8, 8}, Draw{7, 24, 4, 0, 1}}));
        run(masked_feedback);
        finish();
        expect(feedback_copy_calls == 1 && feedback_copy_levels == 2, "drawing into a lower mip updates only that mip");

        run({CopyTexture{first_mips, first_mips, 0, 2, {0, 0, 4, 4}, {0, 0, 4, 4}}});
        finish();
        feedback_copy_calls = feedback_copy_levels = 0;
        run(masked_feedback);
        finish();
        expect(feedback_copy_calls == 1 && feedback_copy_levels == 4, "a same-image copy dirties its destination mip only");
        vkCmdCopyImage = copy_image;

        run({CopyTexture{first_mips, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}}});
        present(kWindow);
        finish();
        expect(is(display.read_back(), 4, 4, 255, 255, 0), "the two independently sampled mip colours reach the draw");

        copy_image = std::exchange(vkCmdCopyImage, count_feedback_copies);
        feedback_copy_calls = feedback_copy_levels = feedback_copy_regions = 0;
        run({ClearTexture{first_mips, 0, 0, 1, {0, 0, 16, 16}, 0, {one_bits, 0, one_bits, one_bits}},
             ClearTexture{first_mips, 2, 0, 1, {0, 0, 4, 4}, 0, {0, one_bits, one_bits, one_bits}}});
        run(masked_feedback);
        finish();
        vkCmdCopyImage = copy_image;
        expect(feedback_copy_calls == 1 && feedback_copy_regions == 2 && feedback_copy_levels == 0b101,
               "a feedback copy visits both dirty mips and skips the clean mip between them");

        SetRenderTargets duplicate_mips{{first_mips, first_mips}, 0, {}};
        duplicate_mips.views[1].level = 2;
        const uint32_t duplicate_split_before = driver.split_mip_transitions;
        copy_image = std::exchange(vkCmdCopyImage, count_feedback_copies);
        feedback_copy_calls = 0;
        watch_driver(true);
        run(with_setup({
            ClearTexture{first_mips, 1, 0, 1, {0, 0, 8, 8}, 0, {0, one_bits, 0, one_bits}},
            duplicate_mips, SetViewport{0, 0, 4, 4}, BindProgram{both_mips}, SetTexturePool{3}, SetSamplerPool{3},
            BindTexture{nx::gpu::Stage::fragment, 0, 1 | 1u << 20},
            BindTexture{nx::gpu::Stage::fragment, 1, 1 | 1u << 20}, Draw{7, 24, 4, 0, 1},
        }));
        finish();
        watch_driver(false);
        vkCmdCopyImage = copy_image;
        expect(feedback_copy_calls == 1 && driver.split_mip_transitions == duplicate_split_before,
               "both sampler bindings share one feedback copy of the aliased attachments");

        auto clipped_feedback = fixed_feedback;
        clipped_feedback.insert(clipped_feedback.end() - 1, SetScissor{{32, 32, 1, 1}});
        const uint32_t clipped_passes = driver.passes, clipped_transitions = driver.split_mip_transitions;
        const uint32_t opposing_before = driver.opposing_mip_batches;
        watch_driver(true);
        run(clipped_feedback);
        finish();
        watch_driver(false);
        expect(driver.passes == clipped_passes && driver.split_mip_transitions > clipped_transitions,
               "a clipped feedback draw queues mip transitions without starting dynamic rendering");
        expect(driver.opposing_mip_batches == opposing_before,
               "closing the clipped pass queues inverse transitions in a separate batch");

        SamplerDesc lod_two = lod_one;
        lod_two.min_lod = lod_two.max_lod = 2;
        register_sampler(3, 3, lod_two);
        SetRenderTargets clipped_lower{{first_mips}, 0, {}};
        clipped_lower.views[0].level = 1;
        const uint32_t disjoint_before = driver.disjoint_mip_batches;
        const uint32_t overlap_before_copy = driver.overlapping_mip_batches;
        watch_driver(true);
        run(with_setup({
            SetRenderTargets{{first_mips}, 0, {}}, SetViewport{0, 0, 16, 16}, SetScissor{{32, 32, 1, 1}},
            BindProgram{both_mips}, SetTexturePool{3}, SetSamplerPool{3},
            BindTexture{nx::gpu::Stage::fragment, 0, 1 | 3u << 20},
            BindTexture{nx::gpu::Stage::fragment, 1, 1 | 3u << 20},
            Draw{7, 24, 4, 0, 1}, clipped_lower, Draw{7, 24, 4, 0, 1},
            CopyTexture{first_mips, kWindow, 0, 0, {0, 0, 16, 16}, {0, 0, 16, 16}},
        }));
        finish();
        watch_driver(false);
        expect(driver.disjoint_mip_batches > disjoint_before && driver.opposing_mip_batches == opposing_before,
               "consecutive clipped draws batch disjoint mip transitions of the same texture");
        expect(driver.overlapping_mip_batches == overlap_before_copy,
               "a subsequent transfer waits for the same texture's partial transitions");

        // Recreate both identities so their only reads before device loss are the two
        // feedback paths in this pass. The unmasked pass above also copied to the window.
        for (TextureId mip_target : {first_mips, second_mips}) {
            destroy_texture(mip_target);
            create_texture(mip_target, mip_desc);
        }
        run({ClearTexture{first_mips, 1, 0, 1, {0, 0, 8, 8}, 0, {0, one_bits, 0, one_bits}},
             ClearTexture{second_mips, 0, 0, 1, {0, 0, 16, 16}, 0, {0, 0, one_bits, one_bits}}});
        run(with_setup({SetRenderTargets{{first_mips, second_mips}, 0, {}}, SetViewport{0, 0, 16, 16},
                        BindProgram{both_mips}, SetTexturePool{3}, SetSamplerPool{3}, SetChannelMasks{0},
                        BindTexture{nx::gpu::Stage::fragment, 0, 1 | 1u << 20},
                        BindTexture{nx::gpu::Stage::fragment, 1, 2 | 2u << 20},
                        Draw{7, 24, 4, 0, 1}, SetChannelMasks{0xFFFFFFFF}}));
        for (int frame = 0; frame < 61; ++frame) present(kWindow);
        finish();
        present(kWindow);
        const bool feedback_was_throwing = qilin::host::throw_lost(true);
        qilin::host::lose_next_submit(VK_ERROR_DEVICE_LOST);
        bool feedback_lost = false;
        try {
            pump();
        } catch (const qilin::host::DeviceLost& error) {
            feedback_lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(feedback_was_throwing);
        expect(feedback_lost, "feedback-only sampled targets: the device was lost");
        detach(true);
        display.renew_device();
        attach(display);
        run({CopyTexture{first_mips, kWindow, 1, 0, {0, 0, 8, 8}, {0, 0, 8, 8}},
             CopyTexture{second_mips, kWindow, 0, 0, {0, 0, 8, 8}, {8, 0, 8, 8}}});
        present(kWindow);
        finish();
        const auto feedback_restored = display.read_back();
        expect(is(feedback_restored, 3, 3, 0, 255, 0), "a target read through a split mip qualifies for recovery");
        expect(is(feedback_restored, 11, 3, 0, 0, 255), "a target read through a feedback copy qualifies for recovery");
        for (TextureId mip_target : {first_mips, second_mips, kWindow}) destroy_texture(mip_target);
        destroy_program(both_mips);
        destroy_program(kTextured);
        destroy_program(kFlat);
        finish();
    }
    detach();

    // Storage descriptors may be read-only. Guest writes after the reads have been recorded
    // must survive, since the dispatch only writes its output SSBO.
    attach(display);
    {
        constexpr TextureId read_image = 0xA854, read_texels = 0xA855;
        constexpr ProgramId load_images = 0xA854;
        std::array<uint8_t, 8 * 8 * 4> image_memory{};
        std::array<uint8_t, 4> buffer_memory{255, 0, 0, 255};
        auto image_desc = target_desc(kRgba8, 8, 8, false);
        image_desc.memory = image_memory.data();
        image_desc.storage_size = image_memory.size();
        image_desc.stride = 32;
        image_desc.cpu_visible = true;
        TextureDesc buffer_desc;
        buffer_desc.nvn_format = kRgba8;
        buffer_desc.dim = Dim::Buffer;
        buffer_desc.width = 1;
        buffer_desc.memory = buffer_memory.data();
        buffer_desc.storage_size = buffer_memory.size();
        create_texture(read_image, image_desc);
        create_texture(read_texels, buffer_desc);
        register_texture(7, 6, read_image, {});
        register_texture(7, 7, read_texels, {});
        run({SetRenderTargets{{read_image}, 0}, SetScissor{whole()}, ClearColor{0, {0, 1, 0, 1}, 0xF}});
        finish();

        static const nx::gpu::TextureBinding read_bindings[] = {
            {3, 0, nx::gpu::kSampler2D, 0, 2, 8, 1, 0},
            {3, 32, nx::gpu::kSamplerBuffer, 0, 2, 10, 1, 0},
        };
        static const nx::gpu::ShaderInfo load_cs = [] {
            auto i = info(nx::gpu::Stage::compute, kLoadImagesComp);
            i.local_size = {1, 1, 1};
            i.images = read_bindings;
            i.storage_buffers = kWritten;
            return i;
        }();
        const ShaderStage load_stages[] = {{&load_cs, nullptr}};
        create_program(load_images, load_stages);
        alignas(16) std::array<float, 8> result{};
        run({SetRenderTargets{{}, 0}, BindProgram{load_images}, SetTexturePool{7},
             BindImage{nx::gpu::Stage::compute, 0, 6}, BindImage{nx::gpu::Stage::compute, 1, 7},
             BindStorageBuffer{nx::gpu::Stage::compute, 0, reinterpret_cast<uint8_t*>(result.data()), sizeof result},
             Dispatch{1, 1, 1}});
        pump();
        image_memory.fill(0x6b);
        buffer_memory.fill(0x6b);
        finish();
        expect(result == std::array<float, 8>{0, 1, 0, 1, 1, 0, 0, 1}, "read-only storage descriptors return both texels");
        expect(std::ranges::all_of(image_memory, [](uint8_t b) { return b == 0x6b; }), "read-only storage image leaves guest memory alone");
        expect(std::ranges::all_of(buffer_memory, [](uint8_t b) { return b == 0x6b; }), "read-only storage texel buffer leaves guest memory alone");
        // Alternate shader usage on the same pool entry after the image opens for storage.
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_program(kTextured, textured);
        register_sampler(7, 1, {});
        const auto sample = with_setup({
            BindProgram{kTextured}, SetTexturePool{7}, SetSamplerPool{7},
            BindTexture{nx::gpu::Stage::fragment, 0, 6 | 1u << 20}, Draw{7, 12, 4, 0, 1},
        });
        result = {};
        run(sample);
        run({SetRenderTargets{{read_image}, 0}, BindProgram{load_images}, Dispatch{1, 1, 1}});
        run(sample);
        present(kWindow);
        pump();
        finish();
        expect(result[0] == 0 && result[1] == 1 && result[2] == 0 && result[3] == 1,
               "compute reads the image with a graphics render target binding still set");
        expect(is(display.read_back(), 5, 5, 0, 255, 0), "sampled and storage views of one pool entry both keep the image contents");
        destroy_program(kTextured);
        destroy_texture(kWindow);
        destroy_program(load_images);
        destroy_texture(read_image);
        destroy_texture(read_texels);
        finish();
    }
    detach();

    // An inline update also reaches vertex data whose binding stays the same.
    attach(display);
    {
        Vertices red, green;
        red.quad(-1, -1, 1, 1, 0, 1, 0, 0, 1);
        green.quad(-1, -1, 1, 1, 0, 0, 1, 0, 1);
        const float vertex_tint[]{1, 1, 1, 1}, dim_vertex_tint[]{1, 0.5f, 1, 1};
        const float unused_tint[]{0, 1, 1, 1};
        const std::vector<uint8_t> update(green.bytes(), green.bytes() + green.size());
        create_program(kFlat, flat);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        run(with_setup({
            BindVertexBuffer{0, red.bytes(), red.size()},
            BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(vertex_tint), sizeof vertex_tint},
            SetScissor{{0, 0, kW / 4, kH}}, Draw{7, 0, 4, 0, 1},
            BindUniformBuffer{nx::gpu::Stage::fragment, 1, reinterpret_cast<const uint8_t*>(unused_tint), sizeof unused_tint},
            SetScissor{{int32_t(kW / 4), 0, kW / 4, kH}}, Draw{7, 0, 4, 0, 1},
            SetViewport{0, 0, float(kW), float(kH - 1)}, Draw{7, 0, 4, 0, 1},
            UpdateUniformBuffer{reinterpret_cast<uint8_t*>(red.data.data()), update},
            SetScissor{{int32_t(kW / 2), 0, kW / 2, kH}}, Draw{7, 0, 4, 0, 1},
            BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(dim_vertex_tint), sizeof dim_vertex_tint},
            SetScissor{{int32_t(3 * kW / 4), 0, kW / 4, kH}}, Draw{7, 0, 4, 0, 1},
        }));
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, kW / 2 + 5, 5, 0, 255, 0),
               "draw: a vertex update replaces the input slice without a new bind");
        expect(is(img, kW / 4 + 5, 5, 255, 0, 0), "draw: an unused uniform bind and a viewport change preserve the active tint");
        expect(is(img, kW - 5, 5, 0, 128, 0), "draw: a fast uniform bind refreshes the descriptor set");
        destroy_program(kFlat);
        destroy_texture(kWindow);
        finish();
    }
    detach();

    // The same uniform binding can name shader constants or one of the generated banks.
    attach(display);
    {
        static const nx::gpu::UniformBuffer sources[] = {{0, 22, 1, 0}, {0, 22, 0, 0}, {0, 22, 2, 0}};
        static const nx::gpu::TextureBinding mixed_set[] = {{0, 23, nx::gpu::kSampler2D, 0, 2, 8, 1, 0}};
        static const auto shaders = [] {
            std::array<nx::gpu::ShaderInfo, 3> result;
            for (size_t k = 0; k < result.size(); ++k) {
                result[k] = info(nx::gpu::Stage::fragment, kFlatFrag);
                result[k].uniform_buffers = std::span(&sources[k], 1);
                result[k].constant_size = k == 0 ? 16 : 0;
                if (k != 0) result[k].textures = mixed_set;  // expose the generated bank's static descriptor range
            }
            return result;
        }();
        float constant[]{1, 0, 0, 1};
        const float green[]{0, 1, 0, 1};
        auto* const bytes = reinterpret_cast<uint8_t*>(constant);
        const auto* const green_bytes = reinterpret_cast<const uint8_t*>(green);
        Vertices bank_quad;
        bank_quad.quad(-1, -1, 1, 1, 0, 1, 1, 1, 1);
        for (size_t k = 0; k < shaders.size(); ++k) {
            const ShaderStage stages[] = {{&flat_vs, nullptr}, {&shaders[k], k == 0 ? bytes : nullptr}};
            create_program(kFlat + k, stages);
        }
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        static_tint_range = 0;
        update_descriptors = std::exchange(vkUpdateDescriptorSets, count_descriptor_update);
        const Draw quad{7, 0, 4, 0, 1};
        run(with_setup({
            BindVertexBuffer{0, bank_quad.bytes(), bank_quad.size()},
            ClearColor{0, {0, 0, 1, 1}, 0xF},
            SetScissor{{0, 0, kW / 2, kH}}, quad,
            SetViewport{0, 0, float(kW), float(kH - 1)}, quad,
            UpdateUniformBuffer{bytes, std::vector<uint8_t>(green_bytes, green_bytes + sizeof green)},
            SetScissor{{int32_t(kW / 2), 0, kW / 2, kH}}, quad,
            BindProgram{kFlat + 1}, SetScissor{{8, 8, 8, 8}}, quad,
            BindProgram{kFlat + 2}, SetScissor{{24, 8, 8, 8}}, quad,
        }));
        present(kWindow);
        pump();
        finish();
        const auto img = display.read_back();
        expect(is(img, 4, 4, 255, 0, 0) && is(img, kW / 2 + 4, 4, 0, 255, 0),
               "shader constants: reusing a copy still sees an inline update on the next draw");
        expect(is(img, 10, 10, 0, 0, 0) && is(img, 26, 10, 0, 0, 0), "generated uniform banks keep their zero prefixes");
        vkUpdateDescriptorSets = update_descriptors;
        expect(static_tint_range == 16, "generated uniform bank: the descriptor covers only the first vector the shader reads");
        for (size_t k = 0; k < shaders.size(); ++k) destroy_program(kFlat + k);
        destroy_texture(kWindow);
        finish();
    }
    detach();

    // A direct indexed draw can reuse its slice, then must see an inline rewrite
    // at the same address. The earlier draw keeps its original indices.
    attach(display);
    {
        Vertices mesh;
        mesh.quad(-1, -1, 0, 1, 0, 1, 0, 0, 1);
        mesh.quad(0, -1, 1, 1, 0, 0, 1, 0, 1);
        uint16_t mesh_indices[]{0, 1, 2, 0, 2, 3};
        const uint16_t right_indices[]{4, 5, 6, 4, 6, 7};
        const auto* right_bytes = reinterpret_cast<const uint8_t*>(right_indices);
        const std::vector<uint8_t> rewritten(right_bytes, right_bytes + sizeof right_indices);
        auto* mesh_bytes = reinterpret_cast<uint8_t*>(mesh_indices);
        const DrawIndexed draw_mesh{4, 1, sizeof mesh_indices, mesh_bytes, 0, 6, 0, 1};
        const float mesh_tint[]{1, 1, 1, 1};
        create_program(kFlat, flat);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        test_u16_index_binds.clear();
        bind_test_index_buffer = vkCmdBindIndexBuffer;
        vkCmdBindIndexBuffer = capture_u16_index_binds;
        run(with_setup({
            BindVertexBuffer{0, mesh.bytes(), mesh.size()},
            BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(mesh_tint), sizeof mesh_tint},
            draw_mesh, draw_mesh,
            UpdateUniformBuffer{mesh_bytes, rewritten}, draw_mesh,
        }));
        present(kWindow);
        pump();
        finish();
        vkCmdBindIndexBuffer = bind_test_index_buffer;
        expect(test_u16_index_binds.size() == 2 && test_u16_index_binds[0] != test_u16_index_binds[1],
               "draw: adjacent direct draws share an index bind until the guest indices change");
        const auto img = display.read_back();
        expect(is(img, 5, 5, 255, 0, 0) && is(img, kW - 5, 5, 0, 255, 0),
               "draw: rewriting a direct index stream keeps the first draw and moves the last one");
        destroy_program(kFlat);
        destroy_texture(kWindow);
        finish();
    }
    detach();

    // Select absent pools, then register them without rebinding. Grow those pools and
    // add other pools before using the same draw state again.
    attach(display);
    {
        constexpr uint64_t texture_pool = 41, sampler_pool = 42;
        constexpr Draw quad{7, 12, 4, 0, 1};
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_texture(kQuadrants, qd);
        create_program(kTextured, textured);
        run(with_setup({
            BindProgram{kTextured}, SetTexturePool{texture_pool}, SetSamplerPool{sampler_pool},
            BindTexture{nx::gpu::Stage::fragment, 0, 5 | 3u << 20}, quad, quad, quad,
        }));
        finish();

        SamplerDesc linear;
        linear.min_filter = linear.mag_filter = 1;
        linear.wrap_s = linear.wrap_t = 7;
        register_texture(texture_pool, 5, kQuadrants, view);
        register_sampler(sampler_pool, 3, linear);
        register_texture(texture_pool, 127, kQuadrants, view);
        register_sampler(sampler_pool, 127, linear);
        for (uint64_t other = 64; other < 96; ++other) {
            register_texture(other, 5, kQuadrants, view);
            register_sampler(other, 3, {});
        }

        run({quad, quad, quad});
        present(kWindow);
        pump();
        finish();
        const Pixel blend = at(display.read_back(), 31, 5);
        expect(blend.r > 85 && blend.r < 170 && blend.g > 85 && blend.g < 170 && blend.b == 0,
               "registered texture and sampler pools are visible without rebinding");

        run({SetSamplerPool{64}, quad, quad, quad});
        present(kWindow);
        pump();
        finish();
        expect(is(display.read_back(), 31, 5, 255, 0, 0), "switching pools uses the newly selected nearest sampler");
        register_sampler(64, 3, linear);
        run({quad, quad, quad});
        present(kWindow);
        pump();
        finish();
        const Pixel adjusted = at(display.read_back(), 31, 5);
        expect(adjusted.r > 85 && adjusted.r < 170 && adjusted.g > 85 && adjusted.g < 170 && adjusted.b == 0,
               "replacing a sampler refreshes cached bindings without a rebind");
        TextureView blue_view = view;
        std::swap(blue_view.swizzle[0], blue_view.swizzle[2]);
        register_texture(texture_pool, 511, kQuadrants, view);
        register_texture(texture_pool, 5, kQuadrants, blue_view);
        run({quad});
        present(kWindow);
        pump();
        finish();
        expect(is(display.read_back(), 5, 5, 0, 0, 255), "growing the texture pool and replacing a view refreshes cached bindings");
        if (display.gpu().max_anisotropy > 1) {
            const auto initial_anisotropic = driver.anisotropic_samplers;
            watch_driver(true);
            SamplerDesc mip = linear;
            mip.min_filter = 5;
            set_anisotropy(1);
            register_sampler(64, 3, mip);
            run({quad, quad, quad});
            finish();
            expect(driver.anisotropic_samplers == initial_anisotropic, "the sampler keeps its own anisotropy with override off");
            set_anisotropy(8);
            run({quad, quad, quad});
            finish();
            expect(driver.anisotropic_samplers == initial_anisotropic + 1, "the live override updates a mipmapped sampler without rebinding");
            register_sampler(64, 3, {});
            run({quad, quad, quad});
            present(kWindow);
            pump();
            finish();
            expect(driver.anisotropic_samplers == initial_anisotropic + 1 && is(display.read_back(), 31, 5, 0, 0, 255),
                   "a nearest sampler replaces the anisotropic sampler while the override stays on");
            watch_driver(false);
            set_anisotropy(16);
        }
        destroy_program(kTextured);
        destroy_texture(kQuadrants);
        destroy_texture(kWindow);
        finish();
    }
    detach();

    // A pass learns to transition a previously drawn target ahead of sampling it.
    // Reusing the guest ID for a new texture must not move the new image early.
    attach(display);
    {
        constexpr TextureId hinted = 0xA877;
        const auto desc = target_desc(kRgba8, kW, kH, false);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_texture(hinted, desc);
        create_program(kFlat, flat);
        create_program(kTextured, textured);
        register_texture(59, 5, hinted, {});
        register_sampler(59, 3, {});
        const auto write_hinted = with_setup({SetRenderTargets{{hinted}, 0, {}}, Draw{7, 12, 4}});
        const auto write_window = with_setup({Draw{7, 12, 4}});
        const std::vector<Command> sample_hinted{
            BindProgram{kTextured}, SetTexturePool{59}, SetSamplerPool{59},
            BindTexture{nx::gpu::Stage::fragment, 0, 5 | 3u << 20}, Draw{7, 12, 4},
        };
        for (bool destroy_first : {false, true}) {
            run(write_hinted);
            run(write_window);
            run(sample_hinted);
            finish();
            run(write_hinted);
            finish();
            watch_driver(true);
            const auto prior = driver.attachment_reads;
            run(write_window);
            finish();
            expect(driver.attachment_reads > prior, "read-ahead: a pass transitions the previously sampled target");
            watch_driver(false);
            run(sample_hinted);
            finish();

            run(write_hinted);
            finish();
            if (destroy_first) destroy_texture(hinted);
            TextureDesc replacement = desc;
            replacement.width = destroy_first ? kW : kW / 2;
            create_texture(hinted, replacement);
            watch_driver(true);
            run(write_hinted);
            finish();
            expect(driver.last_render_extent.width == replacement.width,
                   "a recreated target uses its new extent after the old target was cached in the same slot");
            const auto replaced = driver.attachment_reads;
            run(write_window);
            finish();
            expect(driver.attachment_reads == replaced, "read-ahead: a new texture does not inherit its old lifetime's hint");
            watch_driver(false);
        }
        destroy_program(kFlat);
        destroy_program(kTextured);
        destroy_texture(kWindow);
        destroy_texture(hinted);
        finish();
    }
    detach();

    // Force the texture through the synchronous software fallback and sample the uploaded image.
    attach(display);
    {
        constexpr TextureId astc = 0xA876;
        detail::configure(display.gpu().physical, false, false);
        TextureDesc desc;
        desc.width = desc.height = 4;
        desc.stride = 16;
        desc.nvn_format = 0x79;  // ASTC 4x4
        desc.memory = kGreenAstcBlock.data();
        desc.storage_size = kGreenAstcBlock.size();
        create_texture(astc, desc);
        detail::texture_ahead().forget(astc);
        create_texture(kWindow, target_desc(kRgba8, kW, kH, true));
        create_program(kTextured, textured);
        register_texture(1, 5, astc, {});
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
        expect(is(display.read_back(), 5, 5, 0, 255, 0), "sample software-decoded ASTC from a Vulkan texture");
        destroy_program(kTextured);
        destroy_texture(astc);
        destroy_texture(kWindow);
        finish();
    }
    check_retired_detached_textures(display);
    detach();
    if (failures) {
        std::printf("render_test: %d failed\n", failures);
        return 1;
    }
    std::puts("render_test: all passed");
    return 0;
}
