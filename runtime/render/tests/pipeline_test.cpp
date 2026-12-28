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
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <thread>
#include <vector>

#include <csignal>
#include <exception>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#elif __has_include(<execinfo.h>)
#include <execinfo.h>
#include <unistd.h>
#endif

#include "dynamic_state.hpp"
#include "nx/render/pipelines.hpp"
#include "nx/render/render.hpp"
#include "own_device.hpp"
#include "pipeline_store.hpp"
#include "qilin/host/display.hpp"
#include "qilin/path.hpp"

namespace {

#include "test_spv.inc"
#include "../../gpu/tests/alpha_test_spv.inc"

using namespace nx::render;
using namespace nx::render::detail;
using Clock = std::chrono::steady_clock;

int failures = 0;
PFN_vkCreateGraphicsPipelines create_graphics;
PFN_vkCreateComputePipelines create_compute;
PFN_vkCmdSetColorWriteMaskEXT set_color_masks;
std::vector<std::pair<uint32_t, std::vector<VkColorComponentFlags>>> color_mask_calls;

VKAPI_ATTR void VKAPI_CALL track_color_masks(VkCommandBuffer cmd, uint32_t first, uint32_t count,
                                           const VkColorComponentFlags* masks) {
    color_mask_calls.emplace_back(first, std::vector<VkColorComponentFlags>(masks, masks + count));
    set_color_masks(cmd, first, count, masks);
}
std::atomic<bool> compute_build_entered{false}, finish_compute_build{false};
std::atomic<uint32_t> alpha_dynamic_entries = 0;

VKAPI_ATTR VkResult VKAPI_CALL hold_compute_build(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                 const VkComputePipelineCreateInfo* infos,
                                                 const VkAllocationCallbacks* allocator, VkPipeline* out) {
    compute_build_entered.store(true, std::memory_order_release);
    compute_build_entered.notify_one();
    finish_compute_build.wait(false, std::memory_order_acquire);
    return create_compute(device, cache, count, infos, allocator, out);
}

VKAPI_ATTR VkResult VKAPI_CALL count_alpha_dynamic(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                   const VkGraphicsPipelineCreateInfo* infos,
                                                   const VkAllocationCallbacks* allocator, VkPipeline* out) {
    for (uint32_t i = 0; i < count; ++i) {
        const auto* dynamic = infos[i].pDynamicState;
        if (!dynamic) continue;
        for (uint32_t j = 0; j < dynamic->dynamicStateCount; ++j)
            if (dynamic->pDynamicStates[j] == VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT)
                alpha_dynamic_entries.fetch_add(1, std::memory_order_relaxed);
    }
    return create_graphics(device, cache, count, infos, allocator, out);
}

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
    i2 = i1;  // (a copy has no hash kept: what is changed in it counts)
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
    constexpr uint32_t kCaps = 0x41;
    std::string journal = encode_journal_header(kCaps);
    std::vector<KeyRecord> records(5);
    for (size_t k = 0; k < records.size(); ++k) {
        records[k].stage_mask = 0x11;
        records[k].stages[0] = {k, 1}, records[k].stages[4] = {k, 2};
        records[k].key.program = k, records[k].key.samples = 1, records[k].key.color_formats[0] = 37;
        journal += encode_record(records[k]);
    }
    std::vector<KeyRecord> got;
    JournalRead j = decode_journal(bytes_of(journal), kCaps, got);
    expect(j.header_ok && j.dropped == 0 && j.good == journal.size() && got.size() == 5, "journal: round trip");
    expect(got.size() == 5 && std::memcmp(&got[3], &records[3], sizeof(KeyRecord)) == 0, "journal: records intact");
    expect(program_hash(got[0]) == program_hash(records[0]) && !(program_hash(got[0]) == program_hash(got[1])),
           "journal: program hashes");
    const size_t record = (journal.size() - encode_journal_header(kCaps).size()) / 5;
    expect(decode_journal(bytes_of(journal), kCaps, got).header_ok && got.size() == 5,
           "journal: reading again replaces the previous output");
    expect(!decode_journal({}, kCaps, got).header_ok && got.empty(),
           "journal: missing input clears previous output");
    got.clear();
    j = decode_journal(bytes_of(journal).first(journal.size() - 3), kCaps, got);
    expect(j.header_ok && got.size() == 4 && j.dropped == 1, "journal: the last record cut short is dropped");
    std::string bad = journal;
    bad[encode_journal_header(kCaps).size() + 2 * record + 40] ^= 1;
    got.clear();
    j = decode_journal(bytes_of(bad), kCaps, got);
    expect(j.header_ok && got.size() == 2 && j.dropped == 3 && j.good == encode_journal_header(kCaps).size() + 2 * record,
           "journal: kept up to a damaged record");
    bad = journal;
    bad[9] ^= 1;  // version
    got.clear();
    expect(!decode_journal(bytes_of(bad), kCaps, got).header_ok && got.empty(), "journal: another version started again");
    got.clear();
    expect(!decode_journal(bytes_of(journal), kCaps ^ 1, got).header_ok && got.empty(),
           "journal: keys made under other dynamic states started again");

    // The pipeline manifest: a round trip, merging, and damage refused.
    Manifest m;
    for (uint8_t k = 0; k < 3; ++k) {
        Manifest::Program p{};
        p[0][0] = uint8_t(k + 1), p[0][15] = 0xab;  // vertex
        p[4][3] = uint8_t(k + 7);                   // fragment
        if (k == 2) p[3][1] = 0x55;                 // geometry
        m.programs.push_back(p);
    }
    PipelineDesc d1;
    d1.color_nvn[0] = 0x25, d1.depth_nvn = 0x3c, d1.topology = 3, d1.minus_w = 1, d1.blend_enable = 1, d1.masks = 0xF;
    d1.blend[0] = {5, 6, 5, 6, 1, 1};
    d1.attribs[0] = {0x2e, 0, 0}, d1.attribs[1] = {0x25, 1, 16}, d1.attribs[31] = {0x2e, 15, 0x40}, d1.instanced = 2;
    PipelineDesc d2 = d1;
    d2.polygon_mode = 1, d2.samples = 4, d2.logic_op_enable = 1, d2.logic_op = 6, d2.alpha_to_coverage = 1, d2.late_tests = 1;
    d2.color_nvn[7] = 0x38;
    m.states = {d1, d2, PipelineDesc{}};
    m.draws = {{0, 0}, {1, 1}, {0, 1}, {1, 2}};  // program 2: named, never drawn
    const std::string text = encode_manifest(m);
    Manifest back_m;
    std::string error;
    expect(parse_manifest(text, back_m, error) && back_m.programs == m.programs && back_m.draws == m.draws &&
               back_m.states.size() == 3 && !std::memcmp(back_m.states.data(), m.states.data(), 3 * sizeof(PipelineDesc)),
           "manifest: round trip");
    expect(encode_manifest(back_m) == text, "manifest: written the same again");
    Manifest mixed;
    error = "previous failure";
    expect(parse_manifest("\xEF\xBB\xBF  toad-pipelines 1 \r  # comment\r\np - - - - -\ns\rd 0 0",
                          mixed, error) && error.empty() && mixed.draws.size() == 1,
           "manifest: BOM, whitespace and mixed line endings are accepted");
    Manifest merged = back_m;
    Manifest more;
    more.programs = {m.programs[1], m.programs[0]};
    more.states = {d2, d1};
    more.draws = {{0, 0}, {1, 1}, {0, 1}};  // as (1,1), (0,0) and (1,0) there: only the last is new
    merge_manifest(merged, more);
    expect(merged.programs.size() == 3 && merged.states.size() == 3 && merged.draws.size() == 5 &&
               merged.draws.back() == std::make_pair(1u, 0u),
           "manifest: merging adds only what's new, after what was there");
    expect(parse_manifest("", back_m, error) && back_m.empty(), "manifest: an empty one");
    Manifest builtin;
    expect(parse_manifest(builtin_manifest(), builtin, error), "manifest: the built-in one reads");
    std::printf("pipeline_test: the built-in manifest: %zu programs, %zu states, %zu draws%s%s\n", builtin.programs.size(),
                builtin.states.size(), builtin.draws.size(), error.empty() ? "" : ": ", error.c_str());
    for (const char* bad_text :
         {"toad-pipelines 2\n", "p - - - - -\n", "toad-pipelines 1\np 12 - - - -\n", "toad-pipelines 1\ns x=1\n",
          "toad-pipelines 1\ns c8=1\n", "toad-pipelines 1\nd 0 0\n", "toad-pipelines 1\ns b0=1,2\n",
          "toad-pipelines 1\np - - - - -\ns\nd 0x 0\n",
          "toad-pipelines 1\np - - - - -\ns\nd 0 0suffix\n", "toad-pipelines 1\nq\n"}) {
        expect(!parse_manifest(bad_text, back_m, error) && back_m.empty() && !error.empty(),
               "manifest: a damaged one refused");
    }
    std::string cut = text.substr(0, text.size() - 4);  // the last draw's state index cut off
    expect(!parse_manifest(cut, back_m, error), "manifest: cut short refused");
}

// ---- 2. the queue -------------------------------------------------------------------------------------------------

