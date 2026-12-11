// The renderer's pipelines (src/pipeline_store.hpp):
// 1. the files without a GPU: content hashes, the cache file and the journal round trip, and damaged ones are
//    caught (cut short, a flipped byte, another device, an older version);
// 2. the worker queue: many threads pushing at once, every job run once, `now` jobs before `later` ones, stop;
// 3. the store on a device of its own: whole pipelines, fast-linked ones and their optimized replacements draw the
//    same pixels (with VK_EXT_graphics_pipeline_library where the device has it), the dynamic state delta records
//    only what changed;
// 4. the renderer on a headless display: a scene of 64 pipelines drawn the same, pixel for pixel, without the disk
//    cache, with it written, with it read back, with the recorded states built ahead, with draws skipped while
//    their pipelines build (from the main thread and from a game thread), and from damaged files; with the time of
//    each first frame.
// Exit 77 (skipped) without a Vulkan 1.3 device for parts 3 and 4.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "dynamic_state.hpp"
#include "nx/render/pipelines.hpp"
#include "nx/render/render.hpp"
#include "own_device.hpp"
#include "pipeline_store.hpp"
#include "qilin/host/display.hpp"

namespace {

#include "test_spv.inc"

using namespace nx::render;
using namespace nx::render::detail;
using Clock = std::chrono::steady_clock;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("pipeline_test: FAILED %s\n", what);
        ++failures;
    }
}

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::span<const uint8_t> bytes_of(const std::string& s) {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

// ---- 1. the files -------------------------------------------------------------------------------------------------

void test_files() {
    // Hashes: the same content the same, any change different.
    const uint32_t a[] = {1, 2, 3, 4}, b[] = {1, 2, 3, 5};
    nx::gpu::ShaderInfo i1, i2, i3;
    i1.spirv = a, i2.spirv = a, i3.spirv = b;
    expect(stage_hash(i1) == stage_hash(i2), "hash: the same stage the same");
    expect(!(stage_hash(i1) == stage_hash(i3)), "hash: other SPIR-V another hash");
    i2.stage = nx::gpu::Stage::fragment;
    expect(!(stage_hash(i1) == stage_hash(i2)), "hash: another stage another hash");

    // The cache file.
    DeviceIds ids;
    ids.vendor = 0x10de, ids.device = 0x1b06, ids.driver_version = 7;
    ids.device_uuid[0] = 1, ids.driver_uuid[1] = 2, ids.cache_uuid[2] = 3;
    std::vector<uint8_t> data(5000);
    for (size_t k = 0; k < data.size(); ++k) data[k] = uint8_t(k * 7);
    const std::string file = encode_cache(ids, data);
    std::vector<uint8_t> back;
    expect(decode_cache(bytes_of(file), ids, back) == CacheRead::ok && back == data, "cache file: round trip");
    expect(decode_cache({}, ids, back) == CacheRead::missing, "cache file: none");
    expect(decode_cache(bytes_of(file).first(file.size() - 1), ids, back) == CacheRead::damaged && back.empty(),
           "cache file: cut short");
    expect(decode_cache(bytes_of(file).first(40), ids, back) == CacheRead::damaged, "cache file: header cut short");
    std::string flipped = file;
    flipped[flipped.size() / 2] ^= 0x10;
    expect(decode_cache(bytes_of(flipped), ids, back) == CacheRead::damaged, "cache file: a flipped byte");
    std::string magic = file;
    magic[0] = 'X';
    expect(decode_cache(bytes_of(magic), ids, back) == CacheRead::damaged, "cache file: not one");
    DeviceIds other = ids;
    other.driver_version = 8;
    expect(decode_cache(bytes_of(file), other, back) == CacheRead::other_device, "cache file: another driver");
    other = ids;
    other.device_uuid[15] = 9;
    expect(decode_cache(bytes_of(file), other, back) == CacheRead::other_device, "cache file: another device");
    std::string old = file;
    old[8] = 0;  // version
    expect(decode_cache(bytes_of(old), ids, back) == CacheRead::old_version, "cache file: another version");

    // The journal.
    std::string journal = encode_journal_header();
    std::vector<KeyRecord> records(5);
    for (size_t k = 0; k < records.size(); ++k) {
        records[k].stage_mask = 0x11;
        records[k].stages[0] = {k, 1}, records[k].stages[4] = {k, 2};
        records[k].key.program = k, records[k].key.samples = 1, records[k].key.color_formats[0] = 37;
        journal += encode_record(records[k]);
    }
    std::vector<KeyRecord> got;
    JournalRead j = decode_journal(bytes_of(journal), got);
    expect(j.header_ok && j.dropped == 0 && j.good == journal.size() && got.size() == 5, "journal: round trip");
    expect(got.size() == 5 && std::memcmp(&got[3], &records[3], sizeof(KeyRecord)) == 0, "journal: records intact");
    expect(program_hash(got[0]) == program_hash(records[0]) && !(program_hash(got[0]) == program_hash(got[1])),
           "journal: program hashes");
    const size_t record = (journal.size() - encode_journal_header().size()) / 5;
    got.clear();
    j = decode_journal(bytes_of(journal).first(journal.size() - 3), got);
    expect(j.header_ok && got.size() == 4 && j.dropped == 1, "journal: the last record cut short is dropped");
    std::string bad = journal;
    bad[encode_journal_header().size() + 2 * record + 40] ^= 1;
    got.clear();
    j = decode_journal(bytes_of(bad), got);
    expect(j.header_ok && got.size() == 2 && j.dropped == 3 && j.good == encode_journal_header().size() + 2 * record,
           "journal: kept up to a damaged record");
    bad = journal;
    bad[9] ^= 1;  // version
    got.clear();
    expect(!decode_journal(bytes_of(bad), got).header_ok && got.empty(), "journal: another version started again");
}

// ---- 2. the queue -------------------------------------------------------------------------------------------------

void test_queue() {
    {
        CompileQueue q(4);
        constexpr int kProducers = 8, kJobs = 5000;
        std::vector<std::atomic<int>> ran(kProducers * kJobs);
        std::vector<std::thread> producers;
        for (int p = 0; p < kProducers; ++p)
            producers.emplace_back([&, p] {
                for (int k = 0; k < kJobs; ++k)
                    q.push([&ran, i = p * kJobs + k] { ran[size_t(i)].fetch_add(1); },
                           k % 3 ? CompileQueue::Priority::later : CompileQueue::Priority::now);
            });
        for (auto& t : producers) t.join();
        q.wait_idle();
        bool once = true;
        for (auto& r : ran) once = once && r.load() == 1;
        expect(once, "queue: every job of 8 threads run exactly once");
        expect(q.done() == uint64_t(kProducers * kJobs) && q.queued() == 0, "queue: all done, none left");
    }
    {
        // One worker held by a job: `now` jobs queued after `later` ones still run first.
        CompileQueue q(1);
        std::atomic<bool> release{false};
        std::mutex m;
        std::vector<int> order;
        q.push([&] {
            while (!release) std::this_thread::yield();
        }, CompileQueue::Priority::now);
        for (int k = 0; k < 3; ++k)
            q.push([&, k] {
                std::lock_guard l(m);
                order.push_back(10 + k);
            }, CompileQueue::Priority::later);
        for (int k = 0; k < 3; ++k)
            q.push([&, k] {
                std::lock_guard l(m);
                order.push_back(k);
            }, CompileQueue::Priority::now);
        release = true;
        q.wait_idle();
        expect(order == std::vector<int>({0, 1, 2, 10, 11, 12}), "queue: now before later, each in order");
    }
    {
        // stop(): the running job finishes, the queued ones are dropped, later pushes refused.
        CompileQueue q(1);
        std::atomic<bool> started{false}, release{false};
        std::atomic<int> ran{0};
        q.push([&] {
            started = true;
            while (!release) std::this_thread::yield();
            ++ran;
        }, CompileQueue::Priority::now);
        for (int k = 0; k < 10; ++k) q.push([&] { ++ran; }, CompileQueue::Priority::later);
        while (!started) std::this_thread::yield();
        std::thread stopper([&] { q.stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        release = true;
        stopper.join();
        expect(ran == 1, "queue: stop lets the running job end and drops the rest");
        expect(!q.push([] {}, CompileQueue::Priority::now), "queue: no pushes after stop");
    }
}

// ---- 3. the store on its own device -------------------------------------------------------------------------------

constexpr uint32_t kW = 64, kH = 32;

const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};  // fragment c[3]

struct Offscreen {
    qilin::host::Gpu& gpu;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    qilin::host::Buffer readback, vertices, uniforms;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;

    explicit Offscreen(qilin::host::Gpu& device) : gpu(device) {
        auto ici = toad_test::make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {kW, kH, 1};
        ici.mipLevels = ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        qilin::host::check(vkCreateImage(gpu.device, &ici, nullptr, &image), "vkCreateImage");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(gpu.device, image, &req);
        auto mai = toad_test::make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        qilin::host::check(vkAllocateMemory(gpu.device, &mai, nullptr, &memory), "vkAllocateMemory");
        vkBindImageMemory(gpu.device, image, memory, 0);
        auto vci = toad_test::make<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = ici.format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        qilin::host::check(vkCreateImageView(gpu.device, &vci, nullptr, &view), "vkCreateImageView");
        readback = qilin::host::Buffer::host_visible(gpu, kW * kH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        vertices = qilin::host::Buffer::host_visible(gpu, 4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        uniforms = qilin::host::Buffer::host_visible(gpu, 0x1000, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        // Three quads as triangles: red on the left, green on the right, blue half transparent across the middle.
        std::vector<float> v;
        auto quad = [&](float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
            const float xs[6] = {x0, x1, x1, x0, x1, x0}, ys[6] = {y0, y0, y1, y0, y1, y1};
            for (int k = 0; k < 6; ++k) v.insert(v.end(), {xs[k], ys[k], 0.5f, 1, r, g, b, a});
        };
        quad(-1, -1, 0, 1, 1, 0, 0, 1);
        quad(0, -1, 1, 1, 0, 1, 0, 1);
        quad(-0.5f, -0.5f, 0.5f, 0.5f, 0, 0, 1, 0.5f);
        std::memcpy(vertices.mapped, v.data(), v.size() * 4);
        const float tint[4] = {1, 0.8f, 1, 1};
        std::memset(uniforms.mapped, 0, 0x1000);
        std::memcpy(static_cast<uint8_t*>(uniforms.mapped) + 0x800, tint, sizeof tint);
        auto pci = toad_test::make<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = gpu.family;
        vkCreateCommandPool(gpu.device, &pci, nullptr, &pool);
        auto cai = toad_test::make<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vkAllocateCommandBuffers(gpu.device, &cai, &cmd);
        auto fci = toad_test::make<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        vkCreateFence(gpu.device, &fci, nullptr, &fence);
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16};
        auto dpi = toad_test::make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        dpi.maxSets = 8;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &size;
        vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &dpool);
    }
    ~Offscreen() {
        vkDestroyDescriptorPool(gpu.device, dpool, nullptr);
        vkDestroyFence(gpu.device, fence, nullptr);
        vkDestroyCommandPool(gpu.device, pool, nullptr);
        readback.destroy(gpu), vertices.destroy(gpu), uniforms.destroy(gpu);
        vkDestroyImageView(gpu.device, view, nullptr);
        vkDestroyImage(gpu.device, image, nullptr);
        vkFreeMemory(gpu.device, memory, nullptr);
    }

    // The three quads with `pipeline` over grey; the pixels. `dyn`: the delta's record of commands (checked).
    std::vector<uint8_t> draw(const ProgramTemplate& t, VkPipeline pipeline, DynamicStates& dyn,
                              std::vector<uint32_t>& commands) {
        VkDescriptorSet set = VK_NULL_HANDLE;
        auto dai = toad_test::make<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        dai.descriptorPool = dpool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &t.set_layouts[0];
        qilin::host::check(vkAllocateDescriptorSets(gpu.device, &dai, &set), "vkAllocateDescriptorSets");
        const VkDescriptorBufferInfo support{uniforms.buffer, 0, 0x570}, tint{uniforms.buffer, 0x800, 16};
        VkWriteDescriptorSet w[2]{};
        for (int k = 0; k < 2; ++k) {
            w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[k].dstSet = set;
            w[k].dstBinding = k ? 22 : 0;
            w[k].descriptorCount = 1;
            w[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w[k].pBufferInfo = k ? &tint : &support;
        }
        vkUpdateDescriptorSets(gpu.device, 2, w, 0, nullptr);

        vkResetCommandBuffer(cmd, 0);
        auto bi = toad_test::make<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        vkBeginCommandBuffer(cmd, &bi);
        dyn.invalidate();
        qilin::host::transition(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        auto ca = toad_test::make<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        ca.imageView = view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0.25f, 0.25f, 0.25f, 1}};
        auto ri = toad_test::make<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.renderArea = {{0, 0}, {kW, kH}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t.layout, 0, 1, &set, 0, nullptr);
        const VkDeviceSize offset = 0, stride = 32;
        vkCmdBindVertexBuffers2(cmd, 0, 1, &vertices.buffer, &offset, nullptr, &stride);
        DynamicValues v;
        v.viewport = {0, 0, float(kW), float(kH), 0, 1};
        v.scissor = {{0, 0}, {kW, kH}};
        v.cull = VK_CULL_MODE_NONE;
        v.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        v.depth_compare = VK_COMPARE_OP_ALWAYS;
        for (auto& op : v.stencil_op) op[0] = op[1] = op[2] = VK_STENCIL_OP_KEEP, op[3] = VK_COMPARE_OP_ALWAYS;
        commands.push_back(dyn.apply(cmd, v));
        vkCmdDraw(cmd, 6, 1, 0, 0);
        commands.push_back(dyn.apply(cmd, v));  // the same: nothing
        vkCmdDraw(cmd, 6, 1, 6, 0);
        v.scissor = {{0, 0}, {kW, kH / 2}};  // the top half only
        commands.push_back(dyn.apply(cmd, v));  // one
        vkCmdDraw(cmd, 6, 1, 12, 0);
        vkCmdEndRendering(cmd);
        qilin::host::transition(cmd, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {kW, kH, 1};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &r);
        vkEndCommandBuffer(cmd);
        auto si = toad_test::make<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vkResetFences(gpu.device, 1, &fence);
        vkQueueSubmit(gpu.queue, 1, &si, fence);
        vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX);
        vkFreeDescriptorSets(gpu.device, dpool, 1, &set);
        const auto* p = static_cast<const uint8_t*>(readback.mapped);
        return {p, p + kW * kH * 4};
    }
};

PipelineKey blended_key(const ProgramTemplate& t) {
    PipelineKey key;
    std::memset(static_cast<void*>(&key), 0, sizeof key);
    key.program = t.content.lo, key.program_hi = t.content.hi;
    key.color_formats[0] = VK_FORMAT_R8G8B8A8_UNORM;
    key.samples = 1;
    key.topology_class = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    key.polygon_mode = VK_POLYGON_MODE_FILL;
    key.blend[0] = {1, 5, 6, 5, 6, 1, 1, 0xF};  // SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD
    key.attribs[0] = {uint32_t(VK_FORMAT_R32G32B32A32_SFLOAT), 0, 0};
    key.attribs[1] = {uint32_t(VK_FORMAT_R32G32B32A32_SFLOAT), 0, 16};
    return key;
}

void test_store(const std::filesystem::path& folder) {
    toad_test::OwnDevice dev;
    if (!dev.create(true)) {
        std::puts("pipeline_test: no device of its own: the store's own tests skipped");
        return;
    }
    std::printf("pipeline_test: own device %s, graphics pipeline library %s\n", dev.gpu.name.c_str(),
                dev.library ? "yes" : "no");
    nx::gpu::ShaderInfo vs, fs;
    vs.stage = nx::gpu::Stage::vertex, vs.spirv = kFlatVert, vs.input_mask = 3;
    fs.stage = nx::gpu::Stage::fragment, fs.spirv = kFlatFrag, fs.uniform_buffers = kTint;
    const ShaderStage stages[] = {{&vs, nullptr}, {&fs, nullptr}};
    PipelineOptions o;
    o.folder = (folder / "store").string();
    o.prewarm = false;
    {
        Offscreen off(dev.gpu);
        DynamicStates dyn;
        std::vector<uint32_t> commands;
        PipelineStore plain(dev.gpu, o, 0);
        const ProgramTemplate* t = plain.program(stages);
        expect(t && t->valid && plain.program(stages) == t, "store: one template per content");
        const PipelineKey key = blended_key(*t);
        bool waiting = false;
        VkPipeline retired = VK_NULL_HANDLE;
        const VkPipeline whole = plain.graphics(*t, key, waiting, retired);
        expect(whole && !waiting && plain.graphics(*t, key, waiting, retired) == whole, "store: a whole pipeline, once");
        const auto reference = off.draw(*t, whole, dyn, commands);
        expect(commands == std::vector<uint32_t>({DynamicStates::kCommands, 0, 1}),
               "dynamic delta: the full set, then nothing, then the one change");
        const uint8_t* px = reference.data();
        expect(px[0] > 200 && px[1] < 10 && px[(kW - 1) * 4 + 1] > 150, "store: the quads drawn");
        if (dev.library) {
            PipelineOptions lo = o;
            lo.folder = (folder / "store-library").string();
            PipelineStore linked(dev.gpu, lo, 1);
            expect(linked.library(), "store: the library in use");
            const ProgramTemplate* lt = linked.program(stages);
            const auto t0 = Clock::now();
            const VkPipeline fast = linked.graphics(*lt, blended_key(*lt), waiting, retired);
            const double fast_ms = ms_since(t0);
            expect(fast && !retired, "store: a fast-linked pipeline");
            const auto fast_px = off.draw(*lt, fast, dyn, commands);
            expect(fast_px == reference, "store: the fast-linked pipeline draws the same pixels as a whole one");
            linked.wait_idle();  // the optimized link
            const VkPipeline best = linked.graphics(*lt, blended_key(*lt), waiting, retired);
            expect(best && best != fast && retired == fast, "store: the optimized pipeline replaces the fast one");
            if (retired) vkDestroyPipeline(dev.gpu.device, retired, nullptr);
            const auto best_px = off.draw(*lt, best, dyn, commands);
            expect(best_px == reference, "store: the optimized pipeline draws the same pixels");
            // Another state of the same program: the shader libraries are there, only the small parts and a link.
            PipelineKey other = blended_key(*lt);
            other.blend[0] = {1, 2, 2, 2, 2, 1, 1, 0xF};
            const auto t1 = Clock::now();
            const VkPipeline second = linked.graphics(*lt, other, waiting, retired);
            const double second_ms = ms_since(t1);
            const PipelineStats s = linked.stats();
            expect(second && s.libraries == 5, "store: a second state reuses the program's shader libraries");
            std::printf("pipeline_test: library: first pipeline %.2f ms (4 libraries + link), second state %.2f ms "
                        "(1 library + link), links avg %.3f ms, optimized avg %.2f ms\n",
                        fast_ms, second_ms, s.links ? s.links_ms / double(s.links) : 0.0,
                        s.optimized ? s.optimized_ms / double(s.optimized) : 0.0);
        }
    }
    dev.destroy();
}

// ---- 4. the renderer --------------------------------------------------------------------------------------------

constexpr uint32_t kRgba8 = 0x25, kRgba32f = 0x2e;
constexpr TextureId kWindow = 0x1000, kSide = 0x2000;
constexpr ProgramId kFlat = 1;
constexpr int kStates = 64;
constexpr uint64_t kPipelines = kStates * 2;  // each state opaque and blended (the strip reuses one)

std::shared_ptr<const CommandList> list(std::vector<Command> commands) {
    auto l = std::make_shared<CommandList>();
    l->commands = std::move(commands);
    return l;
}

#ifdef _MSC_VER
#pragma warning(disable : 4324)  // Scene is padded for tint's alignment: that's what alignas asks for
#endif
struct Scene {
    std::vector<uint32_t> vert, frag;  // the test's shaders, each run's own (a nonce)
    nx::gpu::ShaderInfo vs, fs;
    std::vector<float> vertices;
    alignas(16) float tint[4] = {1, 1, 1, 1};
    std::vector<Command> commands;

    explicit Scene(uint32_t nonce) {
        vert = toad_test::with_nonce(kFlatVert, std::size(kFlatVert), nonce);
        frag = toad_test::with_nonce(kFlatFrag, std::size(kFlatFrag), nonce);
        vs.stage = nx::gpu::Stage::vertex, vs.spirv = vert, vs.input_mask = 3;
        fs.stage = nx::gpu::Stage::fragment, fs.spirv = frag, fs.uniform_buffers = kTint;
        // 64 quads in an 8x8 grid of 8x4 cells, each twice: opaque, then blended its own way (64 pipelines).
        for (int k = 0; k < kStates; ++k) {
            const float x0 = -1 + float(k % 8) * 0.25f, y0 = -1 + float(k / 8) * 0.25f;
            const float xs[4] = {x0, x0 + 0.25f, x0 + 0.25f, x0}, ys[4] = {y0, y0, y0 + 0.25f, y0 + 0.25f};
            for (int pass = 0; pass < 2; ++pass)
                for (int c = 0; c < 4; ++c)
                    vertices.insert(vertices.end(), {xs[c], ys[c], 0, 1, float(k % 4) / 3, float(k / 16) / 3,
                                                     pass ? 0.9f : 0.2f, pass ? 0.4f + float(k % 5) * 0.1f : 1});
        }
        // After them a texture cleared through its own pipeline (a masked clear), then an orange strip over the
        // top right (clip space y up): drawn with all its dynamic state again (the clear's viewport and scissor not
        // left behind).
        for (int c = 0; c < 4; ++c)
            vertices.insert(vertices.end(), {c == 1 || c == 2 ? 1.0f : 0.5f, c < 2 ? 1.0f : 0.75f, 0, 1, 1, 0.5f, 0, 1});
        commands = {
            SetRenderTargets{{kWindow}, 0, {}},
            SetViewport{0, 0, 64, 32},
            SetScissor{{0, 0, 1u << 16, 1u << 16}},
            BindProgram{kFlat},
            BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(tint), sizeof tint},
            BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(vertices.data()), vertices.size() * 4},
            SetVertexAttribs{{{kRgba32f, 0, 0}, {kRgba32f, 0, 16}}},
            SetVertexStreams{{{32, 0}}},
            ClearColor{0, {0.3f, 0.3f, 0.3f, 1}, 0xF},
        };
        static constexpr uint32_t kSrc[4] = {2, 5, 3, 7}, kDst[4] = {1, 6, 4, 8}, kEq[4] = {1, 2, 3, 4};
        for (int k = 0; k < kStates; ++k) {
            commands.push_back(SetColorState{0});
            commands.push_back(Draw{7, uint32_t(k * 8), 4, 0, 1});
            commands.push_back(SetColorState{1});
            commands.push_back(SetBlend{0, kSrc[k % 4], kDst[k / 4 % 4], kSrc[k % 4], kDst[k / 4 % 4], kEq[k / 16],
                                        kEq[k / 16]});
            commands.push_back(Draw{7, uint32_t(k * 8 + 4), 4, 0, 1});
        }
        commands.push_back(SetColorState{0});
        commands.push_back(ClearTexture{kSide, 0, 0, 1, {0, 0, 8, 8}, 0, {0, 0x3f800000, 0, 0}, 0x3});
        commands.push_back(Draw{7, uint32_t(kStates * 8), 4, 0, 1});
    }

    void create() const {
        const ShaderStage stages[] = {{&vs, nullptr}, {&fs, nullptr}};
        create_program(kFlat, stages);
    }
    void submit_frame() const {
        const std::shared_ptr<const CommandList> lists[] = {list(commands)};
        submit(lists);
        present(kWindow);
    }
    // One frame from the main thread: its time (submit to finish).
    double frame() const {
        const auto t0 = Clock::now();
        submit_frame();
        pump();
        finish();
        return ms_since(t0);
    }
};

