// What small scenes cost the graphics card, counted at Vulkan's door (vk_count.hpp): passes, targets loaded, cleared and
// stored, copies, binds. Savings of that kind change no pixel, so nothing else notices when one is lost. The numbers are
// exact: one that has gone up is a loss, one that has gone down is to be written here.
// Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "nx/render/pipelines.hpp"
#include "nx/render/render.hpp"
#include "qilin/host/display.hpp"
#include "pipeline_store.hpp"
#include "replayer.hpp"
#include "texture_data.hpp"
#include "vk_count.hpp"

namespace {

#include "test_spv.inc"
#include "../../gpu/tests/alpha_test_spv.inc"

using namespace nx::render;

constexpr uint32_t kSize = 64;
constexpr TextureId kA = 0x100, kB = 0x200, kDepth = 0x300, kPicture = 0x400, kC = 0x500, kLevels = 0x600;
constexpr ProgramId kFlat = 1, kTextured = 2, kTested = 3, kOwnDepth = 4, kKnown = 5, kReader = 6;
const nx::gpu::UniformBuffer kTint[] = {{0, 22, 3, 0}};
const nx::gpu::TextureBinding kTex[] = {{2, 256, nx::gpu::kSampler2D, 0, 0xFFFFFFFFu, 8, 1, 0}};

alignas(16) const float g_vertices[4][8] = {
    {-1, -1, 0, 1, 0, 0, 0.5f, 1}, {1, -1, 0, 1, 1, 0, 0.5f, 1}, {1, 1, 0, 1, 1, 1, 0.5f, 1}, {-1, 1, 0, 1, 0, 1, 0.5f, 1}};
alignas(16) const float g_tint[4] = {1, 1, 1, 1};
alignas(16) const uint16_t g_indices[] = {0, 1, 2, 0, 2, 3};
alignas(16) uint8_t g_texels[32 * 32 * 4];

int failures = 0;

// What is alive in the driver now, by the calls that make and end it.
int64_t g_alive[8];
template <int Kind, auto Make, auto End>
struct Alive {
    static inline std::remove_pointer_t<decltype(Make)> make = nullptr;
    static inline std::remove_pointer_t<decltype(End)> end = nullptr;
    template <class Info, class Handle>
    static VKAPI_ATTR VkResult VKAPI_CALL made(VkDevice d, const Info* info, const VkAllocationCallbacks* a, Handle* out) {
        const VkResult r = make(d, info, a, out);
        g_alive[Kind] += r == VK_SUCCESS;
        return r;
    }
    template <class Handle>
    static VKAPI_ATTR void VKAPI_CALL ended(VkDevice d, Handle h, const VkAllocationCallbacks* a) {
        g_alive[Kind] -= h != VK_NULL_HANDLE;
        end(d, h, a);
    }
    static void set() { make = *Make, end = *End, *Make = made, *End = ended; }
    static void unset() { *Make = make, *End = end; }
};
using AliveMemory = Alive<0, &vkAllocateMemory, &vkFreeMemory>;
using AliveImages = Alive<1, &vkCreateImage, &vkDestroyImage>;
using AliveViews = Alive<2, &vkCreateImageView, &vkDestroyImageView>;
using AliveBuffers = Alive<3, &vkCreateBuffer, &vkDestroyBuffer>;
using AlivePools = Alive<4, &vkCreateDescriptorPool, &vkDestroyDescriptorPool>;
using AliveSamplers = Alive<5, &vkCreateSampler, &vkDestroySampler>;
using AliveCommandPools = Alive<6, &vkCreateCommandPool, &vkDestroyCommandPool>;
using AliveFences = Alive<7, &vkCreateFence, &vkDestroyFence>;

struct Want {
    uint64_t passes, empty_passes, loaded, cleared, stored;
};

vk_count::Counts replayed(const std::vector<Command>& commands) {
    auto l = std::make_shared<CommandList>();
    l->commands = {SetViewport{0, 0, kSize, kSize},
                   SetScissor{{0, 0, kSize, kSize}},
                   SetTexturePool{1},
                   SetSamplerPool{2},
                   BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(g_tint), sizeof g_tint},
                   BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(g_vertices), sizeof g_vertices},
                   l->keep(SetVertexAttribs{{{0x2e, 0, 0}, {0x2e, 0, 16}}}),
                   l->keep(SetVertexStreams{{{32, 0}}})};
    l->commands.insert(l->commands.end(), commands.begin(), commands.end());
    const std::shared_ptr<const CommandList> lists[] = {l};
    vk_count::reset();
    submit(lists);
    pump();
    finish();
    return vk_count::counts();
}

void expect(bool ok, const char* scene, const char* what, uint64_t got, uint64_t wanted) {
    if (ok) return;
    std::printf("work_test: FAILED %s: %s: %llu, not %llu\n", scene, what, static_cast<unsigned long long>(got),
                static_cast<unsigned long long>(wanted));
    ++failures;
}

void same(const char* scene, const char* what, uint64_t got, uint64_t wanted) { expect(got == wanted, scene, what, got, wanted); }

void check_interrupted_attach(qilin::host::Display& display) {
    for (const bool command_buffers : {true, false}) {
        const auto before_pools = g_alive[6], before_fences = g_alive[7];
        const auto create_cache = vkCreatePipelineCache;
        static PFN_vkAllocateCommandBuffers allocate_commands = nullptr;
        static unsigned allocations = 0;
        allocate_commands = vkAllocateCommandBuffers;
        allocations = 0;
        if (command_buffers)
            vkAllocateCommandBuffers = +[](VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out) {
                return ++allocations == 2 ? VK_ERROR_DEVICE_LOST : allocate_commands(device, info, out);
            };
        else
            vkCreatePipelineCache =
                +[](VkDevice, const VkPipelineCacheCreateInfo*, const VkAllocationCallbacks*, VkPipelineCache*) {
                    return VK_ERROR_DEVICE_LOST;
                };
        AliveCommandPools::set(), AliveFences::set();
        bool lost = false;
        const bool was = qilin::host::throw_lost(true);
        try {
            attach(display);
        } catch (const qilin::host::DeviceLost& error) {
            lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(was);
        vkAllocateCommandBuffers = allocate_commands;
        vkCreatePipelineCache = create_cache;
        const char* scene = command_buffers ? "attach command allocation interrupted" : "attach pipeline cache interrupted";
        same(scene, "device loss reported", lost, true);
        same(scene, "command pools left alive", uint64_t(g_alive[6] - before_pools), 0);
        same(scene, "fences left alive", uint64_t(g_alive[7] - before_fences), 0);
        detach(lost);
        AliveCommandPools::unset(), AliveFences::unset();
    }
}

void check_timing_device_loss(const qilin::host::Gpu& gpu) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &count, families.data());
    if (gpu.family >= count || !families[gpu.family].timestampValidBits) return;

    using nx::render::detail::FrameTiming;
    using nx::render::detail::PassTiming;
    vk_count::set_environment("TOAD_GPU_PASSES", "1");
    const auto reported = [](auto&& operation, std::string_view call) {
        const bool was = qilin::host::throw_lost(true);
        bool loss = false;
        try {
            operation();
        } catch (const qilin::host::DeviceLost& error) {
            loss = error.result == VK_ERROR_DEVICE_LOST && call == error.call;
        }
        qilin::host::throw_lost(was);
        return loss;
    };
    const auto create = std::exchange(vkCreateQueryPool,
        +[](VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool*) {
            return VK_ERROR_DEVICE_LOST;
        });
    same("frame timing", "creation reports device loss",
         reported([&] { FrameTiming timing(gpu, 3, "1"); }, "vkCreateQueryPool"), true);
    same("pass timing", "creation reports device loss",
         reported([&] { PassTiming timing(gpu, 3); }, "vkCreateQueryPool"), true);
    vkCreateQueryPool = create;

    FrameTiming frame(gpu, 3, "1");
    PassTiming passes(gpu, 3);
    const auto reset = std::exchange(vkCmdResetQueryPool, +[](VkCommandBuffer, VkQueryPool, uint32_t, uint32_t) {});
    const auto write = std::exchange(vkCmdWriteTimestamp2,
        +[](VkCommandBuffer, VkPipelineStageFlags2, VkQueryPool, uint32_t) {});
    frame.begin(VK_NULL_HANDLE, 0, 1);
    frame.end(VK_NULL_HANDLE, 0);
    passes.begin(VK_NULL_HANDLE, 0);
    passes.end(VK_NULL_HANDLE, 0);
    passes.begin(VK_NULL_HANDLE, 1);
    passes.mark(VK_NULL_HANDLE, 1, "a draw");
    passes.end(VK_NULL_HANDLE, 1);
    vkCmdResetQueryPool = reset;
    vkCmdWriteTimestamp2 = write;

    static bool exact = false;
    exact = false;
    const auto read = std::exchange(vkGetQueryPoolResults,
        +[](VkDevice, VkQueryPool, uint32_t, uint32_t queries, size_t bytes, void* out, VkDeviceSize stride, VkQueryResultFlags) {
            exact = queries == 3 && bytes == 3 * sizeof(uint64_t) && stride == sizeof(uint64_t);
            if (exact) std::fill_n(static_cast<uint64_t*>(out), queries, 100);
            return VK_SUCCESS;
        });
    passes.reaped(1);
    same("pass timing", "reads just the recorded marks", exact, true);
    vkGetQueryPoolResults =
        +[](VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void*, VkDeviceSize, VkQueryResultFlags) {
            return VK_ERROR_DEVICE_LOST;
        };
    same("frame timing", "read reports device loss", reported([&] { frame.reaped(0); }, "vkGetQueryPoolResults"), true);
    same("pass timing", "read reports device loss", reported([&] { passes.reaped(0); }, "vkGetQueryPoolResults"), true);
    vkGetQueryPoolResults = read;
    vk_count::set_environment("TOAD_GPU_PASSES", "0");
}

