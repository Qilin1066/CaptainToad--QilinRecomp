// The renderer's memory and its bounds (src/memory_pool.hpp, src/bounded.hpp):
// 1. without a GPU: placement within a block (alignment, padding, merging, no overlaps under random use), the upload
//    chunks a spike made trimmed back, the sampler cache's limit, border colours, polygon offset on a float depth
//    fallback;
// 2. on a device of its own: images and buffers placed in shared blocks, never an image and a buffer in one block,
//    each at its alignment and apart from the others; large ones on their own; mapped bytes; empty blocks freed.
// Exit 77 (skipped) without a Vulkan 1.3 device for part 2.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "bounded.hpp"
#include "guest_copies.hpp"
#include "memory_ahead.hpp"
#include "dynamic_state.hpp"
#include "memory_pool.hpp"
#include "nx/gpu/format.hpp"
#include "nx/gpu/texture.hpp"
#include "own_device.hpp"
#include "pipeline_store.hpp"
#include "row_crew.hpp"
#include "texture_ahead.hpp"
#include "write_lines.hpp"

namespace nx::render::detail {

struct TextureAheadTest {
    std::promise<void> entered, resume;

    bool take(TextureAhead& ahead, TextureId id, const TextureDesc& desc, LinearData& out) {
        static thread_local TextureAheadTest* active = nullptr;
        active = this;
        return ahead.take(id, desc, out, [](const TextureSourceCheck& source, const uint8_t* memory) {
            active->entered.set_value();
            active->resume.get_future().wait();
            return source.fingerprint(memory);
        });
    }

    static bool contains(TextureAhead& ahead, TextureId id) {
        const std::lock_guard lock(ahead.mutex_);
        return ahead.entries_.contains(id);
    }

    static bool requeue_retains_output(TextureAhead& ahead, TextureId id) {
        const std::lock_guard lock(ahead.mutex_);
        const auto found = ahead.entries_.find(id);
        if (found == ahead.entries_.end() || !found->second.ready || found->second.data.bytes.empty()) return false;
        auto& entry = found->second;
        const auto pixels = reinterpret_cast<uintptr_t>(entry.data.bytes.data());
        const size_t retained = ahead.bytes_;
        ahead.enqueue(id, entry);
        return entry.queued && !entry.ready && reinterpret_cast<uintptr_t>(entry.data.bytes.data()) == pixels &&
               ahead.bytes_ == retained;
    }
};

}  // namespace nx::render::detail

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