struct Run {
    std::vector<uint8_t> pixels;
    double first_ms = 0, steady_ms = 0;
    int frames = 0;  // to a complete picture (skip)
    PipelineStats stats;
};

// Attach, the program created (and its recorded states built ahead when `settle`), frames until every draw was
// drawn; the picture and the counts; detach (saving).
Run run(qilin::host::Display& display, const Scene& scene, const PipelineOptions& o, bool settle) {
    set_pipeline_options(o);
    attach(display);
    set_window_origin(1);
    set_depth_mode(1);
    scene.create();
    pump();
    if (settle) wait_pipelines();
    Run r;
    r.first_ms = scene.frame();
    r.frames = 1;
    for (uint64_t skipped = pipeline_stats().skipped; r.frames < 100; ++r.frames) {
        if (o.missing == MissingPipeline::skip) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        r.steady_ms = scene.frame();
        const uint64_t now = pipeline_stats().skipped;
        if (now == skipped) break;  // a frame with nothing skipped
        skipped = now;
    }
    r.steady_ms = scene.frame();
    r.pixels = display.read_back();
    r.stats = pipeline_stats();
    detach();
    return r;
}

void report(const char* what, const Run& r) {
    const PipelineStats& s = r.stats;
    std::printf("pipeline_test: %-34s first frame %7.2f ms (steady %.2f), %d frame(s); built %llu (%.1f ms, slowest "
                "%.2f), waited %llu, skipped %llu, prewarmed %llu, cache in %llu bytes (%.2f ms), records %llu+%llu, "
                "dynamic %llu recorded / %llu left out; %s (libraries %llu, links %llu, optimized %llu), pixels %016llx\n",
                what, r.first_ms, r.steady_ms, r.frames, static_cast<unsigned long long>(s.graphics), s.graphics_ms,
                s.slowest_ms, static_cast<unsigned long long>(s.waited), static_cast<unsigned long long>(s.skipped),
                static_cast<unsigned long long>(s.prewarmed), static_cast<unsigned long long>(s.cache_loaded_bytes),
                s.cache_load_ms, static_cast<unsigned long long>(s.record_loaded),
                static_cast<unsigned long long>(s.recorded), static_cast<unsigned long long>(s.dynamic_recorded),
                static_cast<unsigned long long>(s.dynamic_skipped), s.library ? "library" : "whole pipelines",
                static_cast<unsigned long long>(s.libraries), static_cast<unsigned long long>(s.links),
                static_cast<unsigned long long>(s.optimized),
                static_cast<unsigned long long>(hash64(r.pixels.data(), r.pixels.size())));
}