void check_descriptor_fallback(const std::vector<Command>& draw) {
    static PFN_vkCreateDescriptorPool create = nullptr;
    static PFN_vkAllocateDescriptorSets allocate = nullptr;
    static PFN_vkUpdateDescriptorSets update = nullptr;
    static VkDescriptorSet transient = VK_NULL_HANDLE;
    static unsigned requests = 0, writes = 0;
    static bool dynamic_capacity = false;
    transient = VK_NULL_HANDLE;
    requests = writes = 0;
    dynamic_capacity = false;
    create = std::exchange(vkCreateDescriptorPool,
        +[](VkDevice device, const VkDescriptorPoolCreateInfo* info, const VkAllocationCallbacks* callbacks, VkDescriptorPool* pool) {
            if (info->maxSets == 2048)
                dynamic_capacity = std::ranges::any_of(std::span(info->pPoolSizes, info->poolSizeCount), [](const auto& size) {
                    return size.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC && size.descriptorCount != 0;
                });
            return create(device, info, callbacks, pool);
        });
    allocate = std::exchange(vkAllocateDescriptorSets,
        +[](VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* set) {
            if (++requests == 1) return VK_ERROR_OUT_OF_POOL_MEMORY;
            const VkResult result = allocate(device, info, set);
            if (requests == 2 && result == VK_SUCCESS) transient = *set;
            return result;
        });
    update = std::exchange(vkUpdateDescriptorSets,
        +[](VkDevice device, uint32_t count, const VkWriteDescriptorSet* entries, uint32_t copies, const VkCopyDescriptorSet* copy) {
            for (uint32_t i = 0; i < count; ++i)
                if (entries[i].dstSet == transient) ++writes;
            update(device, count, entries, copies, copy);
        });
    // Observe descriptor writes without asking the driver to draw from a set
    // that the old code left uninitialized.
    const auto indexed = std::exchange(vkCmdDrawIndexed,
        +[](VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) {});
    replayed(draw);
    vkCmdDrawIndexed = indexed;
    vkUpdateDescriptorSets = update;
    vkAllocateDescriptorSets = allocate;
    vkCreateDescriptorPool = create;
    same("descriptor fallback", "frame pool can allocate dynamic uniform descriptors", dynamic_capacity, true);
    same("descriptor fallback", "a transient set allocated", transient != VK_NULL_HANDLE, true);
    expect(writes > 0, "descriptor fallback", "transient descriptor set was written", writes, 1);
}

void check(const char* scene, const vk_count::Counts& c, const Want& w) {
    const vk_count::Attachments t = c.all_targets();
    same(scene, "passes", c.passes, w.passes);
    same(scene, "passes with nothing drawn", c.empty_passes, w.empty_passes);
    same(scene, "targets loaded", t.loaded, w.loaded);
    same(scene, "targets cleared as a pass began", t.cleared, w.cleared);
    same(scene, "targets stored", t.stored, w.stored);
    same(scene, "depth writes lost", c.lost_writes, 0);
}

void check_mailbox_prefixes() {
    using nx::render::detail::DestroyWork;
    using nx::render::detail::Inbox;
    using nx::render::detail::Work;
    Inbox inbox;
    std::vector<Work> batch;
    const auto take = [&](uint64_t through, uint64_t first, uint64_t last) {
        batch.clear();
        same("mailbox", "last ticket", inbox.take(batch, through), last);
        same("mailbox", "batch size", batch.size(), last ? last - first + 1 : 0);
        for (size_t i = 0; i < batch.size(); ++i)
            same("mailbox", "ordered item", std::get<DestroyWork>(batch[i]).id, first + i);
    };
    for (uint64_t id = 1; id <= 256; ++id) inbox.enqueue(DestroyWork{id});
    for (uint64_t id = 1; id <= 190; ++id) take(id, id, id);
    take(193, 191, 193);
    inbox.requeue(batch);  // a held present returned the chunk before new posts arrived
    for (uint64_t id = 257; id <= 512; ++id) inbox.enqueue(DestroyWork{id});
    take(190, 0, 0);
    take(194, 191, 194);
    take(UINT64_MAX, 195, 512);
    inbox.requeue(std::span(batch).last(2));  // full drain left no prefix space
    inbox.enqueue(DestroyWork{513});
    take(511, 511, 511);
    take(UINT64_MAX, 512, 513);
    same("mailbox", "pending after drain", inbox.pending_work(), 0);

    inbox.complete_present(10, true);
    inbox.complete_present(10, false);  // cleanup after successful replay
    same("mailbox", "duplicate present is counted once", inbox.presents_replayed, 1);
    same("mailbox", "duplicate cleanup keeps the shown image", inbox.last_present_has_image, true);
    inbox.complete_present(12, false);
    inbox.complete_present(10, true);
    same("mailbox", "new failed present has its own count", inbox.presents_replayed, 2);
    same("mailbox", "an old callback cannot replace a newer failed present", inbox.last_present_has_image, false);
}

}  // namespace

namespace nx::render::detail {

struct RendererWorkTest {
    static void run(qilin::host::Display& display) {
        auto& gpu = display.gpu();
        const VkDescriptorSetLayoutBinding uniform{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        info.bindingCount = 1;
        info.pBindings = &uniform;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        const VkResult created = vkCreateDescriptorSetLayout(gpu.device, &info, nullptr, &layout);
        same("descriptor cache", "test layout created", created == VK_SUCCESS, true);
        if (created != VK_SUCCESS) return;
        {
            Replayer renderer(display, "0");
            PoolBuffer buffer;
            const VkResult allocated = renderer.memory_->host_buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false, buffer);
            same("descriptor cache", "test uniform buffer created", allocated == VK_SUCCESS, true);
            if (allocated == VK_SUCCESS) {
                renderer.begin_frame();
                check_upload_buffer_ownership(renderer);
                check_in_place_retry(renderer);
                check_position_stream_bounds(renderer);
                check(renderer, layout, buffer.buffer);
                check_writes(renderer, buffer.buffer);
                check_texture_slots(renderer);
                check_guest_image_trim(renderer);
                check_descriptor_retirement(renderer);
                check_cached_image_view_ownership(renderer);
                check_texel_view_ownership(renderer);
            }
            renderer.memory_->destroy(buffer);
        }
        vkDestroyDescriptorSetLayout(gpu.device, layout, nullptr);
    }

    static void check_in_place_retry(Replayer& renderer) {
        struct Source final : nx::gpu::ShaderCodeSource {
            std::span<const uint32_t> words;
            bool no_memory = false;
            mutable unsigned requests = 0;
            nx::gpu::ShaderCode read() const override {
                ++requests;
                if (no_memory) throw std::bad_alloc{};
                return {words, {}};
            }
        };
        std::array<Source, 3> sources;
        std::array<nx::gpu::ShaderInfo, 3> vertices, fragments;
        const auto presented = renderer.presents_seen_;
        for (size_t i = 0; i < sources.size(); ++i) {
            auto& vs = vertices[i];
            auto& fs = fragments[i];
            vs.stage = nx::gpu::Stage::vertex, vs.spirv = kPlaceVert, vs.input_mask = 1;
            fs.stage = nx::gpu::Stage::fragment, fs.spirv = kPlaceFrag, fs.uniform_buffers = kTint,
                fs.textures = kTex, fs.fragment_output_map = 0xF;
            auto& shader = i == 0 ? vs : fs;
            auto& source = sources[i];
            const auto words = shader.spirv;
            const Hash128 key = stage_hash(shader);
            shader.kept_hash.set(key.lo, key.hi);
            shader.late = &source, shader.spirv = {};
            source.no_memory = i == 2;
            Program p;
            p.set_stages({{&vs, nullptr}, {&fs, nullptr}});
            const char* scene = i == 0 ? "late vertex feedback shader"
                                : i == 1 ? "late fragment feedback shader" : "feedback shader allocation failure";
            renderer.presents_seen_ = presented;
            const auto* first = renderer.in_place_variant(p, 3);
            same(scene, "temporarily uses the regular draw path", first && !first->program, true);
            source.words = words, source.no_memory = false;
            renderer.presents_seen_ = presented + 59;
            renderer.in_place_variant(p, 3);
            same(scene, "does not reread the pack before the retry window", source.requests, 1);
            renderer.presents_seen_ = presented + 60;
            const auto* recovered = renderer.in_place_variant(p, 3);
            same(scene, "the same program recovers its in-place shader", recovered && recovered->program, true);
            same(scene, "the recovered variant is cached", renderer.in_place_variant(p, 3) == recovered && source.requests == 2, true);
        }
        renderer.presents_seen_ = presented;
    }

    static void check_position_stream_bounds(Replayer& renderer) {
        nx::gpu::ShaderInfo shader;
        shader.stage = Stage::vertex, shader.spirv = kPlaceVert;
        Program p;
        p.set_stages({{&shader, nullptr}});
        DrawKeyResult state{};
        auto& attr = state.made.key.attribs[0];
        attr.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        alignas(16) static const std::array<float, 4> small{1, 2, 3, 1};
        auto streams = std::exchange(renderer.draw_.streams, {{16, 0}});
        auto& buffer = renderer.draw_.vertex_buffers[0];
        const auto before = buffer;
        buffer.bind(reinterpret_cast<const uint8_t*>(small.data()), sizeof small);
        Replayer::PositionSource from;
        same("position stream bounds", "a valid component refers to guest memory",
             renderer.position_reader(p, state, 0, nullptr, 0, 0, from) && from.count && from.inputs[0].memory == buffer.memory,
             true);
        attr.offset = 256;
        std::array<float, Replayer::PositionSource::kMost> values{};
        same("position stream bounds", "direct draws beyond the stream use a constant zero",
             renderer.position_reader(p, state, 0, nullptr, 0, 0, from) && !from.inputs[0].memory &&
                 from.read(0, values) && values[0] == 0.0f,
             true);
        const uint16_t index = 0;
        same("position stream bounds", "indexed draws beyond the stream cannot prove coverage",
             !renderer.position_reader(p, state, 0, reinterpret_cast<const uint8_t*>(&index), sizeof index, 0, from), true);
        buffer = before;
        renderer.draw_.streams = std::move(streams);
    }