void test_queue() {
    {
        CompileQueue q(1);
        struct Job {
            Job() = default;
            Job(const Job&) { throw std::bad_alloc{}; }
            void operator()() const {}
        } job;
        bool declined = false;
        try {
            declined = !q.push(job, CompileQueue::Priority::now);
        } catch (const std::bad_alloc&) {
        }
        expect(declined && q.queued() == 0 && q.done() == 0,
               "queue: failure to store a callable declines it without publishing a job");
        std::atomic<bool> ran = false;
        qilin::host::set_log_handler(+[](const char*) { throw std::bad_alloc{}; });
        expect(q.push([] { throw std::bad_alloc{}; }, CompileQueue::Priority::now), "queue: accepts the next job");
        expect(q.push([&ran] { ran = true; }, CompileQueue::Priority::now), "queue: accepts work after an allocation failure");
        q.wait_idle();
        qilin::host::set_log_handler(nullptr);
        expect(ran && q.done() == 2, "queue: the worker continues after an admitted job runs out of memory");
    }
    {
        CompileQueue q(UINT32_MAX);
        expect(q.threads() >= 1 && q.threads() <= 64, "queue: worker requests are bounded");
        std::atomic<bool> ran = false;
        q.push([&ran] { ran = true; }, CompileQueue::Priority::now);
        q.wait_idle();
        expect(ran, "queue: a bounded worker pool still executes submitted work");
    }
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
        // Released once stop() has begun (a push refused), however late a loaded machine runs the stopper.
        while (q.push([] {}, CompileQueue::Priority::later))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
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
    // `full`: the key's states the device sets per draw (dyn's caps), for a pipeline made from its canonical key.
    std::vector<uint8_t> draw(const ProgramTemplate& t, VkPipeline pipeline, DynamicStates& dyn,
                              std::vector<uint32_t>& commands, const PipelineKey* full = nullptr) {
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
            w[k].descriptorType = t.sets[0][0].type;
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
        constexpr uint32_t offsets[2] = {};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t.layout, 0, 1, &set,
                                t.set_kinds[0] == nx::render::detail::SetKind::offsets ? 2 : 0, offsets);
        const VkDeviceSize offset = 0, stride = 32;
        vkCmdBindVertexBuffers2(cmd, 0, 1, &vertices.buffer, &offset, nullptr, &stride);
        DynamicValues v;
        v.viewport = {0, 0, float(kW), float(kH), 0, 1};
        v.scissor = {{0, 0}, {kW, kH}};
        v.cull = VK_CULL_MODE_NONE;
        v.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        v.depth_compare = VK_COMPARE_OP_ALWAYS;
        for (auto& op : v.stencil_op) op[0] = op[1] = op[2] = VK_STENCIL_OP_KEEP, op[3] = VK_COMPARE_OP_ALWAYS;
        if (full) {
            dynamic_from_key(*full, dyn.caps(), 1, 3, v);
            v.strides[0] = 32;
        }
        commands.push_back(dyn.apply(cmd, v));
        vkCmdDraw(cmd, 6, 1, 0, 0);
        commands.push_back(dyn.apply(cmd, v));  // the same: nothing
        vkCmdDraw(cmd, 6, 1, 6, 0);
        v.scissor = {{0, 0}, {kW, kH / 2}};  // the top half only
        commands.push_back(dyn.apply(cmd, v));  // one
        vkCmdDraw(cmd, 6, 1, 12, 0);
        v.reference[0] = 1, v.reference[1] = 2;
        commands.push_back(dyn.apply(cmd, v));  // different faces need two calls
        v.reference[0] = 2;
        commands.push_back(dyn.apply(cmd, v));  // only the front changed
        v.reference[0] = v.reference[1] = 3;
        commands.push_back(dyn.apply(cmd, v));  // both changed to the same value
        if (full && dyn.caps().vertex_input) {
            v.attribs[31].offset = 12;
            v.strides[15] = 16;
            v.instanced |= 1u << 15;
            expect(dyn.apply(cmd, v, 1) == 0, "dynamic delta: inactive attributes, strides and rates leave vertex input alone");
            v.attribs[1].offset = 0;
            expect(dyn.apply(cmd, v, 2) == 1, "dynamic delta: changing a live attribute records vertex input");
            v.strides[0] = 16;
            expect(dyn.apply(cmd, v, 3) == 1, "dynamic delta: changing a live stride records vertex input");
            v.instanced |= 1u;
            expect(dyn.apply(cmd, v, 4) == 1, "dynamic delta: changing a live input rate records vertex input");
            v.attrib_slots = 1;
            expect(dyn.apply(cmd, v, 5) == 1, "dynamic delta: removing an attribute records vertex input");
            v.attrib_slots = 3;
            expect(dyn.apply(cmd, v, 6) == 1 && dyn.apply(cmd, v, 7) == 0,
                   "dynamic delta: restoring an attribute refreshes the comparison");
        }
        if (full && dyn.caps().blend) {
            color_mask_calls.clear();
            set_color_masks = std::exchange(vkCmdSetColorWriteMaskEXT, track_color_masks);
            v.color_count = 4;
            for (uint32_t slot = 1; slot < v.color_count; ++slot) v.blend[slot] = v.blend[0];
            expect(dyn.apply(cmd, v) == 3 && color_mask_calls.size() == 1 &&
                   color_mask_calls.back() == std::pair{1u, std::vector<VkColorComponentFlags>(3, v.blend[0].mask)},
                   "dynamic blend: growing the target count initializes only the new suffix");
            color_mask_calls.clear();
            v.blend[1].mask = 1;
            v.blend[3].mask = 4;
            expect(dyn.apply(cmd, v) == 1 && color_mask_calls.size() == 1 &&
                   color_mask_calls.back() == std::pair{1u, std::vector<VkColorComponentFlags>{1, v.blend[2].mask, 4}},
                   "dynamic blend: mask changes send one range with the current value for its hole");
            color_mask_calls.clear();
            v.blend[2].dst_rgb = VK_BLEND_FACTOR_SRC_ALPHA;
            expect(dyn.apply(cmd, v) == 1 && color_mask_calls.empty(),
                   "dynamic blend: an equation change leaves the color masks alone");
            v.blend[2].enable ^= 1u;
            expect(dyn.apply(cmd, v) == 1 && color_mask_calls.empty(),
                   "dynamic blend: an enable change leaves the color masks alone");
            v.color_count = 0;
            expect(dyn.apply(cmd, v) == 0, "dynamic blend: a depth-only draw needs no color state");
            v.color_count = 1;
            expect(dyn.apply(cmd, v) == 3 && color_mask_calls.size() == 1 && color_mask_calls.back().first == 0,
                   "dynamic blend: the first color target returns with its state after a depth-only draw");
            vkCmdSetColorWriteMaskEXT = set_color_masks;
        }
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

std::filesystem::path only(const std::filesystem::path& folder, const char* ext);

unsigned incomplete_cache_reads = 0;
VKAPI_ATTR VkResult VKAPI_CALL incomplete_cache_data(VkDevice, VkPipelineCache, size_t* size, void* output) {
    *size = 32;
    if (!output) return VK_SUCCESS;
    ++incomplete_cache_reads;
    return VK_INCOMPLETE;
}

bool device_loss_reported(const PipelineStore& store, std::string_view call) {
    const bool was_throwing = qilin::host::throw_lost(true);
    bool reported = false;
    try {
        store.check_device();
    } catch (const qilin::host::DeviceLost& lost) {
        reported = lost.result == VK_ERROR_DEVICE_LOST && call == lost.call;
    }
    qilin::host::throw_lost(was_throwing);
    return reported;
}

void test_cache_device_loss(qilin::host::Gpu& gpu, const PipelineOptions& options, std::span<const ShaderStage> stages,
                            const std::filesystem::path& cache, const std::vector<uint8_t>& saved) {
    static PFN_vkCreatePipelineCache real_create = nullptr;
    static unsigned creates = 0;
    static VkResult refusal = VK_SUCCESS;
    static bool had_data = false;
    real_create = std::exchange(vkCreatePipelineCache,
        +[](VkDevice device, const VkPipelineCacheCreateInfo* info, const VkAllocationCallbacks* callbacks,
            VkPipelineCache* result) -> VkResult {
            if (++creates != 1) return real_create(device, info, callbacks, result);
            had_data = info->initialDataSize != 0;
            return refusal;
        });
    creates = 0;
    refusal = VK_ERROR_DEVICE_LOST;
    bool reported = false;
    const bool was_throwing = qilin::host::throw_lost(true);
    try {
        PipelineStore lost(gpu, options, 0);
        lost.shutdown(false);
    } catch (const qilin::host::DeviceLost& error) {
        reported = error.result == VK_ERROR_DEVICE_LOST && std::string_view(error.call) == "vkCreatePipelineCache";
    }
    qilin::host::throw_lost(was_throwing);
    expect(reported && had_data && creates == 1, "cache creation device loss: report the failure without retrying empty");
    creates = 0;
    refusal = VK_ERROR_INITIALIZATION_FAILED;
    {
        PipelineStore fallback(gpu, options, 0);
        expect(had_data && creates == 2, "cache creation: refused initial data can still fall back to an empty cache");
        fallback.shutdown(false);
    }
    vkCreatePipelineCache = real_create;

    for (const bool size_query : {true, false}) {
        PipelineStore saving(gpu, options, 0);
        const ProgramTemplate* program = saving.program(stages);
        bool waiting;
        VkPipeline retired;
        expect(program && program->valid && saving.graphics(*program, blended_key(*program), waiting, retired),
               "cache save device loss: build a pipeline to mark the cache dirty");
        static bool fail_on_size = false;
        static unsigned queries = 0;
        fail_on_size = size_query;
        queries = 0;
        const auto getter = std::exchange(vkGetPipelineCacheData,
            +[](VkDevice, VkPipelineCache, size_t* size, void* output) -> VkResult {
                ++queries;
                if (fail_on_size || output) return VK_ERROR_DEVICE_LOST;
                *size = 32;
                return VK_SUCCESS;
            });
        const bool first = std::async(std::launch::async, [&] { return saving.save_now(); }).get();
        saving.save_now();
        vkGetPipelineCacheData = getter;
        std::vector<uint8_t> unchanged;
        expect(!first && queries == (size_query ? 1u : 2u) && read_file(cache, unchanged) && unchanged == saved &&
                   device_loss_reported(saving, "vkGetPipelineCacheData"),
               size_query ? "cache size query device loss: report loss and preserve the previous cache"
                          : "cache data query device loss: report loss and preserve the previous cache");
        saving.shutdown(false);
    }
}

void test_store(const std::filesystem::path& folder) {
    toad_test::OwnDevice dev;
    if (!dev.create(true)) {
        std::puts("pipeline_test: no device of its own: the store's own tests skipped");
        return;
    }
    std::printf("pipeline_test: own device %s, graphics pipeline library %s\n", dev.gpu.name.c_str(),
                dev.library ? "yes" : "no");
    {
        // Model a low dynamic-descriptor limit without requiring a second GPU.
        using nx::render::detail::SetKind;
        const nx::gpu::StorageBuffer storage[] = {{1, 0, 0, 0, 0x310, 0}};
        const nx::gpu::UniformBuffer uniforms[] = {{1, 1, 3, 0}, {2, 0, 4, 0}};
        nx::gpu::ShaderInfo shader;
        shader.stage = nx::gpu::Stage::compute;
        shader.spirv = kFillComp;
        shader.storage_buffers = storage;
        shader.uniform_buffers = uniforms;
        const ShaderStage stages[] = {{&shader, nullptr}};
        PipelineOptions options;
        options.disk_cache = false;
        auto& limit = dev.gpu.properties.limits.maxDescriptorSetUniformBuffersDynamic;
        const auto original = limit;
        for (uint32_t budget : {1u, 2u}) {
            limit = budget;
            PipelineStore store(dev.gpu, options, 0);
            const auto* program = store.program(stages);
            expect(program && program->valid && program->set_kinds[0] == SetKind::offsets &&
                       program->set_kinds[1] == SetKind::frame && program->sets[1].size() == 2 &&
                       program->sets[1][1].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                   "dynamic uniform budget: mixed sets leave the support set eligible");
            expect(program && program->valid && program->set_kinds[2] == (budget == 1 ? SetKind::frame : SetKind::offsets),
                   "dynamic uniform budget: each pure set takes only the remaining slots");
        }
        limit = original;
    }
    {
        const nx::gpu::StorageBuffer buffers[] = {{1, 0, 0, 0, 0x310, 0}};
        const nx::gpu::TextureBinding images[] = {{3, 0, nx::gpu::kSampler2D, 0, 2, 8, 1, nx::gpu::kImageStore}};
        nx::gpu::ShaderInfo shader;
        shader.stage = nx::gpu::Stage::compute;
        shader.spirv = kFillComp;
        shader.storage_buffers = buffers;
        shader.images = images;
        shader.local_size = {8, 8, 1};
        const ShaderStage stages[] = {{&shader, nullptr}};
        PipelineOptions options;
        options.disk_cache = false;
        options.missing = MissingPipeline::skip;
        PipelineStore store(dev.gpu, options, 0);
        const ProgramTemplate* program = store.program(stages);
        expect(program && program->valid, "compute: create the program used for the prebuild race");
        if (program && program->valid) {
            create_compute = std::exchange(vkCreateComputePipelines, hold_compute_build);
            auto builder = std::async(std::launch::async, [&] { return store.compute(*program); });
            compute_build_entered.wait(false, std::memory_order_acquire);
            std::atomic<bool> dispatch_started{false};
            auto dispatch = std::async(std::launch::async, [&] {
                dispatch_started.store(true, std::memory_order_release);
                dispatch_started.notify_one();
                return store.compute(*program, true);
            });
            dispatch_started.wait(false, std::memory_order_acquire);
            const auto before_release = dispatch.wait_for(std::chrono::milliseconds(40));
            finish_compute_build.store(true, std::memory_order_release);
            finish_compute_build.notify_one();
            const VkPipeline built = builder.get();
            const VkPipeline used = dispatch.get();
            vkCreateComputePipelines = create_compute;
            expect(before_release == std::future_status::timeout && built && used == built && store.stats().skipped == 0,
                   "compute: a dispatch waits for its prebuild even when graphics draws can be skipped");
        }
        PipelineStore interrupted(dev.gpu, options, 0);
        program = interrupted.program(stages);
        expect(program && program->valid, "compute device loss: program is ready before the failure");
        if (program && program->valid) {
            const auto create = std::exchange(vkCreateComputePipelines,
                +[](VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*,
                    const VkAllocationCallbacks*, VkPipeline*) -> VkResult { return VK_ERROR_DEVICE_LOST; });
            const auto pipeline = std::async(std::launch::async, [&] { return interrupted.compute(*program); }).get();
            vkCreateComputePipelines = create;
            expect(!pipeline && device_loss_reported(interrupted, "vkCreateComputePipelines"),
                   "compute device loss: the worker reports the failure to the renderer");
        }
        interrupted.shutdown(false);

        PipelineStore retried(dev.gpu, options, 0);
        program = retried.program(stages);
        expect(program && program->valid, "compute retry: program is ready");
        if (program && program->valid) {
            const auto create = std::exchange(vkCreateComputePipelines,
                +[](VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*,
                    const VkAllocationCallbacks*, VkPipeline*) -> VkResult { throw std::bad_alloc{}; });
            bool failed = false;
            try {
                failed = retried.compute(*program, true) == VK_NULL_HANDLE;
            } catch (const std::bad_alloc&) {
            }
            vkCreateComputePipelines = create;
            expect(failed && retried.stats().failed == 1, "compute retry: an interrupted build publishes a failed result");
            if (failed) {
                expect(!retried.compute(*program, true), "compute retry: memory failure is not retried immediately");
                for (unsigned frame = 0; frame < 180; ++frame) retried.end_frame();
                compute_build_entered.store(false);
                finish_compute_build.store(false);
                create_compute = std::exchange(vkCreateComputePipelines, hold_compute_build);
                auto dispatch = std::async(std::launch::async, [&] { return retried.compute(*program, true); });
                compute_build_entered.wait(false, std::memory_order_acquire);
                std::atomic<bool> prebuild_started{false};
                auto prebuild = std::async(std::launch::async, [&] {
                    prebuild_started.store(true, std::memory_order_release);
                    prebuild_started.notify_one();
                    return retried.compute(*program);
                });
                prebuild_started.wait(false, std::memory_order_acquire);
                const auto before_release = prebuild.wait_for(std::chrono::milliseconds(40));
                finish_compute_build.store(true, std::memory_order_release);
                finish_compute_build.notify_one();
                const VkPipeline built = dispatch.get(), used = prebuild.get();
                vkCreateComputePipelines = create;
                expect(before_release == std::future_status::timeout && built && used == built && retried.stats().compute == 1,
                       "compute retry: dispatch and prebuild share the recovered pipeline");
            }
        }
    }
    {
        PipelineOptions empty;
        empty.prewarm = true;
        empty.manifest = false;
        empty.prebuild_threads = 64;
        PipelineStore store(dev.gpu, empty, 0);
        store.prebuild_now({});
        const PipelineStats stats = store.stats();
        expect(stats.prebuild_jobs == 0 && stats.prebuild_threads == 0 && !store.prebuild_progress().running,
               "prebuild: empty inputs finish without starting workers");
    }
    nx::gpu::ShaderInfo vs, fs;
    vs.stage = nx::gpu::Stage::vertex, vs.spirv = kFlatVert, vs.input_mask = 3;
    fs.stage = nx::gpu::Stage::fragment, fs.spirv = kFlatFrag, fs.uniform_buffers = kTint;
    const ShaderStage stages[] = {{&vs, nullptr}, {&fs, nullptr}};
    {
        PipelineOptions options;
        options.disk_cache = false;
        PipelineStore interrupted(dev.gpu, options, 0);
        static unsigned requests = 0;
        const auto create = std::exchange(vkCreateShaderModule,
            +[](VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule*) -> VkResult {
                ++requests;
                return VK_ERROR_DEVICE_LOST;
            });
        const auto program = std::async(std::launch::async, [&] { return interrupted.program(stages); }).get();
        const auto later = interrupted.program(stages);
        vkCreateShaderModule = create;
        expect(!program->valid && !later->valid && requests == 1 && interrupted.object_counts().modules == 0 &&
                   device_loss_reported(interrupted, "vkCreateShaderModule"),
               "shader device loss: report the failure without caching the missing module or building more stages");
        interrupted.shutdown(false);
    }
    for (const bool descriptor : {true, false}) {
        PipelineOptions options;
        options.disk_cache = false;
        PipelineStore interrupted(dev.gpu, options, 0);
        const auto create_set = vkCreateDescriptorSetLayout;
        const auto create_pipeline_layout = vkCreatePipelineLayout;
        if (descriptor)
            vkCreateDescriptorSetLayout =
                +[](VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout*) -> VkResult {
                    return VK_ERROR_DEVICE_LOST;
                };
        else
            vkCreatePipelineLayout =
                +[](VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout*) -> VkResult {
                    return VK_ERROR_DEVICE_LOST;
                };
        const auto program = std::async(std::launch::async, [&] { return interrupted.program(stages); }).get();
        vkCreateDescriptorSetLayout = create_set;
        vkCreatePipelineLayout = create_pipeline_layout;
        const auto later = interrupted.program(stages);
        expect(!program->valid && !later->valid &&
                   device_loss_reported(interrupted, descriptor ? "vkCreateDescriptorSetLayout" : "vkCreatePipelineLayout"),
               descriptor ? "descriptor device loss: report the failure and suppress the next program build"
                          : "layout device loss: report the failure and suppress the next program build");
        interrupted.shutdown(false);
    }
    {
        PipelineOptions options;
        options.disk_cache = false;
        options.prewarm = true;
        PipelineStore interrupted(dev.gpu, options, 0);
        const ProgramTemplate* program = interrupted.program(stages);
        expect(program && program->valid, "graphics device loss: program is ready before the failure");
        if (program && program->valid) {
            static std::atomic<unsigned> requests{0};
            const auto create = std::exchange(vkCreateGraphicsPipelines,
                +[](VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*,
                    const VkAllocationCallbacks*, VkPipeline*) -> VkResult {
                    requests.fetch_add(1, std::memory_order_relaxed);
                    return VK_ERROR_DEVICE_LOST;
                });
            PipelineKey key = blended_key(*program);
            interrupted.expect(*program, key);
            interrupted.wait_idle();
            expect(requests.load() == 1 && device_loss_reported(interrupted, "vkCreateGraphicsPipelines"),
                   "graphics device loss: the worker reports the failure to the renderer");
            key.color_formats[0] = VK_FORMAT_B8G8R8A8_UNORM;
            bool waiting;
            VkPipeline retired;
            expect(!interrupted.graphics(*program, key, waiting, retired, true) && requests.load() == 1,
                   "graphics device loss: later builds do not call the lost driver");
            vkCreateGraphicsPipelines = create;
        }
        interrupted.shutdown(false);
    }
    {
        // Code read only when it is wanted (ShaderInfo::late): compared with its hash first. Damaged, it never reaches the
        // driver; not to be read just now, it is tried again.
        struct Source final : nx::gpu::ShaderCodeSource {
            std::vector<uint32_t> words;
            nx::gpu::ShaderCode read() const override { return {words, {}}; }
        } source;
        PipelineOptions plain;
        plain.disk_cache = false, plain.prewarm = false;
        PipelineStore store(dev.gpu, plain, 0);
        const auto late = [&](nx::gpu::ShaderInfo& i) {
            const Hash128 h = stage_hash(fs);
            i.stage = fs.stage, i.uniform_buffers = fs.uniform_buffers, i.late = &source, i.kept_hash.set(h.lo, h.hi);
        };
        nx::gpu::ShaderInfo gone, whole;
        late(gone), late(whole);
        const ShaderStage first[] = {{&vs, nullptr}, {&gone, nullptr}}, again[] = {{&vs, nullptr}, {&whole, nullptr}};
        const ProgramTemplate* t = store.program(first);
        expect(t && !t->valid && t->again && checked_code(gone).state == CheckedCode::State::unreadable, "late code: unreadable, to be tried again");
        source.words.assign(std::begin(kFlatFrag), std::end(kFlatFrag));
        t = store.program(again);
        expect(t && t->valid && checked_code(whole).state == CheckedCode::State::good, "late code: whole once it can be read");
        // How far it reads into its uniform buffers is known of it as of code that is there from the first: unknown, every
        // copy for the card is of the whole buffer from the second start on, and no picture shows it.
        const auto& reach = t->reach[size_t(nx::gpu::Stage::fragment)];
        expect(reach.size() == 1 && reach[0].bytes == 16, "late code: how far it reads is known");
        source.words[source.words.size() / 2] ^= 0x100;
        PipelineStore other(dev.gpu, plain, 0);
        t = other.program(again);
        expect(t && !t->valid && !t->again && checked_code(whole).state == CheckedCode::State::damaged, "late code: damaged, never made a module");

        struct OnceMissing final : nx::gpu::ShaderCodeSource {
            mutable unsigned reads = 0;
            nx::gpu::ShaderCode read() const override {
                return {reads++ ? std::span<const uint32_t>(kFlatFrag) : std::span<const uint32_t>{}, {}};
            }
        } initially_missing;
        nx::gpu::ShaderInfo unhashed;
        unhashed.stage = fs.stage, unhashed.uniform_buffers = fs.uniform_buffers, unhashed.late = &initially_missing;
        expect(checked_code(unhashed).state == CheckedCode::State::unreadable,
               "late code: a missing read is retryable even before a hash is known");
        initially_missing.reads = 0;
        const ShaderStage unresolved[] = {{&vs, nullptr}, {&unhashed, nullptr}};
        PipelineStore restored(dev.gpu, plain, 0);
        t = restored.program(unresolved);
        expect(t && !t->valid && t->again && restored.object_counts().modules == 0 && initially_missing.reads == 1,
               "late code: a failed identity read cannot publish under the empty shader hash");
        t = restored.program(unresolved);
        const ShaderStage present[] = {{&vs, nullptr}, {&fs, nullptr}};
        expect(t && t->valid && t == restored.program(present) && restored.object_counts().modules == 2,
               "late code: the recovered shader shares the identity of the same resident code");
    }
    PipelineOptions o;
    const auto store_folder = folder / std::filesystem::path(u8"store-\u00e9-\u4fdd");
    o.folder = qilin::utf8_path(store_folder);
    o.prewarm = false;
    o.missing = MissingPipeline::wait;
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
        expect(commands == std::vector<uint32_t>({DynamicStates::kCommands - 4, 0, 1, 2, 1, 1}),
               "dynamic delta: merge equal stencil faces while preserving separate changes");
        const uint8_t* px = reference.data();
        expect(px[0] > 200 && px[1] < 10 && px[(kW - 1) * 4 + 1] > 150, "store: the quads drawn");
        expect(plain.save_now(), "store: save the first key to a Unicode path");
        const auto keys = only(store_folder, ".keys");
        const auto cache = only(store_folder, ".cache");
        std::vector<uint8_t> previous_cache, unchanged_cache;
        expect(read_file(cache, previous_cache), "store: read the complete saved driver cache");
        const auto cache_info = inspect_pipeline_file(cache);
        expect(cache_info.kind == PipelineFileInfo::Kind::driver_cache && cache_info.status == PipelineFileInfo::Status::valid &&
               cache_info.payload_bytes > 0 && cache_info.stored_bytes == previous_cache.size() &&
               cache_info.vendor == dev.gpu.properties.vendorID, "store: inspect recorded driver cache without asking Vulkan");
        test_cache_device_loss(dev.gpu, o, stages, cache, previous_cache);
        std::error_code removed;
        expect(std::filesystem::remove(keys, removed) && !removed, "store: remove the journal during the run");
        PipelineKey variant = key;
        variant.blend[0] = {1, 2, 2, 2, 2, 1, 1, 0xF};
        expect(plain.graphics(*t, variant, waiting, retired) != VK_NULL_HANDLE, "store: create a variant before cache saving");
        const auto getter = vkGetPipelineCacheData;
        incomplete_cache_reads = 0;
        vkGetPipelineCacheData = incomplete_cache_data;
        const bool incomplete = plain.save_now();
        vkGetPipelineCacheData = getter;
        expect(!incomplete && incomplete_cache_reads == 3 && read_file(cache, unchanged_cache) &&
               unchanged_cache == previous_cache, "store: incomplete cache reads keep the previous complete cache");
        expect(plain.save_now(), "store: a later save retries the driver cache");
        // The same again: nothing new for the disk.
        const auto long_ago = std::filesystem::last_write_time(cache) - std::chrono::hours(1);
        std::filesystem::last_write_time(cache, long_ago);
        if (PipelineStore restarted(dev.gpu, o, 0); true) {
            const ProgramTemplate* t2 = restarted.program(stages);
            expect(t2 && restarted.graphics(*t2, key, waiting, retired) && restarted.graphics(*t2, variant, waiting, retired) &&
                   restarted.save_now() && std::filesystem::last_write_time(cache) == long_ago,
               "store: pipelines that came from the cache file don't write it again");
        }
        std::vector<uint8_t> bytes;
        std::vector<KeyRecord> records;
        expect(read_file(keys, bytes) && decode_journal(bytes, plain.caps().bits(), records).header_ok &&
                   records.size() == 2,
               "store: the recovered journal includes both the earlier and later states");
        const auto journal = inspect_pipeline_file(keys);
        expect(journal.kind == PipelineFileInfo::Kind::journal && journal.status == PipelineFileInfo::Status::valid &&
               journal.valid_records == 2 && journal.dynamic_caps == plain.caps().bits(), "store: inspect pipeline journal contents");
        const auto truncated = store_folder / "truncated-copy";
        if (!bytes.empty()) {
            std::ofstream(truncated, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                           std::streamsize(bytes.size() - 1));
            const auto partial = inspect_pipeline_file(truncated);
            expect(partial.status == PipelineFileInfo::Status::damaged && partial.valid_records == 1 &&
                   partial.rejected_records == 1 && partial.valid_bytes < journal.valid_bytes,
                   "store: inspection reports the intact prefix of a truncated journal");
        }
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
            linked.wait_idle();  // the one built whole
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

        // In play (no program created lately, nothing being built for a load), a missing pipeline is queued first and
        // the closest one built draws meanwhile (blend factors may differ; which targets blend and which channels are
        // written may not); with nothing to stand in, the draw waits: never skipped.
        PipelineOptions co = o;
        co.missing = MissingPipeline::closest;
        co.folder = (folder / "store-closest").string();
        PipelineStore cs(dev.gpu, co, 0);
        const ProgramTemplate* ct = cs.program(stages);
        const PipelineKey a = blended_key(*ct);
        PipelineKey b = a, c = a;
        b.blend[0] = {1, 2, 2, 2, 2, 1, 1, 0xF};
        c.blend[0] = {0, 0, 0, 0, 0, 0, 0, 0xF};
        const VkPipeline pa = cs.graphics(*ct, a, waiting, retired);
        expect(pa && !waiting && cs.stats().gameplay_waits == 1, "closest: nothing of the program built: drawn, waiting");
        // (Unless a worker built its own first, as a loaded machine can: then that one, with no stand-in.)
        const VkPipeline pb0 = cs.graphics(*ct, b, waiting, retired);
        const uint64_t stood_in = cs.stats().substituted;
        expect(pb0 && !waiting && (pb0 == pa ? stood_in == 1 : stood_in == 0),
               "closest: other blend factors drawn with one built meanwhile");
        const VkPipeline pc = cs.graphics(*ct, c, waiting, retired);
        expect(pc && pc != pa && !waiting && cs.stats().gameplay_waits == 2,
               "closest: no stand-in that blends where it shouldn't: its own, waited for");
        cs.wait_idle();
        const VkPipeline pb = cs.graphics(*ct, b, waiting, retired);
        const PipelineStats cst = cs.stats();
        expect(pb && pb != pa && cst.waited == 2 && cst.skipped == 0, "closest: its own once built, and nothing skipped");
        // A draw that won't come again (into a 3D texture's slices) waits for its own pipeline, stand-in or not.
        PipelineKey m = a;
        m.blend[0] = {1, 1, 2, 1, 2, 1, 1, 0xF};
        const VkPipeline pm = cs.graphics(*ct, m, waiting, retired, true);
        expect(pm && !waiting && pm != pa && pm != pb && cs.stats().skipped == 0 && cs.stats().substituted == stood_in,
               "must: built and waited for, not skipped nor stood in for");
        if (dev.library) {
            PipelineOptions lo = co;
            lo.folder = (folder / "store-inline").string();
            PipelineStore ls(dev.gpu, lo, 1);
            const ProgramTemplate* lt = ls.program(stages);
            expect(ls.graphics(*lt, blended_key(*lt), waiting, retired) && !waiting,
                   "library: a program's first state is compiled (waited for: nothing to stand in)");
            ls.wait_idle();
            PipelineKey lb = blended_key(*lt);
            lb.blend[0] = {1, 2, 2, 2, 2, 1, 1, 0xF};
            const VkPipeline linked_now = ls.graphics(*lt, lb, waiting, retired);
            const PipelineStats lst = ls.stats();
            expect(linked_now && !waiting && lst.inline_links == 1 && lst.waited == 1,
                   "library: another state of a built program linked at once, no compile, no wait");
            std::printf("pipeline_test: library: a link made at the draw %.3f ms\n",
                        lst.inline_links ? lst.inline_links_ms / double(lst.inline_links) : 0.0);
        }

        // A layout the driver refuses fails that program alone (its draws skipped), on a worker as on the main
        // thread, and isn't kept: the next try for the same code makes it.
        PipelineOptions fo = o;
        fo.folder = (folder / "store-fail").string();
        PipelineStore fail(dev.gpu, fo, 0);
        fail.fail_layout(1);
        const ProgramTemplate* refused = fail.program(stages);
        expect(refused && !refused->valid && fail.stats().failed == 1, "layout failure: the program invalid, counted");
        fail.fail_layout(3);  // the pipeline layout, after the two set layouts (the buffers', and one for the empty sets)
        const ProgramTemplate* on_worker = nullptr;
        std::thread worker([&] { on_worker = fail.program(stages); });
        worker.join();
        expect(on_worker && !on_worker->valid && fail.stats().failed == 2,
               "layout failure: on another thread, that program only, and the process goes on");
        const ProgramTemplate* again = fail.program(stages);
        expect(again && again->valid && again != refused && fail.program(stages) == again,
               "layout failure: not kept; made at the next try");
        expect(fail.graphics(*again, blended_key(*again), waiting, retired) != VK_NULL_HANDLE,
               "layout failure: the program draws once made");
        // A pipeline refused for want of memory is built again a few seconds on, and no draw waits for it.
        PipelineKey other = blended_key(*again);
        other.samples = VK_SAMPLE_COUNT_4_BIT;
        fail.fail_layout(1);
        expect(fail.graphics(*again, other, waiting, retired) == VK_NULL_HANDLE && !waiting,
               "pipeline without memory: its draw is skipped");
        VkPipeline later = VK_NULL_HANDLE;
        for (int frame = 0; frame < 400 && !later; ++frame) {
            fail.end_frame();
            later = fail.graphics(*again, other, waiting, retired);
            if (!later && waiting) fail.wait_idle();
        }
        expect(later != VK_NULL_HANDLE, "pipeline without memory: made again later");
    }

    {
        PipelineOptions warm = o;
        warm.prewarm = true;
        warm.manifest = false;
        PipelineStore partial(dev.gpu, warm, 0);
        const PipelineStore::KeyedStage pack[] = {{nx::gpu::ShaderKey{1}, &vs}};
        partial.prebuild_now(pack);
        expect(partial.stats().record_loaded == 2 && partial.stats().prebuild_jobs == 0,
               "partial shader pack: the journal is loaded but its fragment stage is missing");
        const ShaderStage incomplete[] = {stages[0], stages[1], {}};
        partial.announce(incomplete);
        expect(partial.stats().programs_new == 0 && !partial.program(incomplete)->valid,
               "an incomplete binding does not reserve the signature of its known stages");
        partial.announce(stages);
        partial.wait_idle();
        expect(partial.stats().built_at_load == 2 && partial.stats().graphics == 2,
               "partial shader pack: the game supplies the missing stage and both recorded states prewarm");
    }

    {
        PipelineOptions warm = o;
        warm.folder = (folder / "misplaced-stage").string();
        warm.prewarm = true;
        PipelineStore store(dev.gpu, warm, 0);
        const nx::gpu::ShaderKey vertex{1}, fragment{2};
        const PipelineStore::KeyedStage pack[] = {{vertex, &vs}, {fragment, &fs}};
        Manifest m;
        m.programs.resize(1);
        m.programs[0][size_t(nx::gpu::Stage::vertex)] = fragment;
        m.programs[0][size_t(nx::gpu::Stage::fragment)] = vertex;
        m.states.resize(1);
        m.draws.emplace_back(0, 0);
        store.use_manifest(std::move(m));
        store.prebuild_now(pack);
        expect(store.stats().manifest_resolved == 0 && store.stats().prebuild_jobs == 0,
               "prebuild: matching shader keys in the wrong stage slots do not resolve a draw");
    }

    {
        const auto keys = only(store_folder, ".keys");
        std::vector<uint8_t> bytes;
        std::vector<KeyRecord> records;
        PipelineStore snapshot(dev.gpu, o, 0);
        const auto caps = snapshot.caps().bits();
        const bool loaded = read_file(keys, bytes) && decode_journal(bytes, caps, records).header_ok && records.size() == 2;
        expect(loaded, "store: original states available for compaction");
        if (loaded) {
            const std::string duplicates = encode_journal_header(caps) + encode_record(records[0]) +
                                           encode_record(records[0]) + encode_record(records[1]);
            const auto original = bytes;
            {
                std::ofstream output(keys, std::ios::binary | std::ios::trunc);
                output << duplicates;
            }
            PipelineStore compact(dev.gpu, o, 0);
            expect(compact.stats().record_loaded == 2 && compact.save_now(), "store: duplicates trigger journal compaction");
            expect(read_file(keys, bytes) && bytes == original, "store: compaction preserves the order and bytes of unique states");
        }
    }

    // pipeline_stats() and pipeline_prebuild() from another thread while attached stores are destroyed: never into
    // one being torn down (a use after free under ASan, a race under TSan, without the attach lock).
    {
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> calls{0};
        std::thread reader([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)pipeline_prebuild();
                (void)pipeline_stats();
                calls.fetch_add(1, std::memory_order_relaxed);
            }
        });
        PipelineOptions ao = o;
        ao.disk_cache = false;
        for (int k = 0; k < 16; ++k) {
            auto store = std::make_unique<PipelineStore>(dev.gpu, ao, 0);
            attach_store(store.get());
            const uint64_t seen = calls.load();
            while (calls.load() < seen + 2) std::this_thread::yield();  // the reader inside this one
            store.reset();
        }
        stop = true;
        reader.join();
        expect(calls.load() > 0 && pipeline_stats().frames == 0, "attached store: gone with its store, safely");
    }
    dev.destroy();

    // A device that sets blend state and vertex input per draw: one pipeline for every blend state, drawing what a
    // pipeline with the state compiled in draws.
    toad_test::OwnDevice dd;
    if (!dd.create(true, true) || !dd.dynamic) {
        std::puts("pipeline_test: no device with the extended dynamic states: those tests skipped");
        dd.destroy();
        return;
    }
    {
        Offscreen off(dd.gpu);
        std::vector<uint32_t> commands;
        PipelineOptions so = o;
        so.dynamic_state = false;
        so.folder = (folder / "store-static").string();
        PipelineStore fixed(dd.gpu, so, 0);
        PipelineOptions dop = o;
        dop.folder = (folder / "store-dynamic").string();
        PipelineStore dyn_store(dd.gpu, dop, 0);
        const DynamicCaps caps = dyn_store.caps();
        expect(caps.blend && caps.vertex_input && caps.alpha_to_coverage && !fixed.caps().blend,
               "dynamic: the device's dynamic states in use (and not when turned off)");
        const ProgramTemplate* ft = fixed.program(stages);
        const ProgramTemplate* dt = dyn_store.program(stages);
        bool waiting = false;
        VkPipeline retired = VK_NULL_HANDLE;
        PipelineKey full_a = blended_key(*dt), full_b = full_a;
        full_b.blend[0] = {1, 2, 2, 2, 2, 1, 1, 0x7};
        full_b.attribs[1].offset = 16;  // (the same layout, set per draw)
        DynamicStates plain_dyn, dyn(caps);
        const auto ref_a = off.draw(*ft, fixed.graphics(*ft, full_a, waiting, retired), plain_dyn, commands);
        const auto ref_b = off.draw(*ft, fixed.graphics(*ft, full_b, waiting, retired), plain_dyn, commands);
        commands.clear();
        fixed.wait_idle();
        create_graphics = vkCreateGraphicsPipelines;
        vkCreateGraphicsPipelines = count_alpha_dynamic;
        const VkPipeline one = dyn_store.graphics(*dt, canonical(full_a, caps), waiting, retired);
        dyn_store.wait_idle();
        vkCreateGraphicsPipelines = create_graphics;
        expect(alpha_dynamic_entries.load() == 1, "dynamic: a complete pipeline lists alpha-to-coverage once");
        const auto px_a = off.draw(*dt, one, dyn, commands, &full_a);
        expect(commands == std::vector<uint32_t>({caps.commands() - 4, 0, 1, 2, 1, 1}),
               "dynamic delta: stencil merging also works with optional device states");
        const auto px_b = off.draw(*dt, dyn_store.graphics(*dt, canonical(full_b, caps), waiting, retired), dyn,
                                   commands, &full_b);
        expect(px_a == ref_a && px_b == ref_b && ref_a != ref_b,
               "dynamic: blend state set per draw draws what it does compiled in");
        expect(dyn_store.stats().graphics == 1 && fixed.stats().graphics == 2,
               "dynamic: one pipeline for both blend states");
        if (dd.library) {
            PipelineOptions lo = dop;
            lo.folder = (folder / "store-dynamic-library").string();
            PipelineStore linked(dd.gpu, lo, 1);
            const ProgramTemplate* lt = linked.program(stages);
            const auto lpx = off.draw(*lt, linked.graphics(*lt, canonical(full_b, caps), waiting, retired), dyn,
                                      commands, &full_b);
            expect(lpx == ref_b, "dynamic: linked from libraries, the same pixels");
            linked.wait_idle();
        }
    }
    dd.destroy();
}

