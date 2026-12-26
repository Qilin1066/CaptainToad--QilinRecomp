// The renderer's memory and its bounds (src/memory_pool.hpp, src/bounded.hpp):
// 1. without a GPU: placement within a block (alignment, padding, merging, no overlaps under random use), the upload
//    chunks a spike made trimmed back, the sampler cache's limit, border colours, polygon offset on a float depth
//    fallback;
// 2. on a device of its own: images and buffers placed in shared blocks, never an image and a buffer in one block,
//    each at its alignment and apart from the others; large ones on their own; mapped bytes; empty blocks freed.
// Exit 77 (skipped) without a Vulkan 1.3 device for part 2.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <utility>
#include <vector>

#include "bounded.hpp"
#include "dynamic_state.hpp"
#include "memory_pool.hpp"
#include "own_device.hpp"

namespace {

using namespace nx::render::detail;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("memory_test: FAILED %s\n", what);
        ++failures;
    }
}

// ---- 1. without a GPU -------------------------------------------------------------------------------------------

void test_block_space() {
    BlockSpace b(1024);
    const auto a = b.take(100, 1), c = b.take(10, 64);
    expect(a && *a == 0, "space: the first fit at 0");
    expect(c && *c == 128, "space: aligned past the first (64)");
    expect(b.used() == 110 && b.free_ranges() == 2, "space: the padding before it left free");
    const auto d = b.take(20, 4);
    expect(d && *d == 100, "space: the padding used by a later fit");
    expect(!b.take(2000, 1), "space: more than there is: none");
    expect(!b.take(1, 3), "space: invalid alignment cannot return a misleading offset");
    expect(!b.give(1020, 8) && !b.give(UINT64_MAX - 2, 8), "space: an out-of-bounds return is refused");
    expect(b.give(*a, 100) && !b.give(*a, 100) && !b.give(99, 2),
           "space: a repeated or partially overlapping return leaves the free list alone");
    expect(b.used() == 30, "space: refused returns leave accounting intact");
    b.give(*d, 20);
    b.give(*c, 10);
    expect(b.empty() && b.free_ranges() == 1 && b.largest_free() == 1024, "space: all given back, one range again");
    const auto whole = b.take(1024, 256);
    expect(whole && *whole == 0 && !b.take(1, 1), "space: the whole block, then nothing");
    b.give(*whole, 1024);
    expect(!b.take(0, 1), "space: nothing asked for: none");


    BlockSpace huge(UINT64_MAX);
    expect(huge.take(UINT64_MAX / 2 + 2, 1) == 0 &&
           !huge.take(1, VkDeviceSize{1} << 63), "space: alignment cannot wrap through zero");
    expect(huge.take(1, 1) == UINT64_MAX / 2 + 2, "space: the unaligned remainder is still available");

    // Random takes and gives against a map of the bytes: never two at once on a byte, every offset aligned.
    std::mt19937 rng(7);
    constexpr VkDeviceSize kSize = 1 << 16;
    BlockSpace r(kSize);
    std::vector<uint8_t> owner(kSize);
    struct Live {
        VkDeviceSize offset, size;
    };
    std::vector<Live> live;
    bool apart = true, aligned = true;
    for (int step = 0; step < 20000; ++step) {
        if (live.empty() || rng() % 3) {
            const VkDeviceSize size = 1 + rng() % 2048, align = VkDeviceSize{1} << (rng() % 9);
            if (const auto at = r.take(size, align)) {
                aligned = aligned && *at % align == 0 && *at + size <= kSize;
                for (VkDeviceSize k = *at; k < *at + size; ++k) apart = apart && !owner[k], owner[k] = 1;
                live.push_back({*at, size});
            }
        } else {
            const size_t k = rng() % live.size();
            for (VkDeviceSize x = live[k].offset; x < live[k].offset + live[k].size; ++x) owner[x] = 0;
            r.give(live[k].offset, live[k].size);
            live[k] = live.back();
            live.pop_back();
        }
    }
    expect(apart && aligned, "space: random use: never overlapping, always aligned");
    for (const Live& l : live) r.give(l.offset, l.size);
    expect(r.empty() && r.free_ranges() == 1 && r.largest_free() == kSize, "space: random use: merged back whole");
}

