// Texture storage layout: how many bytes of a memory pool an NVN texture takes, and its alignment. The SDK driver
// computes this through device state that only a real GPU device sets up, so it is computed here (Maxwell block
// linear, the layout of the game's pre-tiled textures too, so sizes must not come out smaller than the driver's).
//
// Format facts come from the driver's own format table (0x30 bytes per NVNformat): word 2 holds the block width
// (byte 0) and height (byte 1), word 4 the bytes per block (byte 0). The table is found by its known entries.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <initializer_list>

#include <nx/gpu/texture.hpp>

#include "nvn.hpp"

namespace nx::nvn {

namespace {

constexpr uint32_t kFormatCount = 0xd0;
constexpr uint64_t kFormatEntrySize = 0x30;

const uint32_t* entry(uint64_t table, uint32_t format) {
    return reinterpret_cast<const uint32_t*>(table + uint64_t(format) * kFormatEntrySize);
}

bool is_format_table(uint64_t base) {
    const uint32_t* none = entry(base, 0x00);
    const uint32_t* r8 = entry(base, 0x01);
    const uint32_t* rgba8 = entry(base, 0x25);
    const uint32_t* bc1 = entry(base, 0x49);
    const uint32_t* astc4 = entry(base, 0x87);
    return none[0] == 0 && none[1] == 0 && none[2] == 0x101u && none[4] == 0x1000000u &&  //
           r8[2] == 0x80101u && r8[4] == 0x1000001u &&                                     //
           rgba8[2] == 0x8080101u && rgba8[4] == 0x1000004u &&                             //
           bc1[2] == 0x404u && bc1[4] == 0x1000008u &&                                     //
           astc4[2] == 0x404u && astc4[4] == 0x1010010u;
}

uint64_t format_table() {
    static const uint64_t table = [] -> uint64_t {
        const LoadedModule* m = module_at(find_symbol("nvnBootstrapLoader"));
        if (!m || !m->info) return 0;
        const uint64_t bytes = uint64_t(kFormatCount) * kFormatEntrySize;
        const uint64_t end = m->base + m->info->data + m->info->data_size;
        for (uint64_t a = m->base + m->info->ro; a + bytes <= end; a += 8)
            if (is_format_table(a)) {
                log("nvn: format table at sdk+%llx", static_cast<unsigned long long>(a - m->base));
                return a;
            }
        log("nvn: warning: the driver's format table was not found; textures take 4 bytes a texel");
        return 0;
    }();
    return table;
}

constexpr uint64_t div_up(uint64_t a, uint64_t b) { return a / b + (a % b != 0); }

uint64_t storage_product(std::initializer_list<uint64_t> factors) {
    uint64_t size = 1;
    for (const auto factor : factors) {
        if (factor == 0 || size > UINT64_MAX / factor) return 0;
        size *= factor;
    }
    return size;
}

// Block height in GOBs for a level `rows` block rows tall: the smallest power of two >= rows / 8, at most 16.
constexpr uint32_t block_height_gobs(uint32_t rows) {
    const uint64_t gobs = div_up(rows, 8);
    uint32_t h = 1;
    while (h < gobs && h < 16) h <<= 1;
    return h;
}

void storage_size(CPU& c) { c.x[0] = texture_layout(c, c.x[0]).size; }            // size_t (const NVNtextureBuilder*)
void storage_alignment(CPU& c) { c.x[0] = texture_layout(c, c.x[0]).alignment; }  // size_t (const NVNtextureBuilder*)
void storage_class(CPU& c) { c.x[0] = 0; }  // NVNstorageClass: only compression and sparse textures care

}  // namespace

FormatBlock format_block(uint32_t format) {
    const uint64_t table = format_table();
    if (!table || format >= kFormatCount) return {};
    const uint32_t* e = entry(table, format);
    const FormatBlock f{e[2] & 0xFF, (e[2] >> 8) & 0xFF, e[4] & 0xFF};
    return f.width && f.height && f.bytes ? f : FormatBlock{};
}

TextureLayout texture_layout(CPU& c, uint64_t builder) {
    TextureLayout l;
    // No size, but still what was asked for: the log names it.
    const auto refused = [&l] { return l.size = 0, l; };
    l.format = uint32_t(driver(c, "nvnTextureBuilderGetFormat", {builder}));
    l.target = uint32_t(driver(c, "nvnTextureBuilderGetTarget", {builder}));
    l.width = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetWidth", {builder})));
    l.height = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetHeight", {builder})));
    l.depth = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetDepth", {builder})));
    l.levels = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetLevels", {builder})));
    l.samples = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetSamples", {builder})));
    l.stride = uint32_t(driver(c, "nvnTextureBuilderGetStride", {builder}));
    // Array layers don't shrink with mip level. Only a 3D texture has mipmapped depth.
    const uint32_t largest = std::max({l.width, l.height, l.target == 2 ? l.depth : 1u});
    if (l.levels > static_cast<uint32_t>(std::bit_width(largest))) return refused();
    const FormatBlock f = format_block(l.format);
    if (l.stride) {  // linear (pitch)
        const uint64_t row_bytes = div_up(l.width, f.width) * f.bytes;
        if (row_bytes > l.stride) return refused();
        l.size = storage_product({l.stride, div_up(l.height, f.height), l.depth});
        if (!l.size) return refused();
        l.used_size = l.size - l.stride + row_bytes;
        l.alignment = 0x100;
        return l;
    }
    // A texture packaged offline (the game's BNTX textures) is tiled with the block height its packaged layout
    // names, which for some heights is smaller than the driver's rule: its texels are read with that one.
    bool packaged = false;
    uint64_t packaged_layout = 0;
    if (const uint64_t get = real_proc(c, "nvnTextureBuilderGetPackagedTextureLayout")) {
        // NVNboolean (const NVNtextureBuilder*, NVNpackagedTextureLayout* out): whether the builder has one.
        const uint64_t out = scratch(8);
        std::memset(reinterpret_cast<void*>(out), 0, 8);
        packaged = (guest_call(c, get, {builder, out}) & 0xFF) != 0;
        packaged_layout = ld<uint64_t>(out);
    }
    bool too_tall = false;
    const uint32_t rows0 = static_cast<uint32_t>(div_up(l.height, f.height));
    const uint32_t bh0 = 1u << nx::gpu::level0_block_height_log2(rows0, packaged, packaged_layout, &too_tall);
    if (too_tall) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            log("nvn: a packaged texture layout names a block height of %u GOBs for %u rows, above the %u allowed: "
                "the rule's used",
                1u << (uint32_t(packaged_layout) & 7), rows0, block_height_gobs(rows0));
    }
    uint64_t layer = 0, volume = 0;
    for (uint32_t level = 0; level < l.levels; level++) {
        const uint64_t cols = div_up(std::max(1u, l.width >> level), f.width);
        const uint32_t rows = static_cast<uint32_t>(div_up(std::max(1u, l.height >> level), f.height));
        const uint64_t tall = 8ull * std::min(bh0, block_height_gobs(rows));
        const uint64_t row_bytes = (cols * f.bytes + 63) & ~uint64_t{63};
        const uint64_t level_size = storage_product({row_bytes, div_up(rows, tall) * tall});
        if (!level_size || level_size > UINT64_MAX - layer) return refused();
        layer += level_size;
        if (l.target == 2 && l.samples == 1) {
            const uint64_t slices = storage_product({level_size, std::max(1u, l.depth >> level)});
            if (!slices || slices > UINT64_MAX - volume) return refused();
            volume += slices;
        }
    }
    const uint64_t block = 512ull * bh0;  // 64 bytes x 8 rows x the block height
    l.block_height_log2 = uint32_t(std::countr_zero(bh0));
    l.custom_block_height = packaged && l.block_height_log2 != nx::gpu::default_block_height_log2(rows0);
    const uint64_t layer_stride = storage_product({div_up(layer, block), block});
    l.size = storage_product({layer_stride, l.depth, l.samples});
    if (!l.size) return refused();
    l.used_size = l.samples > 1 ? l.size : volume ? volume : l.size - layer_stride + layer;
    l.alignment = block;
    return l;
}

NX_HLE("nvnTextureBuilderGetStorageSize", storage_size);
NX_HLE("nvnTextureBuilderGetStorageAlignment", storage_alignment);
NX_HLE("nvnTextureBuilderGetStorageClass", storage_class);
NX_HLE("nvnTextureBuilderGetRawStorageClass", storage_class);

}  // namespace nx::nvn