// ---- 4. the renderer --------------------------------------------------------------------------------------------

constexpr uint32_t kRgba8 = 0x25, kRgba32f = 0x2e;
constexpr TextureId kWindow = 0x1000, kSide = 0x2000;
constexpr ProgramId kFlat = 1;
constexpr int kStates = 64;
// Without dynamic blend state: one pipeline per blended state, and one for all the opaque draws (a target that doesn't
// blend has no blend factors in the key).
constexpr uint64_t kPipelines = kStates + 1;

// A shader pack's record (the layout tools/gpu/shader_xlate writes) and the pack.
std::vector<uint32_t> pack_record(nx::gpu::Stage stage, uint32_t input_mask, uint32_t outputs,
                                  std::span<const nx::gpu::UniformBuffer> ubs, const std::vector<uint32_t>& spirv) {
    std::vector<uint32_t> w = {uint32_t(stage), 0, 0, 0, 0, 0, outputs, 0, input_mask, 0, 0, 0, 0, 0, 0, 0,
                               uint32_t(ubs.size()), 0, 0, 0, uint32_t(spirv.size())};
    for (const nx::gpu::UniformBuffer& u : ubs) w.insert(w.end(), {u.set, u.binding, u.slot, u.flags});
    w.insert(w.end(), spirv.begin(), spirv.end());
    return w;
}