uintmax_t size_of_file(const std::filesystem::path& p) {
    std::error_code ec;
    const auto n = std::filesystem::file_size(p, ec);
    return ec ? 0 : n;
}

std::filesystem::path only(const std::filesystem::path& folder, const char* ext) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(folder, ec))
        if (e.path().extension() == ext) return e.path();
    return {};
}

void test_renderer(const std::filesystem::path& folder) {
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = kW, options.height = kH;
    options.picture.scaling = qilin::host::Scaling::stretch;
    options.picture.smooth = false;
    qilin::host::Display display(options);
    TextureDesc window;
    window.nvn_format = kRgba8;
    window.width = kW, window.height = kH;
    window.render_target = window.window = true;
    create_texture(kWindow, window);
    TextureDesc side = window;
    side.width = side.height = 16;
    side.window = false;
    create_texture(kSide, side);

    const uint32_t nonce = uint32_t(std::random_device{}());
    const Scene scene(nonce);
    PipelineOptions none;
    none.disk_cache = false;
    PipelineOptions disk;
    disk.folder = (folder / "renderer").string();
    PipelineOptions no_prewarm = disk;
    no_prewarm.prewarm = false;

    // Cold, writing the cache (the reference picture).
    const auto d0 = Clock::now();
    const Run cold = run(display, scene, disk, false);
    report("cold, cache written", cold);
    const double detach_ms = ms_since(d0) - cold.first_ms - cold.steady_ms * cold.frames;
    const auto cache = only(disk.folder, ".cache"), keys = only(disk.folder, ".keys");
    std::printf("pipeline_test: saved: cache %llu bytes, record %llu bytes (%d states), detach with the save ~%.1f ms\n",
                static_cast<unsigned long long>(size_of_file(cache)), static_cast<unsigned long long>(size_of_file(keys)),
                kStates, detach_ms);
    expect(!cache.empty() && size_of_file(cache) > 96 && size_of_file(keys) > 24, "renderer: the cache and record written");
    {
        const uint8_t* px = cold.pixels.data() + (1 * kW + 60) * 4;
        expect(px[0] > 250 && px[1] >= 125 && px[1] <= 130 && px[2] < 5,
               "renderer: a draw after a texture clear gets its own viewport and scissor back");
    }
    expect(cold.stats.graphics == kPipelines && cold.stats.waited == kPipelines,
           "renderer: every pipeline built as its draw waited");
    expect(cold.stats.recorded == kPipelines, "renderer: every state recorded");
    expect(cold.stats.dynamic_skipped > cold.stats.dynamic_recorded,
           "renderer: the dynamic state delta left out most commands");

    // No cache, the same shaders again (what the driver keeps by itself), for comparison.
    const Run again = run(display, scene, none, false);
    report("no cache, driver's own warm", again);
    expect(again.pixels == cold.pixels, "renderer: without the cache, the same pixels");

    // The cache read back: the pipelines come from it.
    const Run warm = run(display, scene, no_prewarm, false);
    report("cache read, built at first draw", warm);
    expect(warm.pixels == cold.pixels, "renderer: with the cache read back, the same pixels");
    expect(warm.stats.cache_loaded_bytes > 0 && warm.stats.record_loaded == kPipelines,
           "renderer: the cache and the record loaded");

    // The cache and the record: built ahead when the program is created, nothing built at the draws.
    const Run ahead = run(display, scene, disk, true);
    report("cache read, built ahead", ahead);
    expect(ahead.pixels == cold.pixels, "renderer: built ahead, the same pixels");
    expect(ahead.stats.prewarmed == kPipelines && ahead.stats.waited == 0,
           "renderer: every recorded state built ahead, no draw waited");

    // Skipping draws while their pipelines build (no cache, new shaders: really cold), until all are drawn.
    const Scene fresh(nonce + 1);
    PipelineOptions skip = none;
    skip.missing = MissingPipeline::skip;
    const Run ref2 = run(display, fresh, none, false);
    const Run skipped = run(display, fresh, skip, false);
    report("skip while building (cold)", skipped);
    expect(skipped.stats.skipped > 0 && skipped.stats.waited == 0, "renderer: skip mode skipped and never waited");
    expect(skipped.pixels == ref2.pixels, "renderer: skip mode ends with the same pixels");

    // Skip mode with a game thread submitting while the main thread pumps.
    {
        const Scene threaded(nonce + 2);
        const Run ref3 = run(display, threaded, none, false);
        set_pipeline_options(skip);
        attach(display);
        set_window_origin(1);
        set_depth_mode(1);
        threaded.create();
        std::atomic<bool> done{false};
        std::thread game([&] {
            for (int k = 0; k < 30; ++k) threaded.submit_frame();
            finish();
            done = true;
        });
        while (!done) pump_wait(2000);
        game.join();
        wait_pipelines();
        threaded.frame();
        expect(display.read_back() == ref3.pixels, "renderer: a game thread in skip mode ends with the same pixels");
        detach();
    }

    // Damaged files: the cache with a flipped byte, the record cut inside a record. Read, set aside or kept up to
    // the damage, the same pixels, and both written whole again.
    {
        std::vector<uint8_t> c;
        read_file(cache, c);
        c[c.size() / 2] ^= 0x55;
        std::ofstream(cache, std::ios::binary).write(reinterpret_cast<const char*>(c.data()), std::streamsize(c.size()));
        std::filesystem::resize_file(keys, size_of_file(keys) - 100);
        const Run damaged = run(display, scene, disk, true);
        report("damaged cache and record", damaged);
        expect(damaged.pixels == cold.pixels, "renderer: from damaged files, the same pixels");
        expect(damaged.stats.cache_rejected && damaged.stats.cache_loaded_bytes == 0, "renderer: damaged cache set aside");
        expect(damaged.stats.record_loaded == kPipelines - 1, "renderer: the record kept up to the damage");
        std::vector<uint8_t> k;
        std::vector<KeyRecord> recs;
        read_file(keys, k);
        const JournalRead j = decode_journal(k, recs);
        expect(j.header_ok && j.dropped == 0 && recs.size() == kPipelines,
               "renderer: the record written whole again");
        const Run healed = run(display, scene, disk, true);
        expect(!healed.stats.cache_rejected && healed.stats.cache_loaded_bytes > 0 && healed.pixels == cold.pixels,
               "renderer: the cache written whole again");
    }
}

}  // namespace

int main() {
    test_files();
    test_queue();
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::puts(failures ? "pipeline_test: failed" : "pipeline_test: no Vulkan 1.3: GPU parts skipped");
        return failures ? 1 : 77;
    }
    const auto folder = std::filesystem::temp_directory_path() /
                        ("toad_pipeline_test_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);
    test_store(folder);
    test_renderer(folder);
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    if (failures) {
        std::printf("pipeline_test: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("pipeline_test: all passed");
    return 0;
}