// The frame's copies of guest memory against a plain list of them: what is found, what an update takes away.
void test_guest_copies() {
    GuestPages pages;
    pages.mark(0x1fff, 2);
    expect(pages.may_touch(0x1000, 1) && pages.may_touch(0x2000, 1), "guest pages: a split write marks both pages");
    expect(!pages.may_touch(0x3000, 4096) && !pages.may_touch(0x2000, 0), "guest pages: unrelated and empty ranges are rejected");
    pages.mark(UINTPTR_MAX - 1, 4);
    expect(pages.may_touch(0x3000, 1), "guest pages: a wrapped range cannot hide a pending write");
    pages.clear();
    expect(!pages.may_touch(0x2000, 1), "guest pages: frame retirement clears membership");
    constexpr uintptr_t page = 4096, ring = page * 4096;
    pages.mark(ring - 2 * page, 4 * page);
    expect(!pages.may_touch(ring - 3 * page, page) && pages.may_touch(ring - 3 * page, 2 * page) &&
               pages.may_touch(0, 1) && pages.may_touch(page, 1) && !pages.may_touch(2 * page, 64 * page),
           "guest pages: a range wraps the table while leaving adjacent pages unmarked");
    pages.clear();
    pages.mark(65 * page, 129 * page);
    expect(!pages.may_touch(64 * page, page) && pages.may_touch(65 * page, 1) && pages.may_touch(128 * page, 1) &&
               pages.may_touch(193 * page, 1) && !pages.may_touch(194 * page, 65 * page),
           "guest pages: word-sized spans include the middle and clip both endpoints");
    expect(pages.may_touch(UINTPTR_MAX - 1, 4), "guest pages: wrapped queries consider every page");
    pages.clear();
    expect(!pages.may_touch(3 * page, ring), "guest pages: a full-ring query can still miss an empty table");
    pages.mark(3 * page, ring);
    expect(pages.may_touch(2 * page, 1), "guest pages: an exactly full ring covers every slot");

    std::mt19937 rng(11);
    std::vector<uint8_t> guest(1 << 20), upload(1);
    GuestCopies copies;
    struct Known {
        size_t at, size;
        VkDeviceSize number;
    };
    std::vector<Known> known;
    bool right = true;
    VkDeviceSize number = 0;
    for (int step = 0; step < 60000 && right; ++step) {
        const size_t at = (rng() % 4096) * 256, size = std::min<size_t>(1 + rng() % 9000, guest.size() - at);
        const uint32_t what = rng() % 100;
        const auto same = [&](const Known& k) { return k.at == at; };
        if (what < 60) {
            const auto it = std::find_if(known.begin(), known.end(), same);
            const Slice* found = copies.find(guest.data() + at, size);
            const bool expected = it != known.end() && it->size >= size;
            right = (found != nullptr) == expected && (!found || (found->offset == it->number && found->size == it->size));
            if (!found) {
                Slice s;
                s.offset = ++number, s.size = size, s.data = upload.data(), s.source = guest.data() + at;
                copies.add(s);
                if (it != known.end()) *it = {at, size, number};
                else known.push_back({at, size, number});
            }
        } else if (what < 99 || rng() % 8) {
            const size_t bytes = std::min<size_t>(1 + rng() % 300, guest.size() - at);
            copies.forget(guest.data() + at, guest.data() + at + bytes);
            std::erase_if(known, [&](const Known& k) { return k.at < at + bytes && at < k.at + k.size; });
        } else {
            copies.clear();
            known.clear();
        }
        right = right && copies.size() == known.size();
    }
    expect(right, "guest copies: found, forgotten and cleared as a plain list of them");
    copies.clear();
    expect(!copies.size() && !copies.find(guest.data(), 1), "guest copies: none after a clear");
    Slice s;
    s.source = guest.data() + 4;
    s.size = 12;
    expect(!copies.add(s), "guest copies: first copy has no previous slot");
    expect(copies.forget(guest.data(), guest.data() + 8), "guest copies: overlap invalidates a live copy");
    expect(!copies.forget(guest.data(), guest.data() + 8), "guest copies: an invalidated slot does not invalidate again");
    expect(copies.add(s) && copies.find(s.source, s.size), "guest copies: an invalidated slot can be used again");

    uint64_t probes_reused = 0;
    expect(!copies.find(s.source, 24), "guest copies: shorter uploads cannot satisfy a larger request");
    s.size = 24;
    expect(copies.add(s, &probes_reused) && probes_reused == 1 && copies.find(s.source, 24),
           "guest copies: a replacement uses the slot already found by the lookup");
    s.source = guest.data() + 256;
    expect(!copies.find(s.source, s.size) && !copies.add(s, &probes_reused) && probes_reused == 2,
           "guest copies: insertion uses the free slot already found by the lookup");
    s.source = guest.data() + 512;
    expect(!copies.find(s.source, s.size), "guest copies: a fresh address first misses");
    Slice unrelated = s;
    unrelated.source = guest.data() + 768;
    expect(!copies.add(unrelated) && !copies.add(s, &probes_reused) && probes_reused == 2,
           "guest copies: an intervening insertion invalidates the remembered probe");
    s.source = guest.data() + 1024;
    expect(!copies.find(s.source, s.size), "guest copies: a probe can be pending at retirement");
    copies.clear();
    expect(!copies.add(s, &probes_reused) && probes_reused == 2 && copies.find(s.source, s.size),
           "guest copies: retirement drops the remembered probe");

    copies.clear();
    const size_t page_align = (uintptr_t{0} - reinterpret_cast<uintptr_t>(guest.data())) & 4095u;
    const auto* const first_page = guest.data() + page_align;
    for (size_t block = 0; block < 3; ++block) {
        for (size_t k = 0; k < 32; ++k) {
            s.source = first_page + block * 4096 + k * 16;
            copies.add(s);
        }
    }
    uint64_t skipped = 0;
    const auto* const middle = first_page + 4096;
    expect(copies.forget(middle, middle + 1, &skipped) && skipped == 64 && copies.size() == 95,
           "guest copies: a small write checks only the blocks covering its page");
    s.source = first_page + 512;
    s.size = 4096;
    copies.add(s);
    expect(copies.forget(middle + 3, middle + 4) && !copies.find(s.source, 12),
           "guest copies: a range crossing a page is invalidated from the next page");

    for (size_t k = 0; k < 3000; ++k) {
        s.source = first_page + 12288 + k * 16;
        s.size = 12;
        copies.add(s);
    }
    copies.clear();
    for (size_t k = 0; k < 32; ++k) {
        s.source = first_page + k * 16;
        copies.add(s);
    }
    uint64_t cleared = 0;
    copies.clear(&cleared);
    expect(cleared == 32 && !copies.find(s.source, 12), "guest copies: sparse clear records occupied slots after a table grows");
    expect(!copies.add(s) && copies.find(s.source, 12), "guest copies: a sparse-cleared slot is free for the next frame");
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

void test_pool_device_loss(qilin::host::Gpu& gpu) {
    MemoryPool pool(gpu, VkDeviceSize{4} << 20);
    static PFN_vkMapMemory real_map = nullptr;
    static unsigned maps = 0;
    maps = 0;
    real_map = std::exchange(vkMapMemory, +[](VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                            VkDeviceSize size, VkMemoryMapFlags flags, void** data) -> VkResult {
        if (++maps == 1) return VK_ERROR_DEVICE_LOST;
        return real_map(device, memory, offset, size, flags, data);
    });
    PoolBuffer buffer;
    const VkResult made = pool.host_buffer(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, buffer);
    vkMapMemory = real_map;
    expect(made == VK_ERROR_DEVICE_LOST && !buffer, "pool: device loss reaches the caller");
    expect(maps == 1 && pool.counts().allocations == 0, "pool: no dedicated retry after device loss");
    pool.destroy(buffer);
    expect(pool.host_buffer(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, buffer) == VK_SUCCESS && buffer.mapped,
           "pool: a fresh allocation works after the injected failure");
    pool.destroy(buffer);
}

void test_memory_ahead_device_loss(qilin::host::Gpu& gpu) {
    if (std::thread::hardware_concurrency() < 4) return;
    constexpr VkDeviceSize chunk = VkDeviceSize{1} << 20;
    MemoryPool pool(gpu, 4 * chunk);
    MemoryAhead ahead(pool, chunk, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    static PFN_vkBindBufferMemory real_bind = nullptr;
    static unsigned binds = 0;
    binds = 0;
    real_bind = std::exchange(vkBindBufferMemory, +[](VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
                                                    VkDeviceSize offset) -> VkResult {
        if (++binds == 2) return VK_ERROR_DEVICE_LOST;
        return real_bind(device, buffer, memory, offset);
    });
    ahead.want(3 * chunk, true);
    ahead.wait_idle();
    ahead.want(3 * chunk, true);
    ahead.wait_idle();
    vkBindBufferMemory = real_bind;
    expect(binds == 2 && ahead.counts().made == 1, "ahead: no more uploads are prepared after device loss");
    bool reported = false;
    PoolBuffer forbidden;
    const bool was_throwing = qilin::host::throw_lost(true);
    try {
        ahead.take(forbidden);
    } catch (const qilin::host::DeviceLost& error) {
        reported = error.result == VK_ERROR_DEVICE_LOST && std::string_view(error.call) == "prepare upload memory";
    }
    qilin::host::throw_lost(was_throwing);
    expect(reported && !forbidden, "ahead: the drawing thread sees the loss before using a prepared upload");
    pool.destroy(forbidden);
    ahead.release();
    expect(pool.counts().allocations == 0, "ahead: prepared uploads are released after device loss");
}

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

// BC4 and BC5 on a card without BC: kept in one and two bytes a texel, the values those of the full decode, whose other
// channels are the 0, 0, 1 that such an image reads as.
void test_narrow_bc(const qilin::host::Gpu& gpu) {
    using namespace nx::render::detail;
    configure(gpu.physical, false, false);
    std::mt19937 rng(8002);
    nx::render::TextureDesc d;
    d.width = 52, d.height = 36, d.levels = 4, d.dim = nx::render::Dim::D2Array, d.depth = 3;
    std::vector<uint8_t> memory(1 << 18);
    for (uint8_t& b : memory) b = uint8_t(rng());
    d.memory = memory.data(), d.storage_size = memory.size();
    struct Case {
        uint32_t nvn;
        VkFormat vk;
        nx::gpu::BcFormat bc;
        uint32_t channels;
        uint8_t one;
    };
    for (const Case& c : {Case{0x49, VK_FORMAT_R8_UNORM, nx::gpu::BcFormat::bc4, 1, 255}, Case{0x4a, VK_FORMAT_R8_SNORM, nx::gpu::BcFormat::bc4_signed, 1, 127},
                          Case{0x4b, VK_FORMAT_R8G8_UNORM, nx::gpu::BcFormat::bc5, 2, 255}, Case{0x4c, VK_FORMAT_R8G8_SNORM, nx::gpu::BcFormat::bc5_signed, 2, 127}}) {
        d.nvn_format = c.nvn;
        const HostFormat format = host_format(c.nvn);
        HostFormat as_blocks = format;
        as_blocks.decode = uint8_t(nx::gpu::Decode::none);
        LinearData narrow, blocks;
        bool good = format.vk == c.vk && linear_data(d, format, narrow) && linear_data(d, as_blocks, blocks) &&
                    narrow.regions.size() == d.levels && blocks.regions.size() == d.levels;
        uint64_t end = 0;
        for (size_t l = 0; good && l < d.levels; ++l) {
            const VkBufferImageCopy& r = narrow.regions[l];
            const uint32_t w = r.imageExtent.width, h = r.imageExtent.height;
            std::vector<uint8_t> wide(size_t(w) * h * d.depth * 4);
            const size_t bytes = size_t((w + 3) / 4) * ((h + 3) / 4) * nx::gpu::bc_block_bytes(c.bc) * d.depth;
            good = r.bufferOffset % 16 == 0 && r.bufferOffset >= end && r.imageSubresource.layerCount == d.depth &&
                   nx::gpu::decode_bc(c.bc, std::span(blocks.bytes).subspan(size_t(blocks.regions[l].bufferOffset), bytes), w, h, d.depth, wide);
            end = r.bufferOffset + wide.size() / 4 * c.channels;
            good = good && end <= narrow.bytes.size();
            for (size_t k = 0; good && k < wide.size() / 4; ++k) {
                for (uint32_t s = 0; s < 4; ++s)
                    good = good && wide[4 * k + s] == (s < c.channels ? narrow.bytes[size_t(r.bufferOffset) + k * c.channels + s] : s == 3 ? c.one : 0);
            }
        }
        expect(good && end == narrow.bytes.size(), "BC4 and BC5 without BC: the same values in fewer bytes");
    }
}

// A texture's rows shared among threads: every row once, and the same bytes as on one thread.
void test_texture_ahead(const qilin::host::Gpu& gpu) {
    using namespace nx::render::detail;
    using nx::render::TextureDesc;
    configure(gpu.physical, false, false);  // a card without BCn or ASTC
    {
        // Change the guest's packed input after the fingerprint is taken, while the destination is being allocated.
        std::array<uint8_t, 8> block{0x00, 0xf8};  // BC1 red
        const auto original = block;
        TextureDesc packed;
        packed.nvn_format = 0x41;
        packed.width = packed.height = 4;
        packed.memory = block.data();
        packed.storage_size = block.size();
        packed.stride = 8;
        const HostFormat format = host_format(packed.nvn_format);
        LinearData expected, result;
        TextureSourceCheck source;
        std::array<uint8_t, 64> output{};
        const bool decoded = linear_data(packed, format, expected) &&
                             linear_data(packed, format, result, [&](size_t size) -> uint8_t* {
                                 block[0] = 0xe0;
                                 block[1] = 0x07;  // BC1 green
                                 return size == output.size() ? output.data() : nullptr;
                             }, false, output.size(), &source);
        expect(decoded && source.fingerprint(original.data()) == source.hash &&
                   source.fingerprint(block.data()) != source.hash && std::ranges::equal(output, expected.bytes),
               "texture ahead: a packed decode and its fingerprint use the same source snapshot");
        block = original;
        output.fill(0);
        const bool copied = linear_data(packed, format, result, [&](size_t size) -> uint8_t* {
            return size == output.size() ? output.data() : nullptr;
        }, false, output.size(), &source, [&] {
            block[0] = 0xe0;
            block[1] = 0x07;
            return true;
        });
        expect(copied && source.fingerprint(original.data()) == source.hash &&
                   source.fingerprint(block.data()) != source.hash && std::ranges::equal(output, expected.bytes),
               "texture ahead: the source can be reused as soon as the snapshot is ready");
        bool placed = false;
        const bool canceled = !linear_data(packed, format, result, [&](size_t) -> uint8_t* {
            placed = true;
            return output.data();
        }, false, output.size(), &source, [] { return false; });
        expect(canceled && !placed && result.bytes.empty() && result.regions.empty(),
               "texture ahead: a canceled snapshot never starts decoding");
    }
    std::mt19937 rng(8001);
    constexpr uint32_t kSide = 512;
    std::vector<uint8_t> memory(size_t{kSide} * kSide);
    for (uint8_t& b : memory) b = uint8_t(rng());
    TextureDesc d;
    d.nvn_format = 0x4d, d.width = d.height = kSide;  // BC7
    d.memory = memory.data(), d.storage_size = memory.size(), d.stride = kSide * 4;
    static TextureAhead& ahead = *new TextureAhead;  // (its thread sleeps on it to the program's end)
    LinearData here, there;
    const auto decoded_here = [&] { return linear_data(d, host_format(d.nvn_format), here); };
    ahead.want(1, d);
    ahead.wait_idle();
    if (!ahead.counts().decoded) return;  // (a machine of two or three cores: nothing is decoded ahead)
    expect(ahead.take(1, d, there) && decoded_here() && here.bytes == there.bytes && here.regions.size() == there.regions.size(),
           "texture ahead: the texels are those decoded at the draw");
    expect(!ahead.take(1, d, there), "texture ahead: taken once");
    ahead.want(2, d);
    ahead.wait_idle();
    memory[4711] ^= 1;
    const std::vector<uint8_t> scratch{17, 42};
    there.bytes = scratch;
    there.regions.clear();
    expect(!ahead.take(2, d, there) && there.bytes == scratch && there.regions.empty(),
           "texture ahead: rejected decoding preserves the caller's upload scratch");
    ahead.written(2);
    ahead.wait_idle();
    expect(ahead.take(2, d, there) && decoded_here() && here.bytes == there.bytes, "texture ahead: written, decoded anew");
    ahead.want(3, d);
    ahead.wait_idle();
    ahead.forget(3);
    expect(!ahead.take(3, d, there), "texture ahead: a destroyed texture's are gone");
    TextureDesc other = d;
    ahead.want(4, d);
    ahead.wait_idle();
    other.height /= 2;
    expect(!ahead.take(4, other, there), "texture ahead: another texture at the same address gets its own");
    TextureDesc plain = d;
    plain.nvn_format = 0x25;  // RGBA8: the card samples it
    ahead.want(5, plain);
    ahead.want(6, d);
    ahead.wait_idle();
    ahead.leave_memory(memory.data(), 0);
    expect(ahead.take(6, d, there), "texture ahead: an empty release leaves a ready texture alone");
    ahead.written(6);
    ahead.wait_idle();
    ahead.leave_memory(memory.data(), memory.size());
    const uint64_t decoded = ahead.counts().decoded;
    expect(!ahead.take(6, d, there), "texture ahead: a ready texture is removed when its memory goes");
    ahead.written(6);
    ahead.wait_idle();
    expect(ahead.counts().decoded == decoded, "texture ahead: a write cannot restart a decode after its memory goes");
    expect(ahead.counts().used == 3 && ahead.counts().changed == 1, "texture ahead: the counts");
    ahead.want(7, d);
    for (unsigned rewrite = 0; rewrite < 4096; ++rewrite) ahead.written(7);
    ahead.wait_idle();
    expect(ahead.take(7, d, there) && decoded_here() && here.bytes == there.bytes,
           "texture ahead: repeated writes still decode the latest requested contents");
    ahead.forget(7);
    ahead.want(8, d);
    ahead.wait_idle();
    for (nx::render::TextureId id = 80; id < 88; ++id) {
        ahead.want(id, d);
        ahead.wait_idle();
        expect(ahead.take(id, d, there), "texture ahead: consume a newer decode while the oldest stays ready");
        ahead.forget(id);
    }
    expect(ahead.counts().ready == 1, "texture ahead: retired entries do not pile up behind an older ready texture");
    ahead.want(8, plain);
    expect(!ahead.take(8, d, there) && ahead.counts().ready == 0, "texture ahead: a native replacement retires an older decoded texture");
    // More than may wait at once: the oldest make room, the newest stay.
    std::vector<uint8_t> large(size_t{2048} * 2048);
    d.width = d.height = 2048, d.memory = large.data(), d.storage_size = large.size(), d.stride = 2048 * 4;
    for (nx::render::TextureId id = 10; id < 16; ++id) ahead.want(id, d);
    ahead.wait_idle();
    expect(!ahead.take(10, d, there) && ahead.take(15, d, there), "texture ahead: bounded, the oldest make room");
    // Memory given back elsewhere (a thread's stack at its end) takes nothing out of the queue; a texture's own does.
    const auto decoded_after = [&](nx::render::TextureId id, const uint8_t* leaving, uint64_t size) {
        for (nx::render::TextureId k = id; k < id + 3; ++k) ahead.want(k, d);
        ahead.leave_memory(leaving, size);
        ahead.wait_idle();
        return ahead.take(id + 2, d, there);
    };
    expect(decoded_after(20, memory.data(), memory.size()) && decoded_after(30, large.data() - 64, 64) &&
               decoded_after(40, large.data() + large.size(), 64),
           "texture ahead: memory given back elsewhere leaves the others in the queue");
    expect(!decoded_after(50, large.data() - 64, 65) && !decoded_after(60, large.data() + large.size() - 1, 4096),
           "texture ahead: a texture whose memory goes isn't read any more");

    // A texture may share a backing allocation with data that never reaches the decoder.
    TextureDesc pitched;
    pitched.nvn_format = 0x4d;
    pitched.width = pitched.height = 8;
    pitched.stride = 64;  // two 32-byte BC7 block rows
    std::vector<uint8_t> padding(1u << 20);
    pitched.memory = padding.data();
    pitched.storage_size = padding.size();
    ahead.want(65, pitched);
    ahead.wait_idle();
    padding[32] = 0xff;
    padding.back() = 0xff;
    expect(ahead.take(65, pitched, there) &&
               linear_data(pitched, host_format(pitched.nvn_format), here) && here.bytes == there.bytes,
           "texture ahead: row and allocation padding do not invalidate a pitched decode");
    ahead.written(65);
    ahead.wait_idle();
    padding[95] = 0xff;  // final byte of the second block row
    expect(!ahead.take(65, pitched, there), "texture ahead: the last pitched block byte is checked");
    ahead.forget(65);

    TextureDesc tiled = pitched;
    tiled.stride = 0;
    ahead.want(66, tiled);
    ahead.wait_idle();
    padding.back() = 0;
    expect(ahead.take(66, tiled, there) &&
               linear_data(tiled, host_format(tiled.nvn_format), here) && here.bytes == there.bytes,
           "texture ahead: block-linear textures ignore bytes past the tiled footprint");
    ahead.written(66);
    ahead.wait_idle();
    padding[0] = 1;
    expect(!ahead.take(66, tiled, there), "texture ahead: a modified tiled block invalidates its decode");
    ahead.forget(66);

    TextureDesc oversized;
    oversized.nvn_format = 0x50;  // BC6H expands to eight bytes per texel
    oversized.width = 4096;
    oversized.height = 2049;
    oversized.stride = 4096;
    std::vector<uint8_t> giant_blocks(size_t{oversized.stride} * 513);
    oversized.memory = giant_blocks.data();
    oversized.storage_size = giant_blocks.size();
    const uint64_t before_oversized = ahead.counts().decoded;
    ahead.want(70, oversized);
    ahead.wait_idle();
    expect(ahead.counts().decoded == before_oversized && !ahead.take(70, oversized, there),
           "texture ahead: skip decoding output that cannot fit the ready-byte budget");
    ahead.forget(70);
    TextureSourceCheck source;
    expect(!linear_data(oversized, host_format(oversized.nvn_format), here, {}, false, TextureAhead::kMostBytes, &source) &&
               source.rows == 0,
           "texture ahead: a rejected output is not fingerprinted");

    constexpr nx::render::TextureId checking = 71;
    ahead.want(checking, pitched);
    ahead.wait_idle();
    TextureAheadTest gate;
    auto entered = gate.entered.get_future();
    auto validating = std::async(std::launch::async, [&] { return gate.take(ahead, checking, pitched, there); });
    const auto wait = std::chrono::milliseconds(500);
    const bool validating_source = entered.wait_for(wait) == std::future_status::ready;
    expect(validating_source, "texture ahead: a ready texture reaches validation");
    if (!validating_source) {
        gate.resume.set_value();
        return;
    }
    auto unrelated = std::async(std::launch::async, [&] { ahead.leave_memory(pitched.memory + pitched.storage_size, 1); });
    expect(unrelated.wait_for(wait) == std::future_status::ready, "texture ahead: a disjoint retirement can finish during validation");
    auto overlapping = std::async(std::launch::async, [&] {
        using nx::render::MemoryRange;
        const auto start = reinterpret_cast<uintptr_t>(pitched.memory);
        std::array ranges{MemoryRange::from_size(start + pitched.storage_size, 1),
                          MemoryRange::from_size(start + 1, 1), MemoryRange::from_size(start + 1, 0)};
        ahead.leave_memory(nx::render::coalesce_memory_ranges(ranges));
    });
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (TextureAheadTest::contains(ahead, checking) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    expect(!TextureAheadTest::contains(ahead, checking), "texture ahead: an overlapping retirement removes the entry");
    expect(overlapping.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout,
           "texture ahead: overlapping retirement waits for an in-progress fingerprint");
    gate.resume.set_value();
    expect(validating.get(), "texture ahead: the protected fingerprint finishes");
    overlapping.get();
    unrelated.get();
    expect(!ahead.take(checking, pitched, there), "texture ahead: a retired entry stays removed after validation");

    constexpr nx::render::TextureId written_a = 72, written_b = 73;
    ahead.want(written_a, pitched);
    ahead.want(written_b, pitched);
    ahead.wait_idle();
    const auto before_writes = ahead.counts();
    padding[0] ^= 0x40;
    const std::array<nx::render::TextureId, 3> writes{written_a, 9998, written_b};
    ahead.written(writes);
    ahead.wait_idle();
    const auto after_writes = ahead.counts();
    expect(after_writes.decoded == before_writes.decoded + 2 && after_writes.ready == before_writes.ready,
           "texture ahead: rewriting ready images replaces their entries instead of adding new ones");
    expect(linear_data(pitched, host_format(pitched.nvn_format), here) &&
               ahead.take(written_a, pitched, there) && here.bytes == there.bytes &&
               ahead.take(written_b, pitched, there) && here.bytes == there.bytes,
           "texture ahead: a batch refreshes every known image even with an unknown image between them");
    ahead.written(written_a);
    ahead.wait_idle();
    expect(TextureAheadTest::requeue_retains_output(ahead, written_a),
           "texture ahead: queueing a rewrite retains its output storage under the same budget");
    ahead.wait_idle();
    expect(ahead.take(written_a, pitched, there) && here.bytes == there.bytes,
           "texture ahead: reused storage is replaced with a usable decoded image");
    ahead.forget(written_a);
    ahead.forget(written_b);
}

void test_row_crew() {
    using namespace nx::render::detail;
    namespace gpu = nx::gpu;
    RowCrew& crew = row_crew();
    uint64_t single_rows = 0;
    crew.run(1, 0, [&](uint64_t first, uint64_t last) { single_rows += last - first; });
    crew.run(4, 4, [&](uint64_t first, uint64_t last) { single_rows += last - first; });
    expect(single_rows == 5 && crew.helpers() == 0, "row crew: single pieces run without starting helpers");
    for (unsigned round = 0; round < 2000; ++round) {
        const uint64_t rows = 1 + round % 97;
        std::vector<std::atomic<int>> seen(rows);
        crew.run(rows, 1 + round % 5, [&](uint64_t first, uint64_t last) {
            for (; first < last; ++first) seen[size_t(first)].fetch_add(1, std::memory_order_relaxed);
        });
        bool once = true;
        for (const auto& n : seen) once &= n.load() == 1;
        if (!once) return expect(false, "row crew: every row once, all done on return");
    }
    const gpu::ShareRows share = [&](uint64_t rows, const std::function<void(uint64_t, uint64_t)>& part) { crew.run(rows, 3, part); };
    std::mt19937 rng(8000);
    const auto noise = [&](size_t size) {
        std::vector<uint8_t> v(size);
        for (uint8_t& b : v) b = uint8_t(rng());
        return v;
    };
    const auto ms = [](auto&& work) {
        const auto t0 = std::chrono::steady_clock::now();
        work();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    gpu::TextureDesc d{};
    d.width = 2048, d.height = 2040, d.layers = 3, d.levels = 5, d.block_width = d.block_height = 4, d.bytes_per_element = 16;
    d.block_height_log2 = 4;
    const gpu::TextureLayout layout = gpu::describe_texture(d);
    const auto tiled = noise(size_t(layout.tiled_size));
    std::vector<uint8_t> one(size_t(layout.linear_size)), many(size_t(layout.linear_size));
    bool ok = true;
    double a = ms([&] { ok &= gpu::deswizzle_texture(layout, tiled, one); });
    double b = ms([&] { ok &= gpu::deswizzle_texture(layout, tiled, many, share); });
    expect(ok && one == many, "row crew: a texture laid out by several threads is the same");
    std::printf("row crew: %u helpers; layout %.1f -> %.1f ms", crew.helpers(), a, b);
    const auto blocks = noise(size_t(256) * 129 * 2 * 16);
    one.assign(size_t(1022) * 513 * 2 * 4, 0), many = one;
    a = ms([&] { ok &= gpu::decode_bc(gpu::BcFormat::bc7, blocks, 1022, 513, 2, one); });
    b = ms([&] { ok &= gpu::decode_bc(gpu::BcFormat::bc7, blocks, 1022, 513, 2, many, share); });
    expect(ok && one == many, "row crew: BC7 decoded by several threads is the same");
    std::printf(", BC7 %.1f -> %.1f ms", a, b);
    uint64_t bad_one = 0, bad_many = 0;
    a = ms([&] { bad_one = gpu::decode_astc(blocks, 1022, 513, 2, 6, 6, true, one); });
    b = ms([&] { bad_many = gpu::decode_astc(blocks, 1022, 513, 2, 6, 6, true, many, share); });
    expect(bad_one == bad_many && bad_one && one == many, "row crew: ASTC decoded by several threads is the same");
    std::printf(", ASTC %.1f -> %.1f ms\n", a, b);
}

// Memory made while a course's textures arrive, and given back when nothing takes it.
void test_memory_ahead(qilin::host::Gpu& gpu) {
    constexpr VkDeviceSize kMiB = VkDeviceSize{1} << 20;
    expect(MemoryAhead::chunks_for(3 * kMiB, 8 * kMiB) == 0 && MemoryAhead::chunks_for(20 * kMiB, 8 * kMiB) == 3 &&
               MemoryAhead::chunks_for(1000 * kMiB, 8 * kMiB) == MemoryAhead::kMostChunks, "ahead: how many chunks");
    expect(MemoryAhead::chunks_for(UINT64_MAX, 8 * kMiB) == MemoryAhead::kMostChunks, "ahead: a saturated byte count caps the request");
    expect(MemoryAhead::chunks_for(UINT64_MAX, UINT64_MAX) == 1, "ahead: a chunk as large as the byte count is one chunk");
    expect(MemoryAhead::chunks_for(4, 9) == 0 && MemoryAhead::chunks_for(5, 9) == 1, "ahead: odd chunks round at the halfway point");
    MemoryPool pool(gpu, 16 * kMiB);
    VkImage images[2]{};
    Allocation at[2];
    const auto image = [&](int k) {
        auto ici = toad_test::make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        ici.imageType = VK_IMAGE_TYPE_2D, ici.format = VK_FORMAT_R8G8B8A8_UNORM, ici.extent = {64, 64, 1};
        ici.mipLevels = ici.arrayLayers = 1, ici.samples = VK_SAMPLE_COUNT_1_BIT, ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        return vkCreateImage(gpu.device, &ici, nullptr, &images[k]) == VK_SUCCESS && pool.bind_image(images[k], ici.usage, at[k]) == VK_SUCCESS;
    };
    expect(pool.reserve_images(8 * kMiB, 1).blocks == 0, "ahead: no block before it is known where images go");
    expect(image(0), "ahead: an image");
    const bool shared = at[0].block != Allocation::kDedicated;
    {
        MemoryAhead ahead(pool, 2 * kMiB, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        PoolBuffer b;
        expect(!ahead.take(b) && !ahead.holds(), "ahead: nothing before it is asked for");
        ahead.want(6 * kMiB, false);
        ahead.wait_idle();
        if (std::thread::hardware_concurrency() >= 4) {
            expect(ahead.counts().made == 3 && ahead.holds(), "ahead: three chunks made");
            expect(ahead.take(b) && b.size == 2 * kMiB && b.mapped, "ahead: one taken, mapped");
            if (b.mapped) std::memset(b.mapped, 7, size_t(b.size));
            ahead.wait_idle();
            expect(ahead.counts().made == 3 && ahead.counts().taken == 1, "ahead: none made again for the one taken");
        }
        const auto held = pool.counts().allocations;
        ahead.release();
        expect(!ahead.holds() && pool.counts().allocations <= held, "ahead: the others given back");
        expect(!b || pool.counts().allocations == (shared ? 2u : 1u) + (shared ? 0u : 1u), "ahead: not the one taken");
        pool.destroy(b);
        ahead.want(6 * kMiB, false);  // (its end gives them back too)
        ahead.wait_idle();
        if (std::thread::hardware_concurrency() >= 4)
            expect(ahead.counts().made == 6 && ahead.holds(), "ahead: ready chunks refill after release");
    }
    if (shared) {
        const auto before = pool.counts().blocks;
        const uint64_t made = pool.reserve_images(6 * kMiB, 1).blocks;
        expect(made >= 1 && pool.counts().blocks == before + made, "ahead: room for images made");
        expect(pool.reserve_images(6 * kMiB, 1).blocks == 0, "ahead: there is room: none made");
        expect(pool.reserve_images(1000 * kMiB, UINT64_MAX).blocks == 0, "ahead: none on a small heap");
        expect(image(1) && pool.counts().blocks == before + made, "ahead: the next image needs no block of its own");
        pool.drop_empty();
        expect(pool.counts().blocks < before + made || made == 1, "ahead: empty blocks given back");
        static PFN_vkAllocateMemory real_allocate = nullptr;
        static unsigned allocations = 0;
        allocations = 0;
        real_allocate = std::exchange(vkAllocateMemory, +[](VkDevice device, const VkMemoryAllocateInfo* info,
                                                           const VkAllocationCallbacks* callbacks, VkDeviceMemory* memory) -> VkResult {
            if (++allocations == 2) return VK_ERROR_DEVICE_LOST;
            return real_allocate(device, info, callbacks, memory);
        });
        const auto before_loss = pool.counts().blocks;
        const auto interrupted = pool.reserve_images(UINT64_MAX, 1);
        vkAllocateMemory = real_allocate;
        expect(interrupted.device_lost && interrupted.blocks == 1 && pool.counts().blocks == before_loss + 1,
               "ahead: image reservation returns both the finished block and the loss");
    }
    for (int k = 0; k < 2; ++k) {
        if (images[k]) vkDestroyImage(gpu.device, images[k], nullptr);
        pool.free(at[k]);
    }
}

// Constants in the card's own memory: which memory type that is, and whole lines written.
void test_card_memory(const qilin::host::Gpu* gpu) {
    constexpr VkMemoryPropertyFlags kCard = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                    kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    kDebug = VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    const auto chosen = [](std::initializer_list<VkMemoryPropertyFlags> types, uint32_t bits = ~0u) {
        qilin::host::Gpu fake;
        fake.memory = {};
        fake.memory.memoryHeapCount = 1;
        fake.memory.memoryHeaps[0].size = VkDeviceSize{1} << 30;
        for (const VkMemoryPropertyFlags flags : types) fake.memory.memoryTypes[fake.memory.memoryTypeCount++].propertyFlags = flags;
        return MemoryPool(fake).card_type(bits);
    };
    expect(chosen({0, kCard, kHost, kHost | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, kCard | kHost}) == 4, "card memory: the type both reach");
    expect(chosen({0, kCard, kHost, kCard | kHost}, 0x7) == UINT32_MAX, "card memory: not a type the buffer can't have");
    expect(chosen({kCard, kHost}) == UINT32_MAX, "card memory: none the CPU reaches");
    expect(chosen({kCard, kCard | kHost, kHost}) == UINT32_MAX, "card memory: every buffer is in it already");
    expect(chosen({kCard, kHost, kCard | kHost | kDebug, kCard | kHost}) == 3, "card memory: not the uncached type");

    std::vector<uint8_t> from(400), room(640), held(512);
    for (size_t k = 0; k < from.size(); ++k) from[k] = uint8_t(k * 7 + 1);
    uint8_t* const to = room.data() + (kLine - reinterpret_cast<uintptr_t>(room.data()) % kLine) % kLine;
    bool right = lines(size_t{1}) == 64 && lines(size_t{64}) == 64 && lines(size_t{65}) == 128;
    for (size_t size = 0; size <= 330; ++size) {
        std::memset(to, 0xee, 512);
        std::memset(held.data(), 0xee, 512);
        write_lines(to, held.data(), from.data() + size % 5, size);
        right &= !std::memcmp(to, held.data(), 512);
        for (size_t k = 0; k < 512; ++k) right &= to[k] == (k < size ? from[k + size % 5] : k < lines(size) ? 0 : 0xee);
    }
    expect(right, "whole lines: the bytes, zeros to the line's end, nothing after it");
    write_lines(to, held.data(), from.data(), 200);
    to[3] = to[70] = 0xaa;  // (marks: does the line get written again?)
    from[130] ^= 1;
    write_lines(to, held.data(), from.data(), 200);
    expect(to[3] == 0xaa && to[70] == 0xaa && to[130] == from[130] && held[130] == from[130], "whole lines: only those that changed");

    if (!gpu) return;
    MemoryPool pool(*gpu);
    PoolBuffer b;
    const VkResult made = pool.card_buffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, b);
    if (pool.card_type() == UINT32_MAX) expect(made != VK_SUCCESS && !b, "card memory: no buffer without the type");
    else if (made == VK_SUCCESS)
        expect(b.mapped && (gpu->memory.memoryTypes[b.memory.type].propertyFlags & kCard), "card memory: mapped, on the card");
    pool.destroy(b);
}

void test_texture_upload_scratch() {
    TextureScratch scratch;
    size_t growths = 0;
    for (size_t size = 1; size <= 4097; ++size) {
        const size_t old_capacity = scratch.capacity();
        const auto bytes = scratch.for_write(size);
        expect(bytes.size() == size && scratch.capacity() >= size, "texture scratch: fits the requested span");
        growths += scratch.capacity() != old_capacity;
    }
    expect(growths == 14, "texture scratch: incremental growth reuses storage");
    const size_t large = TextureScratch::kKeepBytes + 1;
    expect(scratch.for_write(large).size() == large && scratch.capacity() == large,
           "texture scratch: oversized one-off uploads have no reserve");

    constexpr size_t rows = 17;
    std::array<uint8_t, rows * 40> input{};
    for (size_t i = 0; i < input.size(); ++i) input[i] = uint8_t(i * 7 + i / 5);
    for (const auto& [row_bytes, stride] : {std::pair{24u, 24u}, {23u, 23u}, {24u, 40u}}) {
        Hasher reference;
        for (size_t row = 0; row < rows; ++row) reference.bytes(input.data() + row * stride, row_bytes);
        const TextureSourceCheck check{row_bytes, rows, stride};
        expect(check.fingerprint(input.data()) == reference.done().lo,
               "texture fingerprint: contiguous batching preserves the row-by-row digest");
    }
}

void test_pitched_upload_rows() {
    using nx::render::TextureDesc;
    constexpr uint32_t width = 1024, height = 1025, stride = 4736;
    constexpr size_t row_bytes = width * 4;
    std::vector<uint8_t> source(size_t{height - 1} * stride + row_bytes, 0xea);
    std::vector<uint8_t> serial(row_bytes * height), shared(serial.size());
    for (size_t row = 0; row < height; ++row)
        std::fill_n(source.data() + row * stride, row_bytes, uint8_t(row));
    HostFormat format;
    format.upload = true;
    format.bytes = 4;
    TextureDesc desc;
    desc.width = width;
    desc.height = height;
    desc.stride = stride;
    desc.memory = source.data();
    desc.storage_size = source.size();
    LinearData data;
    const bool copied_serial = linear_data(desc, format, data,
        [&](size_t size) -> uint8_t* { return size == serial.size() ? serial.data() : nullptr; }, false);
    TextureSourceCheck check;
    bool captured = false;
    const bool copied_shared = linear_data(desc, format, data,
        [&](size_t size) -> uint8_t* { return size == shared.size() ? shared.data() : nullptr; }, true, shared.size(),
        &check, [&] {
            captured = shared == serial;
            return true;
        });
    bool matched = copied_serial && copied_shared && captured && shared == serial;
    for (size_t row = 0; matched && row < height; ++row)
        matched = std::ranges::all_of(std::span(shared).subspan(row * row_bytes, row_bytes),
                                     [=](uint8_t byte) { return byte == uint8_t(row); });
    expect(matched && check.fingerprint(source.data()) == check.hash,
           "pitched upload: the shared copy skips padding and finishes before releasing the source");
}

int main() {
    test_row_crew();
    test_card_memory(nullptr);
    test_block_space();
    test_upload_trim();
    test_guest_copies();
    test_sampler_cache();
    test_border_color();
    test_depth_bias_units();
    test_texture_upload_scratch();
    test_pitched_upload_rows();
    toad_test::OwnDevice dev;
    if (!dev.create(false)) {
        std::printf("memory_test: no Vulkan 1.3 device: the pool's own tests skipped (%d failure(s) before)\n", failures);
        return failures ? 1 : 77;
    }
    std::printf("memory_test: device %s\n", dev.gpu.name.c_str());
    test_narrow_bc(dev.gpu);
    test_texture_ahead(dev.gpu);
    test_pool(dev.gpu);
    test_pool_device_loss(dev.gpu);
    test_memory_ahead_device_loss(dev.gpu);
    test_card_memory(&dev.gpu);
    test_memory_ahead(dev.gpu);
    test_drawn_into(dev.gpu);
    dev.destroy();
    std::printf(failures ? "memory_test: %d failure(s)\n" : "memory_test: all passed\n", failures);
    return failures ? 1 : 0;
}