std::vector<uint8_t> make_pack(const std::map<nx::gpu::ShaderKey, std::vector<uint32_t>>& records) {
    std::vector<uint8_t> out = {'T', 'O', 'A', 'D', 'S', 'P', 'V', '1'};
    auto put = [&](const auto& v) {
        const auto* b = reinterpret_cast<const uint8_t*>(&v);
        out.insert(out.end(), b, b + sizeof v);
    };
    put(uint32_t(1)), put(uint32_t(records.size())), put(uint64_t(0));
    std::vector<std::pair<uint64_t, uint32_t>> where;
    for (const auto& [key, words] : records) {
        while (out.size() % 8) out.push_back(0);
        where.emplace_back(out.size(), uint32_t(words.size() * 4));
        const auto* b = reinterpret_cast<const uint8_t*>(words.data());
        out.insert(out.end(), b, b + words.size() * 4);
    }
    while (out.size() % 8) out.push_back(0);
    const uint64_t index = out.size();
    std::memcpy(out.data() + 16, &index, 8);
    size_t k = 0;
    for (const auto& [key, words] : records) {
        out.insert(out.end(), key.begin(), key.end());
        put(where[k].first), put(where[k].second), put(uint32_t(0));
        ++k;
    }
    return out;
}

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
    const nx::gpu::ShaderInfo* pack_vs = nullptr;  // the same stages from a shader pack, when set
    const nx::gpu::ShaderInfo* pack_fs = nullptr;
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
        const ShaderStage stages[] = {{pack_vs ? pack_vs : &vs, nullptr}, {pack_fs ? pack_fs : &fs, nullptr}};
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
    auto incomplete = [] {
        const PipelineStats s = pipeline_stats();
        return s.skipped + s.substituted;
    };
    for (uint64_t before = incomplete(); r.frames < 100; ++r.frames) {
        if (o.missing != MissingPipeline::wait) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        r.steady_ms = scene.frame();
        const uint64_t now = incomplete();
        if (now == before) break;  // a frame with every draw drawn with its own pipeline
        before = now;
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
                "%.2f), waited %llu, skipped %llu, stood in %llu, linked at once %llu, prewarmed %llu, cache in %llu "
                "bytes (%.2f ms), records %llu+%llu, dynamic %llu recorded / %llu left out; %s (libraries %llu, links "
                "%llu, optimized %llu), dynamic states %#x, pixels %016llx\n",
                what, r.first_ms, r.steady_ms, r.frames, static_cast<unsigned long long>(s.graphics), s.graphics_ms,
                s.slowest_ms, static_cast<unsigned long long>(s.waited), static_cast<unsigned long long>(s.skipped),
                static_cast<unsigned long long>(s.substituted), static_cast<unsigned long long>(s.inline_links),
                static_cast<unsigned long long>(s.prewarmed), static_cast<unsigned long long>(s.cache_loaded_bytes),
                s.cache_load_ms, static_cast<unsigned long long>(s.record_loaded),
                static_cast<unsigned long long>(s.recorded), static_cast<unsigned long long>(s.dynamic_recorded),
                static_cast<unsigned long long>(s.dynamic_skipped), s.library ? "library" : "whole pipelines",
                static_cast<unsigned long long>(s.libraries), static_cast<unsigned long long>(s.links),
                static_cast<unsigned long long>(s.optimized), s.dynamic_caps,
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
    // The path before the store learned not to wait (the reference): every draw waits for its pipeline, no state
    // set per draw beyond Vulkan 1.3's.
    PipelineOptions none;
    none.disk_cache = false;
    none.missing = MissingPipeline::wait;
    none.dynamic_state = false;
    none.progress_bar = false;
    PipelineOptions disk = none;
    disk.disk_cache = true;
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
    // The first draw waits for its own; those of the rest of the commands are asked for then, each once and none
    // that no draw wants, and built beside it.
    expect(cold.stats.graphics == kPipelines && cold.stats.waited >= 1 && cold.stats.looked_ahead == kPipelines - 1,
           "renderer: the first draw's pipeline waited for, exactly the other draws' built meanwhile");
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
    // (On a busy computer the workers can have every library ready before the first draw: linked there, none to skip.)
    expect(skipped.stats.waited == 0 && (skipped.stats.skipped > 0 || skipped.stats.inline_links > 0),
           "renderer: skip mode never waited, and skipped what was not ready");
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
        const JournalRead j = decode_journal(k, 0, recs);
        expect(j.header_ok && j.dropped == 0 && recs.size() == kPipelines,
               "renderer: the record written whole again");
        const Run healed = run(display, scene, disk, true);
        expect(!healed.stats.cache_rejected && healed.stats.cache_loaded_bytes > 0 && healed.pixels == cold.pixels,
               "renderer: the cache written whole again");
    }

    // Each kind of device, cold (no cache, shaders the driver hasn't seen): never a wait, and the picture the
    // reference path draws once every pipeline is in.
    struct Class {
        const char* name;
        bool dynamic, library;
    };
    static constexpr Class kClasses[] = {{"dynamic states and library", true, true},
                                         {"dynamic states, no library", true, false},
                                         {"library, Vulkan 1.3's dynamic states", false, true},
                                         {"Vulkan 1.3 only", false, false}};
    uint32_t n = 20;
    for (const Class& c : kClasses) {
        const Scene cold_scene(nonce + n++);
        PipelineOptions co = none;
        co.missing = MissingPipeline::closest;
        co.dynamic_state = c.dynamic, co.pipeline_library = c.library;
        const Run got = run(display, cold_scene, co, false);
        const Run ref = run(display, cold_scene, none, false);
        const std::string what = std::string("cold, ") + c.name;
        report(what.c_str(), got);
        expect(got.stats.skipped == 0 && got.stats.gameplay_waits == 0 && got.frames == 1,
               "renderer: every device class: nothing skipped, the waits while the program loads, none in play");
        expect(got.pixels == ref.pixels, "renderer: every device class draws the reference picture");
        // The same draws in play (no load to wait behind): a stand-in or, with none, a wait; never a skipped draw.
        const Scene play_scene(nonce + n++);
        PipelineOptions po = co;
        po.load_frames = 0;
        const Run play = run(display, play_scene, po, false);
        const Run play_ref = run(display, play_scene, none, false);
        report((std::string("in play, ") + c.name).c_str(), play);
        expect(play.stats.skipped == 0 && play.pixels == play_ref.pixels,
               "renderer: in play, nothing skipped, the reference picture");
    }

    // A cold install with the pipeline manifest: a run recording it (the shader pack names the stages), then each kind
    // of device building it ahead: every draw of the first frame drawn, none waiting, the reference picture.
    {
        Scene recorded(nonce + 40), unseen(nonce + 41);
        nx::gpu::ShaderKey skeys[4]{};
        for (uint8_t k = 0; k < 4; ++k) skeys[k][0] = uint8_t(0x10 + k), skeys[k][15] = uint8_t(nonce);
        std::map<nx::gpu::ShaderKey, std::vector<uint32_t>> records;
        records[skeys[0]] = pack_record(nx::gpu::Stage::vertex, 3, 0, {}, recorded.vert);
        records[skeys[1]] = pack_record(nx::gpu::Stage::fragment, 0, 0xF, kTint, recorded.frag);
        records[skeys[2]] = pack_record(nx::gpu::Stage::vertex, 3, 0, {}, unseen.vert);
        records[skeys[3]] = pack_record(nx::gpu::Stage::fragment, 0, 0xF, kTint, unseen.frag);
        auto pack = nx::gpu::ShaderPack::from_bytes(make_pack(records));
        expect(pack.has_value(), "manifest: the test's shader pack");
        if (!pack) return;
        recorded.pack_vs = *pack->find(skeys[0]), recorded.pack_fs = *pack->find(skeys[1]);
        unseen.pack_vs = *pack->find(skeys[2]), unseen.pack_fs = *pack->find(skeys[3]);
        use_shader_pack(&*pack);

        const auto file = folder / std::filesystem::path(u8"game-\u4fdd.manifest");
        PipelineOptions rec = none;
        rec.manifest_out = qilin::utf8_path(file);
        const Run reference = run(display, recorded, rec, false);
        Manifest m;
        std::vector<uint8_t> bytes;
        std::string error;
        expect(read_file(file, bytes) &&
                   parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, m, error) &&
                   m.programs.size() == 1 && m.draws.size() >= kPipelines,
               "manifest: recorded by a run (one program, its states)");
        const Run rerun = run(display, recorded, rec, false);  // the same states again: nothing new
        Manifest m2;
        read_file(file, bytes);
        parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, m2, error);
        expect(m2.draws.size() == m.draws.size() && rerun.pixels == reference.pixels, "manifest: merged, not repeated");
        // A program the game's archives pair but no run drew.
        std::string text(bytes.begin(), bytes.end());
        text += "p " + nx::gpu::to_hex(skeys[2]) + " - - - " + nx::gpu::to_hex(skeys[3]) + "\n";
        std::ofstream(file, std::ios::binary) << text;
        std::printf("pipeline_test: manifest: %zu states of %zu draws, %llu bytes\n", m.states.size(),
                    m.draws.size(), static_cast<unsigned long long>(text.size()));

        for (const Class& c : kClasses) {
            PipelineOptions pre = none;
            pre.missing = MissingPipeline::closest;
            pre.dynamic_state = c.dynamic, pre.pipeline_library = c.library;
            pre.manifest_file = qilin::utf8_path(file);
            pre.progress_bar = false;
            pre.prebuild_threads = 64;
            pre.unseen = true;
            const Run got = run(display, recorded, pre, true);
            const std::string what = std::string("built ahead, ") + c.name;
            report(what.c_str(), got);
            std::printf("pipeline_test:   prebuild %llu jobs in %.1f ms; manifest %llu of %llu resolved, %llu unseen\n",
                        static_cast<unsigned long long>(got.stats.prebuild_jobs), got.stats.prebuild_ms,
                        static_cast<unsigned long long>(got.stats.manifest_resolved),
                        static_cast<unsigned long long>(got.stats.manifest_states),
                        static_cast<unsigned long long>(got.stats.unseen_built));
            expect(got.stats.prebuild_jobs > 0 &&
                       got.stats.prebuild_threads == std::min<uint64_t>(pre.prebuild_threads, got.stats.prebuild_jobs),
                   "prebuild workers use the lower of the configured limit and the number of jobs");
            expect(got.stats.manifest_resolved == m.draws.size() && got.stats.unseen_built == 1,
                   "manifest: every state resolved, the unseen program built in its likeliest state");
            expect(got.frames == 1 && got.stats.waited == 0 && got.stats.skipped == 0 && got.stats.substituted == 0,
                   "manifest: built ahead, the first frame draws everything, nothing waits");
            expect(got.pixels == reference.pixels, "manifest: built ahead, the reference picture");
            const Run other = run(display, unseen, pre, true);
            expect(other.stats.skipped == 0 && other.stats.gameplay_waits == 0,
                   "manifest: a program no run drew, built ahead: nothing skipped, no wait in play");
            // Without building every program ahead: the one no run drew is built at its first draw, which comes while
            // the game is still loading (it just created the program) and so waits for it.
            PipelineOptions at_load = pre;
            at_load.unseen = false;
            const Run loaded = run(display, unseen, at_load, true);
            const Run loaded_ref = run(display, unseen, none, false);
            {  // the same program made again (the game does, constantly): not a load, nothing to build
                set_pipeline_options(at_load);
                attach(display);
                unseen.create();
                unseen.create();
                pump();
                const PipelineStats remade = pipeline_stats();
                expect(remade.programs_created == 2 && remade.programs_new == 1,
                       "programs: made again with the same stages, not a new load");
                detach();
            }
            report((std::string("built at its first draw, ") + c.name).c_str(), loaded);
            expect(loaded.stats.waited > 0 && loaded.stats.built_at_load == 0 && loaded.stats.programs_new == 1 &&
                       loaded.stats.unseen_built == 0,
                   "manifest: a program no run drew waits at its first draw while loading, nothing else ahead of it");
            expect(loaded.stats.skipped == 0 && loaded.stats.gameplay_waits == 0 && loaded.frames == 1 &&
                       loaded.pixels == loaded_ref.pixels,
                   "manifest: built at its first draw, nothing skipped, no wait in play, the reference picture");
        }

        // The program no run drew: compiled into the driver's cache in play, or its shaders built as a course loads, so that
        // its first draw only links. (Where the device has the library with fast links; else nothing, and nothing breaks.)
        PipelineOptions ready = none;
        ready.missing = MissingPipeline::closest;
        ready.dynamic_state = true;
        ready.manifest_file = qilin::utf8_path(file);
        const Run plain = run(display, unseen, none, false);
        for (const bool course : {false, true}) {
            ready.quietly = !course;
            ready.load_frames = course ? 1000000 : 1;  // (a load without an end)
            set_pipeline_options(ready);
            attach(display);
            if (!course) unseen.create();  // (the quiet building takes what the boot made; the same id: replaced at once)
            recorded.create();
            pump();
            wait_pipelines();
            const bool library = pipeline_stats().library;
            for (int k = 0; k < 125; ++k) recorded.frame();
            if (course) {
                expect(pipeline_stats().undrawn_built == 0, "undrawn programs: left alone while the game loads");
                unseen.create();
                pump();
                wait_pipelines();
            } else {
                for (int k = 0; k < 1000 && library && !pipeline_stats().undrawn_built; ++k) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    recorded.frame();
                }
                unseen.create();
                pump();
            }
            const PipelineStats before = pipeline_stats();
            unseen.frame();
            unseen.frame();
            const std::vector<uint8_t> pixels = display.read_back();
            const PipelineStats after = pipeline_stats();
            detach();
            std::printf("pipeline_test: undrawn programs, %s: %llu made ready, then waited %llu, skipped %llu, linked at once %llu\n",
                        course ? "as a course loads" : "in play", static_cast<unsigned long long>(before.undrawn_built),
                        static_cast<unsigned long long>(after.waited - before.waited),
                        static_cast<unsigned long long>(after.skipped - before.skipped),
                        static_cast<unsigned long long>(after.inline_links - before.inline_links));
            if (library && !course) expect(before.undrawn_built == 1 && after.skipped == before.skipped, "undrawn programs: compiled in play");
            if (library && course)
                expect(before.undrawn_built == 1 && after.waited == before.waited && after.skipped == before.skipped &&
                           after.inline_links > before.inline_links,
                       "undrawn programs: made ready, the first draw links at once");
            expect(pixels == plain.pixels, "undrawn programs: the reference picture");
        }

        // What this machine drew, kept apart from the record of its keys: another version's record is of no use, this is.
        PipelineOptions mine = none;
        mine.disk_cache = true;
        mine.folder = qilin::utf8_path(folder / "drawn");
        mine.manifest = false;
        mine.undrawn = false;
        const auto kept = folder / "drawn" / "drawn.manifest";
        run(display, recorded, mine, true);
        Manifest own;
        expect(read_file(kept, bytes) && parse_drawn({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, own) &&
                   own.programs.size() == 1 && own.draws.size() >= kPipelines && own.draws.size() <= m.draws.size(),
               "drawn.manifest: the states this machine drew");
        const auto forget_keys = [&] {
            std::error_code ec;
            std::filesystem::remove(only(folder / "drawn", ".keys"), ec);
            std::filesystem::remove(only(folder / "drawn", ".cache"), ec);
        };
        forget_keys();
        const Run updated = run(display, recorded, mine, true);
        expect(updated.stats.record_loaded == 0 && updated.stats.manifest_resolved == own.draws.size() && updated.stats.waited == 0 &&
                   updated.pixels == reference.pixels,
               "drawn.manifest: built ahead without the record, nothing waits");
        std::vector<uint8_t> after_again;
        read_file(kept, after_again);
        expect(after_again == bytes, "drawn.manifest: nothing new, the same file");
        // Cut short, or a letter changed: not used, and written whole again.
        for (const bool cut : {true, false}) {
            std::vector<uint8_t> bad = bytes;
            if (cut) bad.resize(bad.size() * 2 / 3);
            else bad[bad.size() / 2] ^= 1;
            std::ofstream(kept, std::ios::binary).write(reinterpret_cast<const char*>(bad.data()), std::streamsize(bad.size()));
            forget_keys();
            const Run hurt = run(display, recorded, mine, true);
            Manifest mended;
            expect(hurt.stats.manifest_resolved == 0 && hurt.stats.waited > 0 && hurt.pixels == reference.pixels,
                   "drawn.manifest: a damaged one isn't used");
            expect(read_file(kept, after_again) &&
                       parse_drawn({reinterpret_cast<const char*>(after_again.data()), after_again.size()}, mended) &&
                       mended.draws.size() == own.draws.size(),
                   "drawn.manifest: a damaged one is written whole again");
        }
        use_shader_pack(nullptr);
    }

    // Draws with an alpha test ask for another fragment shader than those without: the manifest says which.
    {
        Scene tested(nonce + 60);
        tested.frag = toad_test::with_nonce(kAlphaTestFrag, std::size(kAlphaTestFrag), nonce + 60);
        for (Command& c : tested.commands)
            if (auto* const s = std::get_if<SetColorState>(&c); s && s->blend_enable) s->alpha_func = 5;  // GREATER than 0
        nx::gpu::ShaderKey vkey{}, fkey{};
        vkey[0] = 0x20, fkey[0] = 0x21, vkey[15] = fkey[15] = uint8_t(nonce);
        std::map<nx::gpu::ShaderKey, std::vector<uint32_t>> records;
        records[vkey] = pack_record(nx::gpu::Stage::vertex, 3, 0, {}, tested.vert);
        records[fkey] = pack_record(nx::gpu::Stage::fragment, 0, 0xF, {}, tested.frag);
        records[fkey][1] = nx::gpu::kHasAlphaTest;
        const auto pack = nx::gpu::ShaderPack::from_bytes(make_pack(records));
        expect(pack.has_value(), "alpha test: the test's shader pack");
        if (!pack) return;
        tested.pack_vs = *pack->find(vkey), tested.pack_fs = *pack->find(fkey);
        use_shader_pack(&*pack);
        const auto file = folder / "tested.manifest";
        PipelineOptions rec = none;
        rec.manifest_out = qilin::utf8_path(file);
        const Run reference = run(display, tested, rec, false);
        std::vector<uint8_t> bytes;
        Manifest m;
        std::string error;
        expect(read_file(file, bytes) && parse_manifest({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, m, error),
               "alpha test: the manifest recorded");
        const auto late = std::ranges::count_if(m.states, [](const PipelineDesc& d) { return d.late_tests == 1; });
        expect(late > 0 && size_t(late) < m.states.size(), "alpha test: recorded with the states that have one, and only those");
        const auto missing = [](const PipelineStats& s) { return s.waited + s.skipped + s.substituted + s.inline_links; };
        for (const Class& c : kClasses) {
            PipelineOptions pre = none;
            pre.missing = MissingPipeline::closest;
            pre.dynamic_state = c.dynamic, pre.pipeline_library = c.library;
            pre.manifest_file = qilin::utf8_path(file);
            const Run got = run(display, tested, pre, true);
            expect(got.stats.manifest_resolved == m.draws.size() && missing(got.stats) == 0,
                   "alpha test: every draw finds the pipeline built ahead");
            expect(got.pixels == reference.pixels, "alpha test: built ahead, the reference picture");
        }
        // As manifests were before they told: still read, and those draws build theirs when they come.
        std::string old(bytes.begin(), bytes.end());
        for (size_t at; (at = old.find(" lt=1")) != std::string::npos;) old.erase(at, 5);
        const auto before = folder / "before.manifest";
        std::ofstream(before, std::ios::binary) << old;
        PipelineOptions pre = none;
        pre.missing = MissingPipeline::closest;
        pre.manifest_file = qilin::utf8_path(before);
        const Run got = run(display, tested, pre, true);
        expect(got.stats.manifest_resolved == m.draws.size() && missing(got.stats) > 0 && got.pixels == reference.pixels,
               "alpha test: a manifest that doesn't tell is read all the same");
        use_shader_pack(nullptr);
    }
}