    static void check_upload_buffer_ownership(Replayer& renderer) {
        auto& frame = *renderer.cur_;
        renderer.memory_ahead_->release();
        frame.chunk = frame.chunks.size();
        frame.chunk_used = 0;
        for (const bool large : {false, true}) {
            auto& buffers = large ? frame.big : frame.chunks;
            const size_t before = buffers.size();
            const VkDeviceSize bytes = large ? kChunk + 16 : 16;
            static const std::vector<PoolBuffer>* owner = nullptr;
            static size_t reserved = 0;
            owner = &buffers;
            reserved = 0;
            const auto create = std::exchange(vkCreateBuffer,
                +[](VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer*) {
                    reserved = owner->size();
                    return VK_ERROR_DEVICE_LOST;
                });
            const bool was = qilin::host::throw_lost(true);
            bool lost = false;
            try {
                renderer.upload_memory(bytes, 16);
            } catch (const qilin::host::DeviceLost& error) {
                lost = error.result == VK_ERROR_DEVICE_LOST;
            }
            qilin::host::throw_lost(was);
            vkCreateBuffer = create;
            const char* scene = large ? "large upload allocation" : "upload chunk allocation";
            same(scene, "driver failure propagates", lost, true);
            same(scene, "the frame reserves ownership before asking the driver", reserved, before + 1);
            same(scene, "failure removes the empty slot", buffers.size(), before);
            const Slice slice = renderer.upload_memory(bytes, 16);
            same(scene, "retry creates a mapped buffer owned by the frame",
                 buffers.size() == before + 1 && slice.data && slice.buffer == buffers.back().buffer, true);
        }
    }

    static void check(Replayer& renderer, VkDescriptorSetLayout layout, VkBuffer buffer) {
        static PFN_vkUpdateDescriptorSets update = nullptr;
        static bool fail_write = false;
        static unsigned writes = 0;
        writes = 0;
        fail_write = true;
        update = std::exchange(vkUpdateDescriptorSets,
            +[](VkDevice device, uint32_t count, const VkWriteDescriptorSet* sets, uint32_t copies, const VkCopyDescriptorSet* copy) {
                ++writes;
                if (std::exchange(fail_write, false)) throw std::bad_alloc{};
                update(device, count, sets, copies, copy);
            });
        auto& cache = renderer.set_cache_;
        std::vector<ResourceBinding> bindings{{0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0,
                                              std::bit_cast<uint64_t>(buffer), 0, 64}};
        bool interrupted = false;
        try {
            renderer.kept_set(layout, bindings);
        } catch (const std::bad_alloc&) {
            interrupted = true;
        }
        same("descriptor cache publication", "the interrupted write propagated", interrupted, true);
        same("descriptor cache publication", "no entry published for the interrupted write",
             std::ranges::any_of(cache.entries, [](const auto& item) { return item.second.set != VK_NULL_HANDLE; }), false);
        const VkDescriptorSet first = renderer.kept_set(layout, bindings);
        same("descriptor cache publication", "retry wrote the bindings", writes, 2);

        // Fill only the bookkeeping. A hit on the real set must work even when
        // the other keys bring the cache exactly to its production limit.
        for (uint64_t key = 0; cache.entries.size() < SetCache::kMost; ++key) cache.entries.try_emplace(key);
        const VkDescriptorPool old_pool = cache.pools.back();
        const auto hit = renderer.kept_set(layout, bindings);
        same("descriptor cache capacity", "a full cache still returns the existing set", hit == first, true);
        same("descriptor cache capacity", "the hit did not write any bindings", writes, 2);
        same("descriptor cache capacity", "the hit did not retire its pool", renderer.cur_->retired_pools.size(), 0);

        bindings[0].c = 128;
        const auto next = renderer.kept_set(layout, bindings);
        expect(next && next != first, "descriptor cache capacity", "a miss allocates a new set", next != first, 1);
        same("descriptor cache capacity", "the miss starts a fresh table", cache.entries.size(), 1);
        const auto& retired = renderer.cur_->retired_pools;
        same("descriptor cache capacity", "the previous pool is retired with the frame",
             retired.size() == 1 && retired.front() == old_pool, true);
        vkUpdateDescriptorSets = update;
    }

