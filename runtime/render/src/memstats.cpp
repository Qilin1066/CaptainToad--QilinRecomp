// TOAD_VK_MEMSTATS=<n>: what the renderer holds on the device, logged every n presents (1: every 600), one line:
//
//   vk memstats @<present>: heaps <heap>:<used>/<budget>MiB ... | allocs <n> (blocks <n> <MiB> <used MiB> dedicated
//   <n> <MiB>, <placed> placed) | images <n> <MiB> views <n> |
//   textures <n> (<with an image>) feedback <n> | buffers upload <n> <MiB> big <n> <MiB> readback <n> <MiB> |
//   descriptor pools <n> | samplers <n> | pipelines <graphics> compute <n> libraries <n> clear <n> |
//   modules <n> layouts <n> | programs <n> | pool entries <textures> <samplers> | retired <n>
//
// The heaps' figures are the driver's (VK_EXT_memory_budget, the whole process's use of each heap) where the device
// has it, else what the renderer allocated itself. "allocs" counts the renderer's own vkAllocateMemory's (its memory
// pool's blocks and dedicated allocations, memory_pool.hpp): drivers allow as few as 4096 in all; "placed" is the
// images and buffers in them. Over a long run a number that only ever grows is a leak.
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
    for (const auto& [id, t] : textures()) {
        image(t.gpu);
        with_image += t.gpu ? 1 : 0;
    }
    for (const auto& [id, t] : feedback_copies_) image(t.gpu);
    for (const GpuImage& img : shown_) image(img);
    for (const GpuImage* img : {&dummy_1d_, &dummy_2d_, &dummy_3d_}) image(*img);
    views += dummy_views_.size();

    Tally upload, big, readback;
    uint64_t pools = 0, retired = 0, buffer_views = 0;
    for (const Frame& f : frames_) {
        for (const PoolBuffer& b : f.chunks) upload.add(b.size);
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
    std::fprintf(stderr,
                 "vk memstats @%llu: heaps%s MiB | images by heap%s MiB | allocs %llu (blocks %llu %.1f MiB %.1f used"
                 " dedicated %llu %.1f MiB, %llu placed) | images %llu %.1f MiB views %llu"
                 " | textures %zu (%llu) feedback %zu | buffers upload %llu %.1f MiB big %llu %.1f MiB readback %llu"
                 " %.1f MiB texel views %llu | descriptor pools %llu | samplers %zu | pipelines %zu compute %zu"
                 " libraries %zu clear %zu | modules %zu layouts %zu queued %zu | programs %zu | pool entries %llu %llu"
                 " | retired %llu\n",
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
                 static_cast<unsigned long long>(sampler_entries), static_cast<unsigned long long>(retired));
}

}  // namespace nx::render::detail