// A crash prints where it happened (the test runs in parallel with others in CI, and a rare crash needs a stack).
#if defined(_WIN32)
// The calling thread's stack, symbolized; with `stack_top` (a crash's stack pointer), also the code addresses on
// the stack from there.
void print_stack(uintptr_t stack_top) {
    // Symbols from the program's PDB where there is one (dbghelp, loaded only now).
    struct Symbol {
        ULONG SizeOfStruct, TypeIndex;
        ULONG64 Reserved[2];
        ULONG Index, Size;
        ULONG64 ModBase;
        ULONG Flags;
        ULONG64 Value, Address;
        ULONG Register, Scope, Tag, NameLen, MaxNameLen;
        CHAR Name[256];
    };
    using SymInit = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
    using SymFrom = BOOL(WINAPI*)(HANDLE, DWORD64, DWORD64*, Symbol*);
    const HMODULE help = LoadLibraryA("dbghelp.dll");
    SymInit init = nullptr;
    SymFrom from = nullptr;
    if (help) {
        const FARPROC i = GetProcAddress(help, "SymInitialize"), f = GetProcAddress(help, "SymFromAddr");
        static_assert(sizeof init == sizeof i && sizeof from == sizeof f);
        std::memcpy(&init, &i, sizeof init);  // (no cast between unrelated function types)
        std::memcpy(&from, &f, sizeof from);
        char folder[MAX_PATH] = "";  // the program's own folder, where its PDB is
        if (const DWORD len = GetModuleFileNameA(nullptr, folder, MAX_PATH); len && len < MAX_PATH)
            if (char* slash = std::strrchr(folder, '\\')) *slash = 0;
        if (!init || !init(GetCurrentProcess(), folder[0] ? folder : nullptr, TRUE)) from = nullptr;
    }
    const auto print = [&](const char* tag, unsigned k, void* at) {
        HMODULE mod = nullptr;
        char path[MAX_PATH] = "?";
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCSTR>(at), &mod))
            return false;
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* name = std::strrchr(path, '\\') ? std::strrchr(path, '\\') + 1 : path;
        Symbol sym{};
        sym.SizeOfStruct = (offsetof(Symbol, Name) + 1 + 7) / 8 * 8;  // sizeof(SYMBOL_INFO): Name[1], padded
        sym.MaxNameLen = sizeof sym.Name;
        DWORD64 off = 0;
        if (from && from(GetCurrentProcess(), reinterpret_cast<DWORD64>(at), &off, &sym))
            std::fprintf(stderr, "pipeline_test:   %s%u %s!%s+%#llx\n", tag, k, name, sym.Name,
                         static_cast<unsigned long long>(off));
        else
            std::fprintf(stderr, "pipeline_test:   %s%u %s+%#llx\n", tag, k, name,
                         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(at) -
                                                         reinterpret_cast<uintptr_t>(mod)));
        return true;
    };
    void* frames[48];
    const USHORT n = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    for (USHORT k = 0; k < n; ++k) print("#", k, frames[k]);
    // A jump to nowhere (a null function) leaves nothing to unwind from: the code addresses on its stack instead,
    // the caller's return address first.
    const auto* stack = reinterpret_cast<void* const*>(stack_top);
    for (unsigned k = 0, shown = 0; stack && k < 256 && shown < 24; ++k)
        if (print("stack ", k, stack[k])) ++shown;
    std::fflush(stderr);
}