    static void check_writes(Replayer& renderer, VkBuffer buffer) {
        // Synthetic bindings let the capture check payload pointers and ordering
        // without submitting intentionally invalid array elements to Vulkan.
        const uint64_t handle = std::bit_cast<uint64_t>(buffer);
        const std::vector<ResourceBinding> bindings{
            {0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, handle, 0, 16},
            {0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, handle, 16, 32},
            {0, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, handle, 32, 48},
            {0, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, handle, 48, 64},
            {1, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, 17, 33, VK_IMAGE_LAYOUT_GENERAL},
            {1, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, 24, 41, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {2, 3, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 0, 52},
            {2, 4, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 0, 53},
            {2, 5, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 0, 55},
            {3, UINT32_MAX, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, handle, 0, 64},
            {3, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, handle, 0, 32},
        };
        static std::vector<uint32_t> counts;
        static std::vector<ResourceBinding> recorded;
        counts.clear();
        recorded.clear();
        const auto update = std::exchange(vkUpdateDescriptorSets,
            +[](VkDevice, uint32_t count, const VkWriteDescriptorSet* writes, uint32_t, const VkCopyDescriptorSet*) {
                for (const auto& write : std::span(writes, count)) {
                    counts.push_back(write.descriptorCount);
                    for (uint32_t i = 0; i < write.descriptorCount; ++i) {
                        ResourceBinding binding{write.dstBinding, write.dstArrayElement + i, write.descriptorType};
                        if (write.pBufferInfo) {
                            const auto& info = write.pBufferInfo[i];
                            binding.a = std::bit_cast<uint64_t>(info.buffer);
                            binding.b = info.offset;
                            binding.c = info.range;
                        } else if (write.pImageInfo) {
                            const auto& info = write.pImageInfo[i];
                            binding.a = std::bit_cast<uint64_t>(info.sampler);
                            binding.b = std::bit_cast<uint64_t>(info.imageView);
                            binding.c = uint64_t(info.imageLayout);
                        } else if (write.pTexelBufferView) {
                            binding.a = std::bit_cast<uint64_t>(write.pTexelBufferView[i]);
                        }
                        recorded.push_back(binding);
                    }
                }
            });
        renderer.write_set(VK_NULL_HANDLE, bindings);
        vkUpdateDescriptorSets = update;
        same("descriptor arrays", "only adjacent elements share a write",
             counts == std::vector<uint32_t>({2, 1, 1, 2, 2, 1, 1, 1}), true);
        same("descriptor arrays", "payloads and update order are preserved", recorded == bindings, true);
    }

    static void check_texture_slots(Replayer& renderer) {
        constexpr auto fragment = Stage::fragment;
        constexpr auto compute = Stage::compute;
        const nx::gpu::TextureBinding texture{1, 2, nx::gpu::kSampler2D, 0, 2, 68, 4, 0};
        const nx::gpu::TextureBinding image{2, 3, nx::gpu::kSampler2D, 0, 2, 20, 4, nx::gpu::kImageStore};
        Program program;
        program.generation = 1;
        program.sampled_images = true;
        program.texture_uses = {
            {&texture, Program::HandleLocation::decode(fragment, 2, 68), 4, false, false, false,
             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
            {&image, Program::HandleLocation::decode(compute, 2, 20), 4, true, false, false, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        };
        renderer.stats_on_ = true;
        renderer.state(SetTexturePool{8});
        renderer.run(TextureEntryWork{8, 1, 101, {}}, 0);
        renderer.run(TextureEntryWork{8, 2, 102, {}}, 0);
        renderer.state(BindTexture{fragment, 31, 1});
        renderer.state(BindImage{compute, 7, 2});
        std::vector<TexUse> uses;
        const auto resolve = [&] { renderer.resolve_textures(program, uses); };
        const auto reused = [&] { return renderer.stats_[kTextureBindingsReused]; };
        const auto warm = [&] { resolve(); resolve(); };
        warm();
        same("bound texture arrays", "last texture slot resolved", uses[1].id, 101);
        same("bound texture arrays", "last image slot resolved", uses[5].id, 102);
        same("bound texture arrays", "texture tail is unbound", uses[2].id, 0);
        same("bound texture arrays", "image tail is unbound", uses[6].id, 0);

        auto before = reused();
        renderer.state(BindTexture{fragment, 29, 2});
        renderer.state(BindTexture{Stage::vertex, 31, 2});
        resolve();
        same("bound texture arrays", "unrelated texture slots keep the cached bindings", reused() - before, 8);
        before = reused();
        renderer.state(BindImage{compute, 5, 1});
        renderer.state(BindImage{fragment, 7, 1});
        resolve();
        same("bound texture arrays", "unrelated image slots keep the cached bindings", reused() - before, 8);

        before = reused();
        renderer.state(BindTexture{fragment, 31, 2});
        resolve();
        same("bound texture arrays", "a reachable texture slot refreshes its binding", uses[1].id, 102);
        same("bound texture arrays", "the old texture binding was not reused", reused(), before);
        warm();
        before = reused();
        renderer.state(BindImage{compute, 7, 1});
        resolve();
        same("bound texture arrays", "a reachable image slot refreshes its binding", uses[5].id, 101);
        same("bound texture arrays", "the old image binding was not reused", reused(), before);
        warm();
        renderer.run(TextureEntryWork{8, 1, 103, {}}, 0);
        resolve();
        same("bound texture arrays", "a pool update refreshes cached entries", uses[5].id, 103);
    }

    static void check_guest_image_trim(Replayer& renderer) {
        constexpr TextureId oldest = 0xD100, newer = 0xD101, in_use = 0xD102, target = 0xD103;
        const auto image = [&] {
            return renderer.make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, 16, 16, 1, 1, 1, false);
        };
        auto& guest = textures();
        for (const TextureId id : {oldest, newer, in_use, target}) {
            auto& texture = guest[id];
            texture.gpu = image();
            texture.desc.memory = g_texels;
            texture.desc.render_target = id == target;
            texture.uploadable = true;
            texture.used = id == in_use ? 100 : id - oldest + 1;
        }
        auto& feedback = renderer.feedback_copies_[oldest];
        feedback.gpu = image();
        feedback.used = 1;
        renderer.stats_on_ = true;
        const auto skipped = renderer.stats_[kGuestTrimEntriesSkipped];
        renderer.drop_unused(50, 0, true);
        same("guest image trim", "zero budget skips the guest table", renderer.stats_[kGuestTrimEntriesSkipped] - skipped, guest.size());
        same("guest image trim", "zero budget still discards idle feedback", !feedback.gpu, true);
        same("guest image trim", "zero budget keeps guest images", bool(guest[oldest].gpu) && bool(guest[newer].gpu), true);

        feedback.gpu = image();
        const auto bytes = feedback.gpu.bytes;
        renderer.drop_unused(50, bytes, true);
        same("guest image trim", "feedback alone can satisfy the budget", renderer.stats_[kGuestTrimEntriesSkipped] - skipped,
             2 * guest.size());
        same("guest image trim", "guest images survive a budget met by feedback",
             !feedback.gpu && bool(guest[oldest].gpu) && bool(guest[newer].gpu), true);

        const size_t retired = renderer.cur_->retired.size();
        renderer.drop_unused(50, 1, false);
        same("guest image trim", "limited budget retires only the oldest eligible image",
             guest[oldest].dirty && !guest[oldest].gpu && bool(guest[newer].gpu) && renderer.cur_->retired.size() == retired + 1, true);
        const auto unsorted = renderer.stats_[kGuestTrimSortEntriesSkipped];
        renderer.drop_unused(50, UINT64_MAX, true);
        same("guest image trim", "unbounded trim drops the remaining idle texture without sorting",
             renderer.stats_[kGuestTrimSortEntriesSkipped] - unsorted, 1);
        same("guest image trim", "unbounded trim preserves recent images and render targets",
             guest[newer].dirty && !guest[newer].gpu && bool(guest[in_use].gpu) && bool(guest[target].gpu), true);
        renderer.submit_frame(0);
        renderer.wait_all();
        for (const auto id : {oldest, newer, in_use, target}) {
            renderer.destroy_image(guest[id].gpu);
            guest.erase(id);
        }
    }

    static void check_descriptor_retirement(Replayer& renderer) {
        SetCache types;
        constexpr uint64_t handle = 0x12345678;
        types.entries[1].bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0, handle});
        types.entries[2].bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 0, handle});
        types.entries[3].bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, handle, 9});
        types.entries[4].bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 0, 0, handle});
        types.forget(handle, VK_OBJECT_TYPE_IMAGE_VIEW);
        types.sweep();
        same("descriptor view retirement", "the matching image view is removed", types.entries.contains(4), false);
        same("descriptor view retirement", "same-numbered objects of other types survive",
             types.entries.contains(1) && types.entries.contains(2) && types.entries.contains(3), true);
        types.forget(handle, VK_OBJECT_TYPE_BUFFER_VIEW);
        types.sweep();
        same("descriptor view retirement", "the matching texel view is removed", types.entries.contains(2), false);
        same("descriptor view retirement", "retiring a texel view preserves a buffer and sampler with the same number",
             types.entries.contains(1) && types.entries.contains(3), true);

        auto& cache = renderer.set_cache_;
        cache.sweep();
        auto image = renderer.make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, 16, 16, 1, 1, 1, true);
        const VkImageView view = image.view;
        same("descriptor view retirement", "the color attachment has a base view", view != VK_NULL_HANDLE, true);
        if (!view) {
            renderer.destroy_image(image);
            return;
        }
        uint64_t key = UINT64_MAX;
        while (cache.entries.contains(key)) --key;
        cache.entries[key].bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 0, 0, std::bit_cast<uint64_t>(view)});
        // Exercise the lifetime of a local-read descriptor even on a device
        // that cannot draw with the extension. No commands use this entry.
        const bool local_read = std::exchange(renderer.gpu_.local_read, true);
        const bool tiles = std::exchange(renderer.tiles_, true);
        renderer.destroy_image(image);
        renderer.gpu_.local_read = local_read;
        renderer.tiles_ = tiles;
        cache.sweep();
        same("descriptor view retirement", "retiring a base attachment view invalidates its kept descriptor",
             cache.entries.contains(key), false);
    }

    static void check_cached_image_view_ownership(Replayer& renderer) {
        Texture texture;
        texture.desc.nvn_format = 0x25;
        texture.format = host_format(texture.desc.nvn_format);
        texture.gpu = renderer.make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, 16, 16, 1, 2, 1, true);
        if (!texture.gpu) {
            same("cached image view", "test image created", false, true);
            return;
        }
        static PFN_vkCreateImageView create = nullptr;
        static const GpuImage::Views* cache = nullptr;
        static size_t previous_size = 0;
        static bool observed_slot = false;
        static VkResult injected = VK_SUCCESS;
        create = std::exchange(vkCreateImageView,
            +[](VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* callbacks, VkImageView* view) {
                observed_slot = cache->size() == previous_size + 1 &&
                                std::ranges::any_of(*cache, [](const auto& entry) { return !entry.second; });
                const VkResult result = std::exchange(injected, VK_SUCCESS);
                return result == VK_SUCCESS ? create(device, info, callbacks, view) : result;
            });
        for (const int kind : {0, 1, 2}) {
            const char* scene = kind == 0 ? "sampled view ownership" : kind == 1 ? "attachment view ownership" : "dummy view ownership";
            cache = kind == 2 ? &renderer.dummy_views_ : &texture.gpu.views;
            const auto request = [&] {
                if (kind == 0) return renderer.sample_view(texture, {}, nx::gpu::kSampler2D, false);
                if (kind == 1) return renderer.level_view(texture.gpu, 1, 0);
                return renderer.dummy_view(nx::gpu::kSampler2D, false);
            };
            previous_size = cache->size();
            observed_slot = false;
            injected = VK_ERROR_DEVICE_LOST;
            bool lost = false;
            const bool was = qilin::host::throw_lost(true);
            try {
                request();
            } catch (const qilin::host::DeviceLost& error) {
                lost = error.result == VK_ERROR_DEVICE_LOST;
            }
            qilin::host::throw_lost(was);
            same(scene, "cache slot existed before creation", observed_slot, true);
            same(scene, "device loss removed the unfinished entry", lost && cache->size() == previous_size, true);
            if (kind == 1) {
                injected = VK_ERROR_FORMAT_NOT_SUPPORTED;
                same(scene, "a refused attachment can be requested again", !request() && cache->size() == previous_size, true);
            }
            const VkImageView retried = request();
            same(scene, "retry produced and cached a live view", retried && cache->size() == previous_size + 1, true);
            same(scene, "a cached lookup returns the same handle", request() == retried, true);
        }
        vkCreateImageView = create;
        renderer.destroy_image(texture.gpu);
    }

    static void check_texel_view_ownership(Replayer& renderer) {
        VkFormatProperties support{};
        vkGetPhysicalDeviceFormatProperties(renderer.gpu_.physical, VK_FORMAT_R8G8B8A8_UNORM, &support);
        if (!(support.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT)) return;
        constexpr TextureId id = 0xD210;
        std::array<uint8_t, 16> data{};
        auto& texture = textures()[id];
        texture.desc.nvn_format = 0x25;
        texture.desc.dim = Dim::Buffer;
        texture.desc.width = 4;
        texture.desc.memory = data.data();
        texture.desc.storage_size = data.size();
        renderer.begin_frame();
        auto& frame = *renderer.cur_;
        TexUse binding;
        binding.id = id;
        binding.buffer = binding.storage = true;
        binding.flags = nx::gpu::kImageStore;

        // A failing driver call may have touched the output. It must never
        // overwrite the cache slot or take ownership of another valid handle.
        static VkBufferView poison = VK_NULL_HANDLE;
        poison = renderer.dummy_storage_texel_;
        const auto create = std::exchange(vkCreateBufferView,
            +[](VkDevice, const VkBufferViewCreateInfo*, const VkAllocationCallbacks*, VkBufferView* out) {
                *out = poison;
                return VK_ERROR_DEVICE_LOST;
            });
        bool lost = false;
        const bool was = qilin::host::throw_lost(true);
        try {
            renderer.texel_view(binding);
        } catch (const qilin::host::DeviceLost& error) {
            lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(was);
        vkCreateBufferView = create;
        same("texel view creation", "driver failure propagates", lost, true);
        same("texel view creation", "a failed view does not remain cached", frame.buffer_views.size(), 0);
        same("texel view creation", "a failed view schedules no guest write-back", frame.write_backs.size(), 0);
        const VkBufferView view = renderer.texel_view(binding);
        same("texel view creation", "retry creates a real view", view && view != poison, true);
        same("texel view creation", "successful storage binding schedules one write-back", frame.write_backs.size(), 1);
        same("texel view creation", "the next binding reuses the view", renderer.texel_view(binding) == view, true);
        std::erase_if(frame.buffer_views, [](const auto& entry) { return entry.second == poison; });
        renderer.submit_frame(0);
        renderer.wait_all();
        textures().erase(id);
    }
};

}  // namespace nx::render::detail