void test_upload_trim() {
    constexpr uint32_t kWindow = UploadTrim::kWindow;
    {  // A spike (one use needing 12 chunks), then 2 a use: kept through its window, trimmed at the end of the next.
        UploadTrim t;
        size_t have = t.keep(12, 12);
        uint32_t uses = 1;
        while (have > UploadTrim::kReserve && uses < 3 * kWindow) have = t.keep(2, have), ++uses;
        expect(have == UploadTrim::kReserve && uses == 2 * kWindow, "upload: a spike's chunks trimmed a window later");
    }
    {  // Steady use keeps what it uses.
        UploadTrim t;
        size_t have = 5;
        for (uint32_t k = 0; k < 3 * kWindow; ++k) have = t.keep(5, have);
        expect(have == 5, "upload: steady use keeps what it uses");
    }
    {  // A window's peak is kept through the next window, then what that one needed.
        UploadTrim t;
        size_t have = 7;
        for (uint32_t k = 0; k < kWindow; ++k) have = t.keep(k == 10 ? 7 : 3, have);
        expect(have == 7, "upload: the window's peak kept");
        for (uint32_t k = 0; k < kWindow; ++k) have = t.keep(3, have);
        expect(have == 3, "upload: then the next window's");
    }
    {  // Idle: the reserve.
        UploadTrim t;
        size_t have = 4;
        for (uint32_t k = 0; k < kWindow; ++k) have = t.keep(0, have);
        expect(have == UploadTrim::kReserve, "upload: idle: the reserve");
    }
}

VkSampler fake(uintptr_t n) { return reinterpret_cast<VkSampler>(n); }

void test_sampler_cache() {
    SamplerCache c(4);
    auto key = [](uint8_t n) {
        SamplerCache::Key k{};
        k[0] = n;
        return k;
    };
    const VkSampler keep = fake(0x100);
    expect(!c.add(key(0), keep, VK_NULL_HANDLE), "samplers: room for a stand-in");
    for (uint8_t n = 1; n < 4; ++n)
        expect(!c.add(key(n), fake(0x100 + n), keep), "samplers: nothing evicted below the limit");
    expect(c.find(key(2)) == fake(0x102), "samplers: lookup refreshes the oldest entry's recency");
    expect(c.add(key(9), fake(0x109), keep) == fake(0x101) && c.size() == 4,
           "samplers: the least recently used non-stand-in is retired");
    expect(c.find(key(0)) == keep && c.find(key(9)) == fake(0x109) && c.find(key(2)) == fake(0x102) && !c.find(key(1)),
           "samplers: the stand-in, the newly added sampler and recent hits stay");
    bool kept = true;
    for (uint8_t n = 10; n < 200; ++n) kept &= c.add(key(n), fake(0x100 + n), keep) != keep;
    expect(kept && c.size() <= 4, "samplers: the stand-in survives repeated retirement");

    VkSamplerCreateInfo a{};
    VkSamplerCreateInfo b = a;
    b.mipLodBias = -0.0f;
    b.compareOp = VK_COMPARE_OP_GREATER;
    b.borderColor = VK_BORDER_COLOR_INT_OPAQUE_WHITE;
    b.maxAnisotropy = 4.0f;
    expect(SamplerCache::key(a) == SamplerCache::key(b), "samplers: unused fields and signed zeros share a key");
    a.compareEnable = b.compareEnable = true;
    expect(SamplerCache::key(a) != SamplerCache::key(b), "samplers: an enabled comparison contributes to the key");
    b.compareOp = a.compareOp;
    a.addressModeW = b.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    expect(SamplerCache::key(a) != SamplerCache::key(b), "samplers: a sampled border contributes to the key");
    const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
    a.borderColor = b.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    expect(SamplerCache::key(a, 0, red) != SamplerCache::key(b, 0, blue) &&
               SamplerCache::key(a, 0, red) == SamplerCache::key(b, 0, red),
           "samplers: a custom border's colour contributes to the key");
}