LONG WINAPI print_crash(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    std::fprintf(stderr, "pipeline_test: crashed, exception %08lx at %p (thread %lu)\n", r.ExceptionCode,
                 r.ExceptionAddress, GetCurrentThreadId());
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2)
        std::fprintf(stderr, "pipeline_test:   %s %p\n", r.ExceptionInformation[0] ? "writing" : "reading",
                     reinterpret_cast<void*>(r.ExceptionInformation[1]));
#if defined(_M_X64) || defined(__x86_64__)
    print_stack(uintptr_t(e->ContextRecord->Rsp));
#else
    print_stack(0);
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

// std::terminate and abort() end the program without an exception the filter sees: their stack too.
[[noreturn]] void print_terminate() {
    std::fprintf(stderr, "pipeline_test: std::terminate (thread %lu)", GetCurrentThreadId());
    if (const std::exception_ptr ex = std::current_exception()) try {
            std::rethrow_exception(ex);
        } catch (const std::exception& x) {
            std::fprintf(stderr, ": %s", x.what());
        } catch (...) {
            std::fprintf(stderr, ": an exception");
        }
    std::fputc('\n', stderr);
    print_stack(0);
    std::_Exit(3);
}

void print_abort(int) {
    std::fprintf(stderr, "pipeline_test: abort() (thread %lu)\n", GetCurrentThreadId());
    print_stack(0);
    std::_Exit(3);
}