namespace {
void check_detached_texture_ranges() {
    using namespace nx::render::detail;
    Inbox box;
    box.disconnect();
    const auto add = [](TextureId id, uint64_t start, uint64_t bytes) {
        auto& desc = textures()[id].desc;
        desc.memory = reinterpret_cast<const uint8_t*>(start);
        desc.storage_size = bytes;
    };
    const auto missing = [](TextureId id) { return textures().at(id).desc.memory == nullptr; };
    box.retire_detached_texture_memory(440, 60);
    box.retire_detached_texture_memory(190, 10);  // Nested in the earlier-starting interval below.
    box.retire_detached_texture_memory(100, 200);
    box.retire_detached_texture_memory(420, 20);
    box.retire_detached_texture_memory(UINT64_MAX - 7, 16);
    add(1, 205, 4);
    add(2, 300, 120);
    add(3, 414, 10);
    add(4, UINT64_MAX - 3, 2);
    box.discard_retired_texture_backing();
    expect(missing(1) && !missing(2) && missing(3) && missing(4),
           "detached texture ranges", "matches nested, adjacent and final-byte ranges while preserving a gap", 0, 1);
    add(1, 205, 4);
    box.discard_retired_texture_backing();
    expect(!missing(1), "detached texture ranges", "old reports are consumed at attachment", 0, 1);
    textures().clear();
}

void check_detached_queued_creates() {
    using namespace nx::render::detail;
    Inbox box;
    constexpr uint64_t memory = 0x10000;
    TextureDesc desc;
    desc.memory = reinterpret_cast<const uint8_t*>(memory);
    desc.storage_size = 256;
    box.enqueue(CreateWork{1, desc});
    box.enqueue(DestroyWork{1});
    box.enqueue(CreateWork{2, desc});
    box.retire_detached_texture_memory(memory + 256, 8);  // Build the index without touching these images.
    std::vector<Work> batch;
    box.take(batch, 1);
    box.retire_detached_texture_memory(memory, 16);
    box.requeue(batch);  // A replayed prefix brings back its original descriptor.
    box.enqueue(CreateWork{3, desc});
    box.retire_detached_texture_memory(memory + 255, 1);
    box.reserve_work(4096);  // Work storage may relocate without changing its tickets.
    box.enqueue(CreateWork{4, desc});  // Reuse the address after the retirement event.
    batch.clear();
    const auto last = box.take(batch, UINT64_MAX);
    const auto cleared = [&](size_t i) {
        const auto* create = std::get_if<CreateWork>(&batch[i]);
        return create && !create->desc.memory && create->desc.storage_size == 0;
    };
    const bool ordered = last == 5 && batch.size() == 5 && cleared(0) && cleared(2) && cleared(3) &&
                         std::holds_alternative<DestroyWork>(batch[1]) && std::get<CreateWork>(batch[4]).desc.memory;
    expect(ordered, "detached queued creates", "retire pending and requeued snapshots, preserving later address reuse", 0, 1);
    box.enqueue(CreateWork{5, desc});
    box.retire_detached_texture_memory(memory, 1);
    batch.clear();
    const auto drained = box.take(batch, UINT64_MAX);
    expect(drained == last + 1 && batch.size() == 1 && cleared(0),
           "detached queued creates", "a full drain resets the pending index", 0, 1);

    box.enqueue(DestroyWork{5});
    box.enqueue(CreateWork{6, desc});
    box.retire_detached_texture_memory(memory + 256, 1);
    box.take(batch, drained + 1);
    box.reserve_work(8192);  // Drop the consumed prefix, moving the remaining create to index zero.
    box.retire_detached_texture_memory(memory, 1);
    batch.clear();
    expect(box.take(batch, UINT64_MAX) == drained + 2 && batch.size() == 1 && cleared(0),
           "detached queued creates", "compacting a consumed prefix refreshes the index", 0, 1);
}
}  // namespace

