// TOAD_VK_MEMSTATS=<n>: what the renderer holds on the device, logged every n presents (1: every 600), one line:
//
//   vk memstats @<present>: heaps <heap>:<used>/<budget>MiB ... | allocs <n> (blocks <n> <MiB> <used MiB> dedicated
//   <n> <MiB>, <placed> placed) | images <n> <MiB> views <n> |
//   textures <n> (<with an image>) feedback <n> | buffers upload <n> <MiB> big <n> <MiB> readback <n> <MiB> |
//   descriptor pools <n> | samplers <n> | pipelines <graphics> compute <n> libraries <n> clear <n> |
//   modules <n> layouts <n> | programs <n> | pool entries <textures> <samplers> | retired <n> |
//   by kind: targets <n> <MiB> depth <n> <MiB> textures <n> <MiB> (idle: any of these unused for 600 frames <n> <MiB>)
//   copies <n> <MiB> shown <n> <MiB> kept <n> <MiB> | most <MiB>, of blocks and dedicated memory at any one time
//
// The heaps' figures are the driver's (VK_EXT_memory_budget, the whole process's use of each heap) where the device
// has it, else what the renderer allocated itself. "allocs" counts the renderer's own vkAllocateMemory's (its memory
// pool's blocks and dedicated allocations, memory_pool.hpp): drivers allow as few as 4096 in all; "placed" is the
// images and buffers in them. Over a long run a number that only ever grows is a leak.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "pipeline_store.hpp"
#include "replayer.hpp"

namespace nx::render::detail {

namespace {

constexpr double kMiB = 1024.0 * 1024.0;

bool has_memory_budget(VkPhysicalDevice physical) {
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> exts(count);
    if (vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, exts.data()) != VK_SUCCESS) return false;
    for (const VkExtensionProperties& e : exts)
        if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) return true;
    return false;
}

struct Tally {
    uint64_t count = 0;
    VkDeviceSize bytes = 0;
    void add(VkDeviceSize b) { ++count, bytes += b; }
};

}  // namespace

VkDeviceSize Replayer::over_budget() {
    if (memory_budget_ < 0) memory_budget_ = has_memory_budget(gpu_.physical) ? 1 : 0;
    if (!memory_budget_) return 0;
    auto budget = vk<VkPhysicalDeviceMemoryBudgetPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
    auto props = vk<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
    props.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(gpu_.physical, &props);
    const uint32_t heap = gpu_.memory.memoryTypes[gpu_.memory_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)].heapIndex;
    return budget.heapUsage[heap] - std::min(budget.heapUsage[heap], budget.heapBudget[heap]);
}