void catch_crashes() {
    SetUnhandledExceptionFilter(print_crash);
    std::set_terminate(print_terminate);
    std::signal(SIGABRT, print_abort);
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // what ran last is in the log, however the run ends
}
#elif __has_include(<execinfo.h>)
void print_crash(int sig) {
    static const char msg[] = "pipeline_test: crashed\n";
    [[maybe_unused]] const auto w = write(2, msg, sizeof msg - 1);
    void* frames[48];
    backtrace_symbols_fd(frames, backtrace(frames, 48), 2);
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
void catch_crashes() {
    std::signal(SIGSEGV, print_crash);
    std::signal(SIGBUS, print_crash);
    std::signal(SIGABRT, print_crash);
}
#else
void catch_crashes() {}
#endif

}  // namespace

// Without independentBlend all of a pipeline's colour targets have one blend state, those it has no image for too.
void test_one_blend() {
    TargetFormats targets;
    for (const size_t k : {1, 3}) targets.slots |= 1u << k, targets.formats[k] = VK_FORMAT_R8G8B8A8_UNORM;
    targets.formats[0] = targets.formats[2] = VK_FORMAT_R8G8B8A8_UNORM;
    targets.formats[8] = VK_FORMAT_D32_SFLOAT;
    PipelineDesc desc;
    desc.masks = 0x00007350;
    qilin::host::Gpu gpu;
    for (const bool each : {false, true}) {
        gpu.independent_blend = each;
        const PipelineKey key = make_key(desc, targets, 1, 2, 0, 0, gpu).key;
        bool same = true;
        for (size_t k = 0; k < 4; ++k) same = same && std::memcmp(&key.blend[k], &key.blend[1], sizeof key.blend[1]) == 0;
        expect(key.blend[1].mask == 5 && same == !each && !key.color_formats[0] && !key.color_formats[2] && !key.depth_format,
               "key: one blend state for all targets, empty ones too");
        for (const uint32_t masks : {0x70u, 0x7000u}) {
            desc.masks = masks;
            const PipelineKey single_output = make_key(desc, targets, 1, 2, 0, 0xF0, gpu).key;
            uint32_t open_masks = 0;
            for (const uint32_t slot : {1u, 3u})
                if (single_output.blend[slot].mask) open_masks |= 1u << slot;
            expect(attachment_writes(masks, 0xF0, targets.slots, each) == open_masks,
                   "tile look-ahead: occupied attachments follow the pipeline's resolved write masks");
        }
        desc.masks = 0x00007350;
        auto with_depth = targets;
        with_depth.slots |= 1u << 8;
        expect(make_key(desc, with_depth, 1, 2, 0, 0, gpu).key.depth_format == VK_FORMAT_D32_SFLOAT,
               "key: the occupied depth slot enables its resolved format");
    }
}