int main() {
    check_mailbox_prefixes();
    check_detached_texture_ranges();
    check_detached_queued_creates();
    if (failures) return 1;
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::puts("work_test: no Vulkan 1.3 here, skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    vk_count::set_environment("TOAD_VK_STATISTICS", "1");
    vk_count::set_environment("TOAD_RENDER_TILES", "1");  // (as on a phone, whatever this card is)
    PipelineOptions pipelines;
    pipelines.missing = MissingPipeline::wait;
    pipelines.disk_cache = pipelines.prewarm = pipelines.manifest = pipelines.progress_bar = false;
    set_pipeline_options(pipelines);
    qilin::host::Display::Options options;
    options.headless = true;
    options.width = options.height = kSize;
    qilin::host::Display display(options);
    check_interrupted_attach(display);
    check_timing_device_loss(display.gpu());
    nx::render::detail::RendererWorkTest::run(display);
    attach(display);
    set_window_origin(1), set_depth_mode(1);
    vk_count::watch(display.gpu().device);

    nx::gpu::ShaderInfo vs, flat, textured;
    vs.stage = nx::gpu::Stage::vertex, vs.spirv = kFlatVert, vs.input_mask = 3;
    flat.stage = nx::gpu::Stage::fragment, flat.spirv = kFlatFrag, flat.uniform_buffers = kTint;
    textured.stage = nx::gpu::Stage::fragment, textured.spirv = kTexturedFrag, textured.textures = kTex;
    const ShaderStage flat_stages[] = {{&vs, nullptr}, {&flat, nullptr}}, textured_stages[] = {{&vs, nullptr}, {&textured, nullptr}};
    create_program(kFlat, flat_stages);
    nx::gpu::ShaderInfo known = flat;
    known.fragment_output_map = 0xF;  // (as the shader pack tells it: the first target's channels, all of them)
    const ShaderStage known_stages[] = {{&vs, nullptr}, {&known, nullptr}};
    create_program(kKnown, known_stages);
    create_program(kTextured, textured_stages);
    nx::gpu::ShaderInfo reader = textured;
    reader.fragment_output_map = 0xF;
    const ShaderStage reader_stages[] = {{&vs, nullptr}, {&reader, nullptr}};
    create_program(kReader, reader_stages);
    nx::gpu::ShaderInfo tested_fs, own_depth_fs;
    tested_fs.stage = own_depth_fs.stage = nx::gpu::Stage::fragment;
    tested_fs.spirv = kAlphaTestFrag, tested_fs.flags = nx::gpu::kHasAlphaTest, own_depth_fs.spirv = kOwnDepthFrag;
    const ShaderStage tested_stages[] = {{&vs, nullptr}, {&tested_fs, nullptr}}, own_depth_stages[] = {{&vs, nullptr}, {&own_depth_fs, nullptr}};
    create_program(kTested, tested_stages);
    create_program(kOwnDepth, own_depth_stages);
    TextureDesc target;
    target.nvn_format = 0x25, target.width = target.height = kSize, target.render_target = true;
    create_texture(kA, target), create_texture(kB, target), create_texture(kC, target);
    target.nvn_format = 0x34;
    create_texture(kDepth, target);
    TextureDesc picture;
    picture.nvn_format = 0x25, picture.width = picture.height = 32, picture.stride = 128, picture.memory = g_texels, picture.storage_size = sizeof g_texels;
    create_texture(kPicture, picture);
    register_texture(1, 0, kA, {}), register_texture(1, 1, kPicture, {});
    register_sampler(2, 0, {});
    target.nvn_format = 0x25, target.levels = 3;
    create_texture(kLevels, target);
    register_texture(1, 2, kLevels, {});
    for (uint32_t level = 0; level < 3; ++level) {
        SamplerDesc one;
        one.min_filter = 5, one.min_lod = one.max_lod = float(level);
        register_sampler(2, 1 + level, one);
    }

    // What the game draws into is made while nothing waits for a picture, not in the first one that draws there.
    vk_count::reset();
    for (int k = 0; k < 8; ++k) pump();
    expect(vk_count::counts().held[vk_count::kImages] >= 5, "targets made ahead", "images", vk_count::counts().held[vk_count::kImages], 5);
    {
        CommandList first;
        const auto drawn = replayed({first.keep(SetRenderTargets{{kA, kB}, kDepth, {}}), ClearColor{0, {1, 0, 0, 1}, 0xF}, ClearColor{1, {1, 0, 0, 1}, 0xF},
                                     ClearDepthStencil{}, first.keep(SetRenderTargets{{}, 0, {}})});
        same("targets drawn into for the first time", "images", drawn.held[vk_count::kImages], 0);
        same("targets drawn into for the first time", "allocations", drawn.held[vk_count::kMemory], 0);
    }

    CommandList kept;
    const Command on_a = kept.keep(SetRenderTargets{{kA}, 0, {}}), on_b = kept.keep(SetRenderTargets{{kB}, 0, {}});
    const Command on_c = kept.keep(SetRenderTargets{{kC}, 0, {}}), on_both = kept.keep(SetRenderTargets{{kA, kB}, 0, {}});
    const Command a_depth = kept.keep(SetRenderTargets{{kA}, kDepth, {}}), b_depth = kept.keep(SetRenderTargets{{kB}, kDepth, {}});
    const Command clear = ClearColor{0, {0, 0, 0, 1}, 0xF};
    const Command quad = DrawIndexed{4, 1, sizeof g_indices, reinterpret_cast<const uint8_t*>(g_indices), 0, 6, 0, 1};
    const Command use_flat = BindProgram{kFlat}, use_textured = BindProgram{kTextured};
    const Command read_a = BindTexture{nx::gpu::Stage::fragment, 0, 0}, read_picture = BindTexture{nx::gpu::Stage::fragment, 0, 1};
    const Command depth_written = SetDepthStencil{true, true, 8, false, {}, {}}, depth_tested = SetDepthStencil{true, false, 4, false, {}, {}}, no_depth = SetDepthStencil{};

    // Everything made and drawn once.
    replayed({on_a, clear, use_flat, quad, on_b, clear, use_textured, read_a, quad, read_picture, quad});
    replayed({a_depth, ClearDepthStencil{}, use_flat, depth_written, quad, no_depth});

    check("a clear and what is drawn after it", replayed({on_a, clear, use_flat, quad}), {1, 0, 0, 1, 1});
    // The clear waits while other targets are drawn into (render-44).
    check("a clear, other targets, then the drawing", replayed({on_a, clear, on_b, use_flat, quad, on_a, quad}), {2, 0, 1, 1, 2});
    check("a clear cleared again", replayed({on_a, clear, on_b, use_flat, quad, on_a, clear, quad}), {2, 0, 1, 1, 2});
    check("a clear that is read", replayed({on_a, clear, on_b, use_textured, read_a, quad}), {2, 1, 1, 1, 2});
    check("a clear alone", replayed({on_a, clear}), {1, 1, 0, 1, 1});
    // Targets set and set back without a draw don't end the pass.
    check("other targets set in between", replayed({on_a, use_flat, quad, on_b, on_a, quad}), {1, 0, 1, 0, 1});
    // Drawn, then read in the middle of the next pass: from the second time on made ready before it (render-45).
    const std::vector<Command> read_midway{on_a, use_flat, quad, on_b, quad, use_textured, read_a, quad};
    replayed(read_midway);
    check("a target read in the middle of the next pass", replayed(read_midway), {2, 0, 2, 0, 2});
    // Depth that a pass only tests against isn't stored again; one written in the middle of it is.
    const auto tested = replayed({a_depth, ClearDepthStencil{}, use_flat, depth_written, quad, b_depth, depth_tested, quad, quad, on_a, no_depth, quad});
    check("depth only tested against", tested, {3, 0, 4, 1, 4});
    same("depth only tested against", "passes that don't store it", tested.unstored, 1);
    const auto written = replayed({a_depth, ClearDepthStencil{}, use_flat, depth_written, quad, b_depth, depth_tested, quad, depth_written, quad, on_a, no_depth, quad});
    check("depth tested against, then written", written, {3, 0, 4, 1, 5});
    same("depth tested against, then written", "passes that don't store it", written.unstored, 0);

    // A mask change by itself can make a stencil-only draw start writing.
    {
        constexpr TextureId stencil_target = 0x768;
        TextureDesc with_stencil = target;
        with_stencil.nvn_format = 0x35;
        with_stencil.levels = 1;
        create_texture(stencil_target, with_stencil);
        const Command on_stencil = kept.keep(SetRenderTargets{{kA}, stencil_target, {}});
        SetDepthStencil stencil_test;
        stencil_test.stencil_test = true;
        stencil_test.front.pass = stencil_test.back.pass = 3;  // REPLACE
        SetStencilValues masked;
        masked.front.write_mask = masked.back.write_mask = 0;
        const auto read_only = replayed({on_stencil, use_flat, stencil_test, masked, quad, quad, on_b, no_depth, quad});
        same("stencil writes masked", "passes that don't store depth and stencil", read_only.unstored, 1);
        const auto writes_stencil = replayed({on_stencil, use_flat, stencil_test, masked, quad, SetStencilValues{}, quad, on_b, no_depth, quad});
        same("stencil mask starts writing", "passes that don't store depth and stencil", writes_stencil.unstored, 0);
        same("stencil mask starts writing", "lost writes", writes_stencil.lost_writes, 0);
        destroy_texture(stencil_target);
    }

    // A target that is drawn into again before the pass that reads it midway is made ready for that one, not for the first.
    const std::vector<Command> read_after_more{on_a, use_flat, quad, on_b, quad, on_a, quad, on_c, quad, use_textured, read_a, quad};
    replayed(read_after_more);
    check("a target drawn into again, then read in the middle of a pass", replayed(read_after_more), {4, 0, 4, 0, 4});
    // Independent blend lets us close the mask of a target with no declared shader output.
    // With a shared mask, Vulkan leaves the value written to that attachment undefined.
    SetColorState blended;
    blended.blend_enable = 3;
    const Command use_known = BindProgram{kKnown}, blending = blended, plain = SetColorState{}, adding = SetBlend{0, 2, 2, 2, 2, 1, 1}, copying = SetBlend{};
    const auto one_of_two = replayed({on_both, use_known, blending, adding, quad, plain, copying, use_flat, on_c, quad});
    const bool separate_masks = display.gpu().independent_blend;
    check("a target without an output", one_of_two, {2, 0, separate_masks && display.gpu().load_none ? 2u : 3u, 0, separate_masks ? 2u : 3u});
    same("a target without an output", "colour targets not stored", one_of_two.unstored_colors, separate_masks ? 1u : 0u);
    if (separate_masks) {
        const Command first_only = SetChannelMasks{0xF}, all_channels = SetChannelMasks{};
        const auto mask_changes = replayed({on_both, use_flat, first_only, quad, first_only, quad, all_channels, quad, on_c, quad});
        same("a later mask enables the second target", "colour targets not stored", mask_changes.unstored_colors, 0);
        const auto program_changes = replayed({on_both, use_known, quad, use_known, quad, use_flat, quad, on_c, quad});
        same("a later program opens the second target", "colour targets not stored", program_changes.unstored_colors, 0);
    }
    // What the first draw hides altogether isn't loaded for it; what it blends with, or leaves a part of, is.
    const auto covered = replayed({on_a, use_known, quad});
    check("a target hidden by its first draw", covered, {1, 0, 0, 0, 1});
    same("a target hidden by its first draw", "targets not loaded", covered.hidden, 1);
    check("a target blended with", replayed({on_a, use_known, blending, adding, quad, plain, copying}), {1, 0, 1, 0, 1});
    check("a target drawn into in part", replayed({on_a, use_known, SetScissor{{0, 0, kSize, kSize - 1}}, quad}), {1, 0, 1, 0, 1});
    const Command half = DrawIndexed{4, 1, 6, reinterpret_cast<const uint8_t*>(g_indices), 0, 3, 0, 1};
    check("half a target drawn into", replayed({on_a, use_known, half}), {1, 0, 1, 0, 1});

    // A draw that samples its own target: two images by turns, and the copy only where the draw leaves some of it.
    const Command use_reader = BindProgram{kReader};
    const std::vector<Command> over_itself{on_a, use_known, quad, use_reader, read_a, quad};
    replayed(over_itself);
    const auto turned = replayed(over_itself);
    check("a target drawn over by what it held", turned, {2, 0, 0, 0, 2});
    same("a target drawn over by what it held", "copies", turned.copies, 0);
    const auto partly = replayed({on_a, use_known, quad, use_reader, read_a, half});
    same("a target drawn over in part by what it held", "copies", partly.copies, 1);
    // Textures the game only samples share their memory: one that can be drawn into has its own, which the driver takes
    // most of a millisecond for.
    {
        TextureDesc small = picture;
        CommandList sampled;
        std::vector<Command> reads{on_b, use_textured};
        for (uint32_t k = 0; k < 16; ++k) {
            create_texture(0x800 + k, small);
            register_texture(1, 16 + k, 0x800 + k, {});
            reads.push_back(BindTexture{nx::gpu::Stage::fragment, 0, 16 + k}), reads.push_back(quad);
        }
        const auto first = replayed(reads);
        expect(first.held[vk_count::kMemory] <= 3, "sixteen small textures", "allocations", first.held[vk_count::kMemory], 3);
        for (uint32_t k = 0; k < 16; ++k) destroy_texture(0x800 + k);
    }
    // One the processor may read is in its memory after each such frame, though its image is another then.
    static std::vector<uint8_t> seen(size_t{kSize} * kSize * 4);
    TextureDesc visible;
    visible.nvn_format = 0x25, visible.width = visible.height = kSize, visible.stride = kSize * 4, visible.render_target = visible.cpu_visible = true;
    visible.memory = seen.data(), visible.storage_size = seen.size();
    constexpr TextureId kSeen = 0x700;
    create_texture(kSeen, visible);
    register_texture(1, 3, kSeen, {});
    for (int k = 0; k < 3; ++k) {
        std::fill(seen.begin(), seen.end(), uint8_t{0x6b});
        const auto drawn = replayed({kept.keep(SetRenderTargets{{kSeen}, 0, {}}), use_known, quad, use_reader, BindTexture{nx::gpu::Stage::fragment, 0, 3}, quad});
        same("a target the processor reads, drawn over by what it held", "copies of images", drawn.copies, 1);  // (into memory)
        same("a target the processor reads, drawn over by what it held", "texels left out", uint64_t(std::ranges::count(seen, uint8_t{0x6b})), 0);
    }
    destroy_texture(kSeen);
    // A chain of levels, each drawn from the one before it.
    const auto level = [&](uint32_t l) { return kept.keep(SetRenderTargets{{kLevels}, 0, {TargetView{l, 0, 0}}}); };
    const auto from_level = [](uint64_t l) { return BindTexture{nx::gpu::Stage::fragment, 0, 2 | (l + 1) << 20}; };
    const std::vector<Command> chain{level(0), use_known, quad, use_reader, level(1), from_level(0), quad, level(2), from_level(1), quad, level(1), from_level(2), quad};
    replayed(chain);
    const auto levels = replayed(chain);
    same("levels drawn from one another", "copies", levels.copies, 0);
    same("levels drawn from one another", "barrier commands", levels.barriers, levels.passes + 1);  // (one before each, and one at the end)
    same("a level drawn from itself", "copies", replayed({level(1), use_reader, from_level(1), quad}).copies, 1);

    // What lies behind something drawn already isn't shaded, whatever the program: the alpha test and the depth that every
    // program of the game's brings along would have the GPU shade first and look afterwards (render-63). (A processor
    // drawing in the graphics card's place may count otherwise.)
    if (display.gpu().properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
        SetColorState greater;
        greater.alpha_func = 5;
        const Command hidden = SetDepthStencil{true, true, 2, false, {}, {}};  // (LESS than itself: never)
        for (const ProgramId id : {kFlat, kTested, kOwnDepth}) {
            const std::vector<Command> twice{a_depth, ClearDepthStencil{}, BindProgram{id}, depth_written, quad, hidden, quad, no_depth};
            replayed(twice);
            same("drawn behind itself", "pixels shaded", replayed(twice).fragments, vk_count::counts().fragments ? uint64_t{kSize} * kSize : 0);
        }
        // With an alpha test the discard has to be asked first.
        const std::vector<Command> alpha{a_depth, ClearDepthStencil{}, BindProgram{kTested}, greater, SetAlphaRef{0.5f}, depth_written, quad, no_depth, SetColorState{}};
        replayed(alpha);
        expect(replayed(alpha).fragments <= uint64_t{kSize} * kSize, "an alpha test", "pixels shaded", vk_count::counts().fragments, kSize * kSize);
    }

    // The same again: nothing made, one bind of what stays the same.
    const std::vector<Command> thrice{on_b, use_textured, read_picture, quad, quad, quad};
    for (int k = 0; k < 4; ++k) replayed(thrice);  // (each of the frames in turn has its own sets)
    const auto again = replayed(thrice);
    same("three draws alike", "draws", again.draws, 3);
    same("three draws alike", "pipelines bound", again.pipeline_binds, 1);
    same("three draws alike", "descriptors written", again.descriptor_writes, 0);
    same("three draws alike", "copies", again.copies, 0);
    for (const auto held : {vk_count::kPipelines, vk_count::kShaders, vk_count::kMemory, vk_count::kImages, vk_count::kViews, vk_count::kBuffers})
        same("three draws alike", vk_count::kHeldNames[held], again.held[held], 0);

    // The game's ground shadows: between the scene's objects one draws into the first target alone and reads another where it
    // draws. Read in place all of it is one pass, and the picture the same to the bit.
    static std::vector<uint8_t> shown(size_t{kSize} * kSize * 4);
    constexpr TextureId kShown = 0x900, kPlaces = 0x910;
    constexpr ProgramId kPlace = 7;
    nx::gpu::ShaderInfo place_vs, place_fs;
    place_vs.stage = nx::gpu::Stage::vertex, place_vs.spirv = kPlaceVert, place_vs.input_mask = 1;
    place_fs.stage = nx::gpu::Stage::fragment, place_fs.spirv = kPlaceFrag, place_fs.uniform_buffers = kTint, place_fs.textures = kTex, place_fs.fragment_output_map = 0xF;
    const ShaderStage place_stages[] = {{&place_vs, nullptr}, {&place_fs, nullptr}};
    create_program(kPlace, place_stages);
    TextureDesc into = visible;
    into.memory = shown.data();
    create_texture(kShown, into);
    TextureDesc places;
    places.nvn_format = 0x25, places.width = places.height = kSize, places.render_target = true;
    create_texture(kPlaces, places);
    register_texture(1, 4, kPlaces, {});
    SamplerDesc nearest;
    nearest.min_filter = nearest.mag_filter = 0;
    register_sampler(2, 5, nearest);
    alignas(16) static float moved[8] = {};
    alignas(16) static float slanted[4][8];
    std::ranges::copy(std::as_bytes(std::span(g_vertices)), std::as_writable_bytes(std::span(slanted)).begin());
    Command scene_targets = kept.keep(SetRenderTargets{{kShown, kPlaces}, kDepth, {}});
    const Command shown_alone = kept.keep(SetRenderTargets{{kShown}, 0, {}});
    const auto uniforms = [](const float* at, uint32_t size) { return BindUniformBuffer{nx::gpu::Stage::fragment, 0, reinterpret_cast<const uint8_t*>(at), size}; };
    const Command everywhere = SetScissor{{0, 0, kSize, kSize}}, left = SetScissor{{0, 0, kSize / 2, kSize}}, top = SetScissor{{0, 0, kSize, kSize / 3}};
    const auto shadowed = [&](const Command& between, const float* from, const std::vector<Command>& last = {}) {
        const std::vector<Command> shadow{shown_alone, BindProgram{kPlace}, uniforms(moved, sizeof moved), BindTexture{nx::gpu::Stage::fragment, 0, 4 | uint64_t{5} << 20},
                                          BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(from), sizeof slanted}, blending, adding, no_depth, quad};
        const std::vector<Command> scene{scene_targets, plain, copying, BindVertexBuffer{0, reinterpret_cast<const uint8_t*>(g_vertices), sizeof g_vertices},
                                         uniforms(g_tint, sizeof g_tint), use_known};
        std::vector<Command> all{scene_targets, everywhere, ClearColor{0, {0.1f, 0.2f, 0.3f, 1}, 0xF}, ClearColor{1, {0.25f, 0, 0, 1}, 0xF}, ClearDepthStencil{}, use_known, half,
                                 left, ClearColor{1, {0.5f, 0, 0, 1}, 0xF}, everywhere};
        const auto more = [&](const std::vector<Command>& c) { all.insert(all.end(), c.begin(), c.end()); };
        more(shadow), more(scene);
        more({between, top, ClearColor{1, {0.75f, 0, 0, 1}, 0xF}, quad, everywhere});  // (drawn into again after it was read)
        more(shadow), more(shadow), more(scene), more({half}), more(last);
        std::ranges::fill(shown, uint8_t{0});
        return replayed(all);
    };
    const bool can = display.gpu().local_read && display.gpu().independent_blend;
    const auto settled = [&](const Command& between, const float* from, uint64_t passes) {  // (the pipeline is built by a worker)
        vk_count::Counts c;
        for (int k = 0; k < 500; ++k) {
            c = shadowed(between, from);
            if (c.passes == passes) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return c;
    };
    set_read_in_place(false);
    shadowed(no_depth, g_vertices[0]);
    const auto by_turns = shadowed(no_depth, g_vertices[0]);
    const std::vector<uint8_t> right = shown;
    same("ground shadows, not read in place", "passes", by_turns.passes, 5);
    same("ground shadows, not read in place", "shades of grey", uint64_t(right[0] != right[4 * (kSize - 1)] && right[0] != right[size_t{4} * kSize * (kSize - 1)]), 1);
    set_read_in_place(true);
    if (can) {
        const auto once = settled(no_depth, g_vertices[0], 1);
        check("ground shadows read in place", once, {1, 0, 0, 3, 3});
        same("ground shadows read in place", "the picture as it was", uint64_t(shown == right), 1);
        shadowed(no_depth, g_vertices[0]);
        same("ground shadows read in place", "descriptors written", shadowed(no_depth, g_vertices[0]).descriptor_writes, 0);
    }
    if (can) {  // (the same shadow in a pass with one more target: another pipeline)
        const Command before = std::exchange(scene_targets, kept.keep(SetRenderTargets{{kShown, kPlaces, kC}, kDepth, {}}));
        same("ground shadows with a third target", "passes", settled(no_depth, g_vertices[0], 1).passes, 1);
        same("ground shadows with a third target", "the picture as it was", uint64_t(shown == right), 1);
        scene_targets = before;
        same("ground shadows with two again", "passes", settled(no_depth, g_vertices[0], 1).passes, 1);
        same("ground shadows with two again", "the picture as it was", uint64_t(shown == right), 1);
    }
    // Read a little beside the pixel, or with a corner behind the camera, or over a part of the target: as ever.
    const auto as_ever = [&](const char* what, const Command& between, const float* from) {
        set_read_in_place(false);
        shadowed(between, from);
        const std::vector<uint8_t> wanted = shown;
        set_read_in_place(true);
        vk_count::Counts c;
        for (int k = 0; k < 4; ++k) c = shadowed(between, from);
        same(what, "passes", c.passes, 5);
        same(what, "the picture as it was", uint64_t(shown == wanted), 1);
    };
    moved[4] = 0.25f;
    as_ever("read beside the pixel", no_depth, g_vertices[0]);
    moved[4] = 0;
    slanted[1][3] = -1;
    as_ever("a corner behind the camera", no_depth, slanted[0]);
    {
        set_read_in_place(false);
        const Command small = SetViewport{0, 0, kSize / 2, kSize};
        shadowed(small, g_vertices[0]);
        const std::vector<uint8_t> wanted = shown;
        set_read_in_place(true);
        for (int k = 0; k < 4; ++k) shadowed(small, g_vertices[0]);
        same("a viewport of half the target", "the picture as it was", uint64_t(shown == wanted), 1);
    }

    // Nor where the pass reads the depth it tests against, nor with more than one sample a pixel.
    const auto either_way = [&](const char* what, const std::vector<Command>& commands, uint64_t least) {
        set_read_in_place(false);
        std::ranges::fill(shown, uint8_t{0});
        replayed(commands);
        const uint64_t passes = replayed(commands).passes;
        const std::vector<uint8_t> wanted = shown;
        set_read_in_place(true);
        vk_count::Counts c;
        for (int k = 0; k < 4; ++k) {
            std::ranges::fill(shown, uint8_t{0});
            c = replayed(commands);
        }
        expect(passes >= least, what, "passes, not read in place", passes, least);
        same(what, "passes", c.passes, passes);
        same(what, "the picture as it was", uint64_t(shown == wanted), 1);
    };
    const std::vector<Command> shadow_alone{BindProgram{kPlace}, uniforms(moved, sizeof moved), blending, adding, no_depth, quad};
    const auto joined = [](std::vector<Command> a, const std::vector<Command>& b, const std::vector<Command>& c) {
        a.insert(a.end(), b.begin(), b.end());
        a.insert(a.end(), c.begin(), c.end());
        return a;
    };
    const std::vector<Command> back{plain, copying, uniforms(g_tint, sizeof g_tint), use_known};
    register_texture(1, 7, kDepth, {});
    either_way("ground shadows in a pass that reads its depth",
               joined({scene_targets, ClearColor{0, {0.1f, 0.2f, 0.3f, 1}, 0xF}, ClearColor{1, {0.25f, 0, 0, 1}, 0xF}, ClearDepthStencil{}, use_reader, depth_tested,
                       BindTexture{nx::gpu::Stage::fragment, 0, 7}, half, shown_alone, BindTexture{nx::gpu::Stage::fragment, 0, 4 | uint64_t{5} << 20}},
                      shadow_alone, joined({scene_targets}, back, {depth_tested, half, no_depth})),
               3);
    constexpr TextureId kManyA = 0x930, kManyB = 0x940;
    TextureDesc many = places;
    many.samples = 4;
    create_texture(kManyA, many), create_texture(kManyB, many);
    register_texture(1, 8, kManyB, {});
    const Command many_targets = kept.keep(SetRenderTargets{{kManyA, kManyB}, 0, {}}), many_alone = kept.keep(SetRenderTargets{{kManyA}, 0, {}});
    either_way("ground shadows with four samples a pixel",
               joined({many_targets, ClearColor{0, {0.1f, 0.2f, 0.3f, 1}, 0xF}, ClearColor{1, {0.25f, 0, 0, 1}, 0xF}, use_known, half, many_alone,
                       BindTexture{nx::gpu::Stage::fragment, 0, 8 | uint64_t{5} << 20}},
                      shadow_alone, joined({many_targets}, back, {half})),
               3);
    constexpr VkImageUsageFlags attachment_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageFormatProperties limits{};
    if (vkGetPhysicalDeviceImageFormatProperties(display.gpu().physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                                                 VK_IMAGE_TILING_OPTIMAL, attachment_usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, &limits) == VK_SUCCESS &&
        (limits.sampleCounts & VK_SAMPLE_COUNT_4_BIT)) {
        const Command mixed_colors = kept.keep(SetRenderTargets{{kManyA, kB}, 0, {}});
        const Command mixed_depth = kept.keep(SetRenderTargets{{kManyA}, kDepth, {}});
        const auto rejected = replayed({mixed_colors, clear, use_flat, quad, mixed_depth, ClearDepthStencil{}, quad});
        same("mixed attachment sample counts", "Vulkan rendering passes submitted", rejected.passes, 0);
        const auto restored = replayed({many_alone, clear, use_flat, quad});
        same("matching samples again after a refused pass", "Vulkan rendering passes submitted", restored.passes, 1);
    }
    destroy_texture(kManyA), destroy_texture(kManyB);

    VkImageFormatProperties one_dimensional{};
    if (vkGetPhysicalDeviceImageFormatProperties(display.gpu().physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_1D,
                                                VK_IMAGE_TILING_OPTIMAL, attachment_usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                                &one_dimensional) == VK_SUCCESS && one_dimensional.maxMipLevels >= 2) {
        static PFN_vkCreateImageView make_view = nullptr;
        static uint32_t mip_views = 0;
        mip_views = 0;
        make_view = std::exchange(vkCreateImageView, +[](VkDevice device, const VkImageViewCreateInfo* view,
                                                        const VkAllocationCallbacks* allocator, VkImageView* handle) {
            const VkResult result = make_view(device, view, allocator, handle);
            if (result == VK_SUCCESS && view->viewType == VK_IMAGE_VIEW_TYPE_1D && view->subresourceRange.baseMipLevel == 1) ++mip_views;
            return result;
        });
        constexpr TextureId kStrip = 0x950;
        TextureDesc strip = places;
        strip.dim = Dim::D1, strip.height = 1, strip.levels = 2;
        create_texture(kStrip, strip);
        SetRenderTargets lower{{kStrip}, 0, {}};
        lower.views[0].level = 1;
        const auto cleared = replayed({kept.keep(lower), clear});
        vkCreateImageView = make_view;
        same("one-dimensional attachment mip", "typed Vulkan mip views", mip_views, 1);
        same("one-dimensional attachment mip", "passes with a clear", cleared.all_targets().cleared, 1);
        destroy_texture(kStrip);
    }

    vk_count::unwatch();

    // The device lost in the middle of such a pass: on the next one the picture is the same again.
    if (can) {
        static PFN_vkCmdBeginRendering begin = nullptr;
        static PFN_vkCmdEndRendering end = nullptr;
        static PFN_vkCreateSampler create_sampler = nullptr;
        static bool in_pass = false, lost_in_pass = false;
        static uint64_t passes = 0;
        const auto counted = +[](VkCommandBuffer c, const VkRenderingInfo* i) { in_pass = true, ++passes, begin(c, i); };
        begin = std::exchange(vkCmdBeginRendering, counted);
        end = std::exchange(vkCmdEndRendering, +[](VkCommandBuffer c) { in_pass = false, end(c); });
        create_sampler = std::exchange(vkCreateSampler, +[](VkDevice, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler*) -> VkResult {
            lost_in_pass = in_pass;
            return VK_ERROR_DEVICE_LOST;
        });
        SamplerDesc fresh;
        fresh.min_lod = 0.125f;
        register_sampler(2, 6, fresh);
        const bool was = qilin::host::throw_lost(true);
        bool lost = false;
        try {
            // (A shadow, and then a draw with a sampler that is made for it.)
            shadowed(no_depth, g_vertices[0], {use_textured, BindTexture{nx::gpu::Stage::fragment, 0, 1 | uint64_t{6} << 20}, quad});
        } catch (const qilin::host::DeviceLost&) {
            lost = true;
        }
        vkCmdBeginRendering = begin, vkCmdEndRendering = end, vkCreateSampler = create_sampler;
        qilin::host::throw_lost(was);
        same("ground shadows, the device lost", "in the middle of the pass", uint64_t(lost && lost_in_pass && passes == 1), 1);
        detach(true);
        finish();
        display.renew_device();
        attach(display);
        begin = std::exchange(vkCmdBeginRendering, counted);  // (loaded anew, for the new device: vk_count's are gone)
        for (int k = 0; k < 500; ++k) {
            passes = 0;
            shadowed(no_depth, g_vertices[0]);
            if (passes == 1) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        vkCmdBeginRendering = begin;
        same("ground shadows on the next device", "passes", passes, 1);
        same("ground shadows on the next device", "the picture as it was", uint64_t(shown == right), 1);
    }

    // Course after course, each with textures, targets and samplers of its own: no more is alive after 300 than after 60.
    AliveMemory::set(), AliveImages::set(), AliveViews::set(), AliveBuffers::set(), AlivePools::set(), AliveSamplers::set();
    std::array<int64_t, 6> early{};
    for (uint32_t course = 1; course <= 300; ++course) {
        const auto id = [&](uint32_t k) { return TextureId{0x10000} + (course % 7) * 0x100 + k; };  // (addresses come again)
        TextureDesc own = picture, drawn_into;
        drawn_into.nvn_format = 0x25, drawn_into.width = drawn_into.height = kSize, drawn_into.render_target = true;
        std::vector<Command> play;
        for (uint32_t k = 0; k < 12; ++k) {
            create_texture(id(k), own), create_texture(id(0x40 + k), drawn_into);
            register_texture(1, 32 + k, id(k), {}), register_texture(1, 64 + k, id(0x40 + k), {});
            SamplerDesc sampler;
            sampler.min_lod = float(course * 12 + k) / 256.0f;
            register_sampler(2, 8 + k, sampler);
        }
        for (uint32_t k = 0; k < 12; ++k)
            for (const Command& c : {Command(kept.keep(SetRenderTargets{{id(0x40 + k)}, 0, {}})), use_known, quad, use_reader,
                                     Command(BindTexture{nx::gpu::Stage::fragment, 0, (32 + k) | uint64_t(8 + k) << 20}), quad,
                                     Command(BindTexture{nx::gpu::Stage::fragment, 0, (64 + k) | uint64_t(8 + k) << 20}), quad})
                play.push_back(c);
        for (int frame = 0; frame < 3; ++frame) replayed(play);
        for (uint32_t k = 0; k < 12; ++k) destroy_texture(id(k)), destroy_texture(id(0x40 + k));
        if (course == 60) std::copy_n(std::begin(g_alive), early.size(), early.begin());
    }
    constexpr const char* kAlive[] = {"graphics memory", "images", "views", "buffers", "descriptor pools", "samplers"};
    for (size_t k = 0; k < early.size(); ++k)
        expect(g_alive[k] <= early[k], "240 more courses", kAlive[k], uint64_t(g_alive[k] - early[k]), 0);
    AliveMemory::unset(), AliveImages::unset(), AliveViews::unset(), AliveBuffers::unset(), AlivePools::unset(), AliveSamplers::unset();

    finish();
    for (const bool fail_bind : {true, false}) {
        constexpr TextureId interrupted = 0xA200;
        TextureDesc desc;
        desc.nvn_format = 0x25;
        desc.width = desc.height = 16;
        desc.render_target = true;
        create_texture(interrupted, desc);
        ClearTexture clear_interrupted;
        clear_interrupted.texture = interrupted;
        clear_interrupted.rect = {0, 0, 16, 16};
        const int64_t memory_before = g_alive[0], images_before = g_alive[1];
        AliveMemory::set(), AliveImages::set();
        const auto bind = vkBindImageMemory;
        const auto view = vkCreateImageView;
        if (fail_bind) vkBindImageMemory = +[](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) { return VK_ERROR_DEVICE_LOST; };
        else vkCreateImageView = +[](VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView*) {
            return VK_ERROR_DEVICE_LOST;
        };
        const bool was = qilin::host::throw_lost(true);
        bool lost = false;
        try {
            replayed({clear_interrupted});
        } catch (const qilin::host::DeviceLost& error) {
            lost = error.result == VK_ERROR_DEVICE_LOST;
        }
        qilin::host::throw_lost(was);
        vkBindImageMemory = bind;
        vkCreateImageView = view;
        const char* scene = fail_bind ? "image bind interrupted" : "image view interrupted";
        same(scene, "device loss reported", lost, true);
        same(scene, "unpublished images left alive", uint64_t(g_alive[1] - images_before), 0);
        same(scene, "unpublished allocations left alive", uint64_t(g_alive[0] - memory_before), 0);
        AliveMemory::unset(), AliveImages::unset();
        detach(true);
        display.renew_device();
        attach(display);
        destroy_texture(interrupted);
        finish();
    }
    {
        // Force the uniform sets for this fresh store to use frame-local pools.
        auto& limit = display.gpu().properties.limits.maxDescriptorSetUniformBuffersDynamic;
        const uint32_t original_limit = std::exchange(limit, 0);
        const std::vector<Command> draw{on_a, clear, use_flat, quad};
        static PFN_vkResetDescriptorPool real_reset = nullptr;
        static PFN_vkDestroyDescriptorPool real_destroy = nullptr;
        static VkDescriptorPool failed_pool = VK_NULL_HANDLE;
        static VkResult injected = VK_SUCCESS;
        static unsigned resets = 0, failed_pool_destroys = 0;
        real_reset = std::exchange(vkResetDescriptorPool, +[](VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
            ++resets;
            if (injected != VK_SUCCESS) {
                failed_pool = pool;
                return std::exchange(injected, VK_SUCCESS);
            }
            return real_reset(device, pool, flags);
        });
        real_destroy = std::exchange(vkDestroyDescriptorPool,
            +[](VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks* callbacks) {
                if (pool && pool == failed_pool) ++failed_pool_destroys;
                real_destroy(device, pool, callbacks);
            });
        injected = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        replayed(draw);
        same("descriptor pool out of memory", "failed pool discarded", failed_pool_destroys, 1);
        resets = 0;
        for (int i = 0; i < 3; ++i) replayed(draw);
        expect(resets >= 3, "descriptor pool out of memory", "subsequent frames reset their pools", resets, 3);
        limit = original_limit;

        injected = VK_ERROR_DEVICE_LOST;
        const bool was = qilin::host::throw_lost(true);
        bool lost = false;
        try {
            replayed(draw);
        } catch (const qilin::host::DeviceLost& error) {
            lost = error.result == VK_ERROR_DEVICE_LOST && std::string_view(error.call) == "vkResetDescriptorPool";
        }
        qilin::host::throw_lost(was);
        same("descriptor pool device loss", "reset reports the loss", lost, true);
        const auto before_detach = resets;
        detach(true);
        same("descriptor pool device loss", "no resets during lost-device cleanup", resets, before_detach);
        vkResetDescriptorPool = real_reset;
        vkDestroyDescriptorPool = real_destroy;
        display.renew_device();
        attach(display);
        check_descriptor_fallback(draw);
        replayed(draw);
    }
    detach();
    if (failures) return 1;
    std::puts("work_test: all passed");
    return 0;
}