// Border colours (border_color): Vulkan's own three where the colour is one of them, any other as a custom one where
// the device can, else the nearest of the three (only black and white were ever chosen, by red, green and blue alone).
void test_border_color() {
    const float clear[4] = {0, 0, 0, 0}, black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
    expect(border_color(clear, true) == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK &&
               border_color(black, true) == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK &&
               border_color(white, true) == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE,
           "border: Vulkan's three colours need no custom one");
    const float grey[4] = {0.5f, 0.5f, 0.5f, 1}, half_black[4] = {0, 0, 0, 0.25f}, faint[4] = {0.1f, 0.1f, 0.1f, 0.2f};
    expect(border_color(grey, true) == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT &&
               border_color(half_black, true) == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT,
           "border: any other colour is a custom one where the device has them");
    expect(border_color(half_black, false) == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK &&
               border_color(faint, false) == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
           "border: without them a nearly clear black is transparent (it was opaque black, or white)");
    const float near_white[4] = {0.9f, 0.95f, 1, 1}, dark[4] = {0.2f, 0.1f, 0.1f, 1};
    expect(border_color(near_white, false) == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE &&
               border_color(dark, false) == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
           "border: without them a dark colour is black and a light one white (any red, green or blue was white)");
    const float odd[4] = {std::numeric_limits<float>::quiet_NaN(), 2, -1, 1};
    expect(border_color(odd, true) == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT && border_color(odd, false) != VK_BORDER_COLOR_FLOAT_CUSTOM_EXT,
           "border: out-of-range and NaN channels are never taken for a standard colour");
}

// Polygon offset on the depth fallback (depth_bias_units): the console's 24-bit steps where the attachment is a float
// one, its 16-bit ones scaled to 2^-24 steps; a real float depth and a UNORM attachment keep the game's constant.
void test_depth_bias_units() {
    expect(unorm_depth_bits(0x32) == 16 && unorm_depth_bits(0x33) == 24 && unorm_depth_bits(0x35) == 24 &&
               unorm_depth_bits(0x34) == 0 && unorm_depth_bits(0x36) == 0 && unorm_depth_bits(0) == 0,
           "depth bias: the console's UNORM depth formats and their bits");
    DepthBiasUnits u = depth_bias_units(2.0f, 24, true, true);
    expect(u.constant == 2.0f && u.force_unorm, "depth bias: a D24 fallback forces UNORM steps of 2^-24 where it can");
    u = depth_bias_units(2.0f, 24, true, false);
    expect(u.constant == 2.0f && !u.force_unorm, "depth bias: without the extension the format's own steps");
    u = depth_bias_units(1.5f, 16, true, true);
    expect(u.constant == 1.5f * 256.0f && u.force_unorm, "depth bias: 16-bit steps in 2^-24 ones");
    u = depth_bias_units(3.0f, 0, true, true);
    expect(u.constant == 3.0f && !u.force_unorm, "depth bias: the console's own float depth keeps float steps");
    u = depth_bias_units(3.0f, 24, false, true);
    expect(u.constant == 3.0f && !u.force_unorm, "depth bias: a real D24 attachment is left alone");
    u = depth_bias_units(-4.0f, 24, true, true);
    expect(u.constant == -4.0f && u.force_unorm, "depth bias: a negative offset keeps its sign");
}

// ---- 2. on a device -----------------------------------------------------------------------------------------------

struct Placed {
    Allocation a;
    VkDeviceSize alignment;
    bool linear;
};