void test_written_targets() {
    const auto expand = [](uint32_t slots, uint32_t channel) {
        uint32_t packed = 0;
        for (uint32_t k = 0; k < 8; ++k)
            if (slots >> k & 1) packed |= channel << (4 * k);
        return packed;
    };
    for (uint32_t masks = 0; masks < 256; ++masks) {
        for (uint32_t outputs = 0; outputs < 256; ++outputs) {
            const uint32_t expected = outputs ? masks & outputs : masks;
            if (written_targets(expand(masks, 8), expand(outputs, 1)) != expected) {
                expect(false, "tile look-ahead: independent channel and output nibbles map to the right targets");
                return;
            }
        }
    }
}

void test_dynamic_key_values() {
    constexpr uint32_t dummy_binding = 16;
    PipelineKey full{};
    full.blend[0].mask = 5;
    full.blend[2].mask = 15;
    full.attribs[31] = {VK_FORMAT_R32G32B32A32_SFLOAT, dummy_binding, 0};
    full.attribs[7] = {VK_FORMAT_R32_SFLOAT, 3, 12};
    full.binding_rates = 1u << 3;
    constexpr uint32_t colors = 5, inputs = (1u << 31) | (1u << 7);
    DynamicValues fixed;
    dynamic_from_key(full, {}, colors, inputs, fixed);
    expect(!fixed.color_count && !fixed.attrib_slots && !fixed.bindings && !fixed.instanced,
           "dynamic state: fixed values need no draw metadata");

    DynamicCaps caps;
    caps.blend = caps.vertex_input = true;
    DynamicValues dynamic;
    dynamic_from_key(full, caps, colors, inputs, dynamic);
    expect(dynamic.color_count == 3 && dynamic.blend[0].mask == 5 &&
           dynamic.blend[1].mask == 0 && dynamic.blend[2].mask == 15,
           "dynamic state: a color hole still occupies its Vulkan array location");
    expect(dynamic.attrib_slots == inputs && dynamic.bindings == ((1u << dummy_binding) | (1u << 3)) &&
           dynamic.attribs[31].binding == dummy_binding && dynamic.attribs[7].offset == 12 &&
           dynamic.attribs[6].format == 0 && dynamic.instanced == full.binding_rates,
           "dynamic state: sparse vertex input preserves high locations, the dummy binding and instancing");
}

void test_draw_state_cache() {
    DrawStateCache cache;
    const DrawStateCache::Key first{0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false};
    const auto key = [&](uint64_t state) { auto k = first; k.state = state; return k; };
    uint64_t evictions = 0;
    auto* const original = &cache.insert(first, &evictions);
    for (size_t i = 1; i < DrawStateCache::kCapacity; ++i) cache.insert(key(i), &evictions);
    DrawStateCache::LookupCounts counts;
    expect(cache.find(first, &counts) == original && counts.checks > 1 && counts.insertion_checks == 1,
           "draw cache: entries survive growth and a hit moves to the front");
    for (uint64_t i = DrawStateCache::kCapacity; i < DrawStateCache::kCapacity + 4; ++i) {
        cache.insert(key(i), &evictions);
        expect(cache.find(first) == original, "draw cache: new states preserve recently used entries");
    }
    expect(evictions == 4 && !cache.find(key(4)) && cache.find(first, &counts) == original && counts.checks == 1,
           "draw cache: capacity pressure evicts individual older entries outside the protected prefix");
    for (auto distinct : {DrawStateCache::Key{0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, false},
                          DrawStateCache::Key{0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false},
                          DrawStateCache::Key{0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, true}}) {
        expect(!cache.find(distinct), "draw cache: topology, clip mode and late tests qualify the state");
        auto* const entry = &cache.insert(distinct, nullptr);
        expect(cache.find(distinct) == entry && cache.find(first) == original,
               "draw cache: entries with the same state hash and different modes are distinct");
    }
    cache.clear();
    expect(!cache.find(first, &counts) && counts.checks == 0 && counts.insertion_checks == 0, "draw cache: explicit invalidation removes all entries");
}

void test_substitution_keys() {
    PipelineKey wanted;
    wanted.samples = VK_SAMPLE_COUNT_4_BIT;
    wanted.blend[0].enable = 1;
    wanted.blend[0].mask = 0xF;
    PipelineKey candidate = wanted;
    candidate.blend[0].src_rgb = 2;
    expect(substitution_distance(candidate, wanted) == 1u, "closest key: a different blend factor is still eligible");
    candidate.blend[0].mask = 0x7;
    expect(!substitution_distance(candidate, wanted), "closest key: a different write mask is ineligible");

    DynamicCaps dynamic;
    dynamic.vertex_input = true;
    for (auto mask : {&PipelineKey::vs_uint_inputs, &PipelineKey::vs_sint_inputs}) {
        candidate = wanted;
        candidate.*mask = 1;
        expect(!substitution_distance(canonical(candidate, dynamic), canonical(wanted, dynamic)),
               "closest key: dynamic vertex input still requires the same shader input variant");
    }
    PipelineKey integer_vertex = wanted;
    integer_vertex.vs_uint_inputs = 1;
    candidate = integer_vertex;
    candidate.vs_float_inputs = 1;
    expect(!substitution_distance(canonical(candidate, dynamic), canonical(integer_vertex, dynamic)),
           "closest key: vertex input conversion must match even with dynamic bindings");

    candidate = wanted;
    candidate.alpha_to_coverage = 1;
    expect(!substitution_distance(candidate, wanted), "closest key: a different static sample coverage is ineligible");
    dynamic.alpha_to_coverage = true;
    expect(substitution_distance(canonical(candidate, dynamic), canonical(wanted, dynamic)) == 0u,
           "closest key: dynamic sample coverage is set at the draw");
    wanted.logic_op_enable = candidate.logic_op_enable = 1;
    wanted.logic_op = VK_LOGIC_OP_COPY;
    candidate.logic_op = VK_LOGIC_OP_XOR;
    candidate.alpha_to_coverage = wanted.alpha_to_coverage;
    expect(!substitution_distance(candidate, wanted), "closest key: a different static logic operation is ineligible");
    dynamic.logic = true;
    expect(substitution_distance(canonical(candidate, dynamic), canonical(wanted, dynamic)) == 0u,
           "closest key: a dynamic logic operation is set at the draw");
}

int main() {
    catch_crashes();
    test_files();
    test_one_blend();
    test_written_targets();
    test_dynamic_key_values();
    test_draw_state_cache();
    test_substitution_keys();
    test_queue();
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::puts(failures ? "pipeline_test: failed" : "pipeline_test: no Vulkan 1.3: GPU parts skipped");
        return failures ? 1 : 77;
    }
    // One instance held for the whole run. The test makes and ends several of its own (a device of its own, another
    // with the dynamic states, then the display's), and the loader unloads the driver whenever the last one ends: a
    // driver's worker thread still winding down from the instance before can then run into the unloaded driver
    // (a crash or a hang in the driver, seen with many tests running at once).
    VkInstance keep = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_keep = nullptr;
    {
        auto app = toad_test::make<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_3;
        auto ici = toad_test::make<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &keep) == VK_SUCCESS)
            destroy_keep = reinterpret_cast<PFN_vkDestroyInstance>(vkGetInstanceProcAddr(keep, "vkDestroyInstance"));
    }
    // A loader without a driver (a CI runner): no instance, or one without a device.
    uint32_t devices = 0;
    if (keep) {
        const auto enumerate =
            reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(vkGetInstanceProcAddr(keep, "vkEnumeratePhysicalDevices"));
        if (enumerate) enumerate(keep, &devices, nullptr);
    }
    if (devices == 0) {
        if (keep && destroy_keep) destroy_keep(keep, nullptr);
        std::puts(failures ? "pipeline_test: failed" : "pipeline_test: no Vulkan device: GPU parts skipped");
        return failures ? 1 : 77;
    }
    const auto folder = std::filesystem::temp_directory_path() /
                        ("toad_pipeline_test_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);
    test_store(folder);
    test_renderer(folder);
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    if (keep && destroy_keep) destroy_keep(keep, nullptr);
    if (failures) {
        std::printf("pipeline_test: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("pipeline_test: all passed");
    return 0;
}