void Replayer::log_memstats(uint64_t presents) {
    std::array<VkDeviceSize, VK_MAX_MEMORY_HEAPS> ours{};
    uint64_t allocs = 0, views = 0;
    Tally images;
    auto image = [&](const GpuImage& img) {
        if (!img) return;
        images.add(img.bytes);
        if (img.heap < ours.size()) ours[img.heap] += img.bytes;
        views += img.views.size() + (img.view ? 1 : 0);
    };
    uint64_t with_image = 0;
    Tally targets, depths, sampled, idle, copies, shown;
    for (const auto& [id, t] : textures()) {
        image(t.gpu), image(t.ahead);
        if (!t.gpu) continue;
        ++with_image;
        (t.gpu.aspect != VK_IMAGE_ASPECT_COLOR_BIT ? depths : t.desc.render_target || t.desc.window ? targets : sampled).add(t.gpu.bytes);
        if (t.used + 600 < recorded_) idle.add(t.gpu.bytes);
    }
    for (const auto& [id, t] : feedback_copies_)
        if (image(t.gpu); t.gpu) copies.add(t.gpu.bytes);
    image(copy_staging_);
    for (const GpuImage& img : shown_)
        if (image(img); img) shown.add(img.bytes);
    for (const GpuImage* img : {&dummy_1d_, &dummy_2d_, &dummy_3d_}) image(*img);
    views += dummy_views_.size();

    Tally upload, big, readback;
    uint64_t pools = 0, retired = 0, buffer_views = 0;
    for (const Frame& f : frames_) {
        for (const PoolBuffer& b : f.chunks) upload.add(b.size);
        if (f.card) upload.add(f.card.size);
        for (const auto* v : {&f.big, &f.big_spare})
            for (const PoolBuffer& b : *v) big.add(b.size);
        for (const auto* v : {&f.staging, &f.staging_spare})
            for (const PoolBuffer& b : *v) readback.add(b.size);
        pools += f.pools.size();
        retired += f.retired.size() + f.retired_pipelines.size() + f.retired_programs.size() +
                   f.retired_samplers.size();
        buffer_views += f.buffer_views.size();
        for (const GpuImage& img : f.retired) image(img);
    }
    if (const auto c = memory_ahead_->counts(); c.made)
        qilin::host::note("vk memstats: made ahead: %llu chunks, %llu taken, %llu blocks for images", static_cast<unsigned long long>(c.made),
                          static_cast<unsigned long long>(c.taken), static_cast<unsigned long long>(c.image_blocks));
    if (targets_made_)
        qilin::host::note("vk memstats: targets made ahead: %llu, %llu taken", static_cast<unsigned long long>(targets_made_),
                          static_cast<unsigned long long>(targets_taken_));
    pools += set_cache_.pools.size();
    const MemoryPool::Counts mc = memory_->counts();
    allocs = mc.blocks + mc.dedicated;

    uint64_t texture_entries = 0, sampler_entries = 0;
    for (const auto& [pool, entries] : texture_pools_) texture_entries += entries.size();
    for (const auto& [pool, entries] : sampler_pools_) sampler_entries += entries.size();

    // The heaps: the driver's view where it gives one.
    if (memory_budget_ < 0) memory_budget_ = has_memory_budget(gpu_.physical) ? 1 : 0;
    std::string heaps;
    const VkPhysicalDeviceMemoryProperties& mp = gpu_.memory;
    if (memory_budget_ == 1) {
        auto budget = vk<VkPhysicalDeviceMemoryBudgetPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
        auto props = vk<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
        props.pNext = &budget;
        vkGetPhysicalDeviceMemoryProperties2(gpu_.physical, &props);
        for (uint32_t h = 0; h < mp.memoryHeapCount; ++h) {
            char part[96];
            std::snprintf(part, sizeof part, " %u%s:%.1f/%.1f", h,
                          (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "d" : "h",
                          double(budget.heapUsage[h]) / kMiB, double(budget.heapBudget[h]) / kMiB);
            heaps += part;
        }
    }
    // The renderer's own images by heap (its buffers are all host-visible).
    std::string own;
    for (uint32_t h = 0; h < mp.memoryHeapCount; ++h) {
        if (!ours[h]) continue;
        char part[48];
        std::snprintf(part, sizeof part, " %u:%.1f", h, double(ours[h]) / kMiB);
        own += part;
    }

    const PipelineStore::ObjectCounts pc = store_->object_counts();
    qilin::host::note("vk memstats @%llu: heaps%s MiB | images by heap%s MiB | allocs %llu (blocks %llu %.1f MiB %.1f used"
                 " dedicated %llu %.1f MiB, %llu placed) | images %llu %.1f MiB views %llu"
                 " | textures %zu (%llu) feedback %zu | buffers upload %llu %.1f MiB big %llu %.1f MiB readback %llu"
                 " %.1f MiB texel views %llu | descriptor pools %llu | samplers %zu | pipelines %zu compute %zu"
                 " libraries %zu clear %zu | modules %zu layouts %zu queued %zu | programs %zu | pool entries %llu %llu"
                 " | retired %llu"
                 " | by kind: targets %llu %.1f MiB depth %llu %.1f textures %llu %.1f (idle %llu %.1f) copies %llu %.1f"
                 " shown %llu %.1f kept %llu %.1f | most %.1f MiB",
                 static_cast<unsigned long long>(presents), heaps.empty() ? " (no budget)" : heaps.c_str(),
                 own.c_str(), static_cast<unsigned long long>(allocs), static_cast<unsigned long long>(mc.blocks),
                 double(mc.block_bytes) / kMiB, double(mc.used_bytes) / kMiB,
                 static_cast<unsigned long long>(mc.dedicated), double(mc.dedicated_bytes) / kMiB,
                 static_cast<unsigned long long>(mc.allocations), static_cast<unsigned long long>(images.count),
                 double(images.bytes) / kMiB, static_cast<unsigned long long>(views), textures().size(),
                 static_cast<unsigned long long>(with_image), feedback_copies_.size(),
                 static_cast<unsigned long long>(upload.count), double(upload.bytes) / kMiB,
                 static_cast<unsigned long long>(big.count), double(big.bytes) / kMiB,
                 static_cast<unsigned long long>(readback.count), double(readback.bytes) / kMiB,
                 static_cast<unsigned long long>(buffer_views), static_cast<unsigned long long>(pools),
                 samplers_.size(), pc.graphics, pc.compute, pc.libraries, clear_pipelines_.size(), pc.modules,
                 pc.layouts, pc.queued, programs_.size(), static_cast<unsigned long long>(texture_entries),
                 static_cast<unsigned long long>(sampler_entries), static_cast<unsigned long long>(retired),
                 static_cast<unsigned long long>(targets.count), double(targets.bytes) / kMiB,
                 static_cast<unsigned long long>(depths.count), double(depths.bytes) / kMiB,
                 static_cast<unsigned long long>(sampled.count), double(sampled.bytes) / kMiB,
                 static_cast<unsigned long long>(idle.count), double(idle.bytes) / kMiB,
                 static_cast<unsigned long long>(copies.count), double(copies.bytes) / kMiB,
                 static_cast<unsigned long long>(shown.count), double(shown.bytes) / kMiB,
                 static_cast<unsigned long long>(kept_.count), double(kept_.bytes) / kMiB, double(mc.most_bytes) / kMiB);
}

}  // namespace nx::render::detail