void test_pool(qilin::host::Gpu& gpu) {
    constexpr VkDeviceSize kBlock = VkDeviceSize{4} << 20;
    std::vector<Placed> placed;
    std::vector<VkImage> images;
    std::vector<PoolBuffer> buffers;
    {
        MemoryPool pool(gpu, kBlock);
        auto image = [&](uint32_t w, uint32_t h) {
            auto ici = toad_test::make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {w, h, 1};
            ici.mipLevels = ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VkImage img = VK_NULL_HANDLE;
            if (vkCreateImage(gpu.device, &ici, nullptr, &img) != VK_SUCCESS) return false;
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(gpu.device, img, &req);
            Allocation a;
            if (pool.bind_image(img, ici.usage, a) != VK_SUCCESS) {
                vkDestroyImage(gpu.device, img, nullptr);
                return false;
            }
            images.push_back(img);
            placed.push_back({a, req.alignment, false});
            return true;
        };
        bool made = true;
        for (int k = 0; k < 24; ++k) made = made && image(64 + 16 * (k % 5), 64);
        for (int k = 0; k < 24; ++k) {
            PoolBuffer b;
            made = made && pool.host_buffer(1000 + 4096 * VkDeviceSize(k % 7), VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                                                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                             k % 2 == 1, b) == VK_SUCCESS;
            if (!b) continue;
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
            placed.push_back({b.memory, req.alignment, true});
            buffers.push_back(b);
        }
        expect(made, "pool: 24 images and 24 buffers made");
        const MemoryPool::Counts c = pool.counts();
        std::printf("memory_test: 48 resources in %llu blocks and %llu dedicated allocations\n",
                    static_cast<unsigned long long>(c.blocks), static_cast<unsigned long long>(c.dedicated));
        expect(c.allocations == 48, "pool: every one counted");
        expect(c.blocks + c.dedicated <= 8, "pool: far fewer allocations than resources");

        // Never an image and a buffer in one block; within a block, every one at its alignment and apart.
        bool kinds_apart = true, aligned = true, apart = true;
        for (size_t i = 0; i < placed.size(); ++i) {
            const Placed& p = placed[i];
            aligned = aligned && p.a.offset % std::max<VkDeviceSize>(p.alignment, 1) == 0;
            for (size_t j = i + 1; j < placed.size(); ++j) {
                const Placed& q = placed[j];
                if (p.a.memory != q.a.memory) continue;
                kinds_apart = kinds_apart && p.linear == q.linear;
                apart = apart && (p.a.offset + p.a.size <= q.a.offset || q.a.offset + q.a.size <= p.a.offset);
            }
        }
        expect(kinds_apart, "pool: images and buffers never share a block (bufferImageGranularity never applies)");
        expect(aligned && apart, "pool: each at its alignment, none overlapping");

        // Mapped bytes are each buffer's own.
        for (size_t k = 0; k < buffers.size(); ++k) std::memset(buffers[k].mapped, int(k + 1), size_t(buffers[k].size));
        bool own_bytes = true;
        for (size_t k = 0; k < buffers.size(); ++k) {
            const auto* p = static_cast<const uint8_t*>(buffers[k].mapped);
            own_bytes = own_bytes && p && p[0] == uint8_t(k + 1) && p[buffers[k].size - 1] == uint8_t(k + 1);
        }
        expect(own_bytes, "pool: each buffer's mapped bytes its own");

        // Over half a block: memory of its own.
        PoolBuffer large;
        expect(pool.host_buffer(kBlock, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, large) == VK_SUCCESS &&
                   large.memory.block == Allocation::kDedicated && large.memory.offset == 0 && large.mapped,
               "pool: a large buffer on its own");
        const uint64_t dedicated_before = pool.counts().dedicated;
        pool.destroy(large);
        expect(pool.counts().dedicated + 1 == dedicated_before, "pool: its memory freed with it");

        // Everything freed: at most one block kept per memory type and kind.
        for (VkImage img : images) vkDestroyImage(gpu.device, img, nullptr);
        for (Placed& p : placed)
            if (!p.linear) pool.free(p.a);
        for (PoolBuffer& b : buffers) pool.destroy(b);
        const MemoryPool::Counts after = pool.counts();
        expect(after.allocations == 0 && after.used_bytes == 0 && after.dedicated == 0, "pool: all given back");
        expect(after.blocks <= 3, "pool: empty blocks freed (one kept per type and kind)");

        // A block kept is used again.
        PoolBuffer again;
        expect(pool.host_buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false, again) == VK_SUCCESS &&
                   pool.counts().blocks == after.blocks,
               "pool: the kept block used again");
        pool.destroy(again);
    }  // the pool frees its blocks
}

// An image that is drawn into, bound just after buffers in the memory the CPU writes the GPU's through, keeps what is
// drawn into it (memory_pool.hpp: a driver that lost it).
void test_drawn_into(qilin::host::Gpu& gpu) {
    using toad_test::make;
    constexpr uint32_t kSide = 64, kRounds = 6;
    constexpr VkDeviceSize kBytes = VkDeviceSize{kSide} * kSide * 4;
    MemoryPool pool(gpu);
    std::vector<std::pair<VkImage, Allocation>> images;
    std::vector<VkImageView> views;
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> buffers;
    PoolBuffer back;
    auto pci = make<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pci.queueFamilyIndex = gpu.family;
    VkCommandPool commands = VK_NULL_HANDLE;
    bool made = pool.host_buffer(kBytes * kRounds, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, back) == VK_SUCCESS &&
                vkCreateCommandPool(gpu.device, &pci, nullptr, &commands) == VK_SUCCESS;
    uint32_t kept = 0;
    for (uint32_t round = 0; round < kRounds && made; ++round) {
        constexpr VkMemoryPropertyFlags kBoth = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        for (const VkDeviceSize size : {VkDeviceSize{3} << 20, VkDeviceSize{1} << 20, VkDeviceSize{256} << 10}) {
            auto bci = make<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
            bci.size = size, bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
            VkBuffer buffer = VK_NULL_HANDLE;
            if (vkCreateBuffer(gpu.device, &bci, nullptr, &buffer) != VK_SUCCESS) continue;
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(gpu.device, buffer, &req);
            VkDeviceMemory memory = VK_NULL_HANDLE;
            for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && !memory; ++i) {
                if (!(req.memoryTypeBits & (1u << i)) || (gpu.memory.memoryTypes[i].propertyFlags & kBoth) != kBoth) continue;
                auto mai = make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
                mai.allocationSize = req.size, mai.memoryTypeIndex = i;
                if (vkAllocateMemory(gpu.device, &mai, nullptr, &memory) != VK_SUCCESS) memory = VK_NULL_HANDLE;
            }
            if (memory) (void)vkBindBufferMemory(gpu.device, buffer, memory, 0);
            buffers.emplace_back(buffer, memory);
        }
        auto ici = make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        ici.imageType = VK_IMAGE_TYPE_2D, ici.format = VK_FORMAT_R8G8B8A8_UNORM, ici.extent = {kSide, kSide, 1};
        ici.mipLevels = ici.arrayLayers = 1, ici.samples = VK_SAMPLE_COUNT_1_BIT, ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage image = VK_NULL_HANDLE;
        made = vkCreateImage(gpu.device, &ici, nullptr, &image) == VK_SUCCESS;
        if (!made) break;
        images.emplace_back(image, Allocation{});
        made = pool.bind_image(image, ici.usage, images.back().second) == VK_SUCCESS;
        if (!made) break;
        auto vci = make<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vci.image = image, vci.viewType = VK_IMAGE_VIEW_TYPE_2D, vci.format = ici.format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        auto cai = make<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        cai.commandPool = commands, cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, cai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        const auto begin = make<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        made = vkCreateImageView(gpu.device, &vci, nullptr, &view) == VK_SUCCESS;
        if (!made) break;
        views.push_back(view);
        made = vkAllocateCommandBuffers(gpu.device, &cai, &cmd) == VK_SUCCESS && vkBeginCommandBuffer(cmd, &begin) == VK_SUCCESS;
        if (!made) break;
        qilin::host::transition(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        auto red = make<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        red.imageView = view, red.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        red.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, red.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        red.clearValue.color.float32[0] = red.clearValue.color.float32[3] = 1.0f;
        auto ri = make<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.renderArea.extent = {kSide, kSide}, ri.layerCount = 1, ri.colorAttachmentCount = 1, ri.pColorAttachments = &red;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdEndRendering(cmd);
        qilin::host::transition(cmd, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.bufferOffset = kBytes * round;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kSide, kSide, 1};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &copy);
        auto mb = make<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        auto dep = make<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &dep);
        auto si = make<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1, si.pCommandBuffers = &cmd;
        made = vkEndCommandBuffer(cmd) == VK_SUCCESS && vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
               vkQueueWaitIdle(gpu.queue) == VK_SUCCESS;
        const auto* px = static_cast<const uint8_t*>(back.mapped) + size_t(kBytes) * round;
        kept += made && px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255;
    }
    expect(made && kept == kRounds, "pool: images that are drawn into keep it, bound just after buffers");
    vkDeviceWaitIdle(gpu.device);
    for (VkImageView v : views) vkDestroyImageView(gpu.device, v, nullptr);
    for (auto& [image, memory] : images) vkDestroyImage(gpu.device, image, nullptr), pool.free(memory);
    for (const auto& [buffer, memory] : buffers) vkDestroyBuffer(gpu.device, buffer, nullptr), vkFreeMemory(gpu.device, memory, nullptr);
    if (back) pool.destroy(back);
    if (commands) vkDestroyCommandPool(gpu.device, commands, nullptr);
}

}  // namespace

int main() {
    test_block_space();
    test_upload_trim();
    test_sampler_cache();
    test_border_color();
    test_depth_bias_units();
    toad_test::OwnDevice dev;
    if (!dev.create(false)) {
        std::printf("memory_test: no Vulkan 1.3 device: the pool's own tests skipped (%d failure(s) before)\n", failures);
        return failures ? 1 : 77;
    }
    std::printf("memory_test: device %s\n", dev.gpu.name.c_str());
    test_pool(dev.gpu);
    test_drawn_into(dev.gpu);
    dev.destroy();
    std::printf(failures ? "memory_test: %d failure(s)\n" : "memory_test: all passed\n", failures);
    return failures ? 1 : 0;
}
