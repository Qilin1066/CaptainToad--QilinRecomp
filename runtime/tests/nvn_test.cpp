// The NVN front end (runtime/src/nvn) without a game: the test plays the SDK driver's part (the builders' getters) and
// the renderer's (what is submitted is kept). Memory pools and buffers by address, samplers and textures made again,
// command lists that call others, longer than the room made for them, or with nothing but counter reports.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <nx/pacing/pacing.hpp>
#include <nx/render/render.hpp>

#include "guest_sched.h"
#include "kernel.h"
#include "nvn/command_buffer.hpp"
#include "nvn/gpu_addresses.hpp"
#include "nvn/nvn.hpp"
#include "nvn/objects.hpp"

namespace {
thread_local int fail_allocation_after = -1;
}

#if defined(__GNUC__)  // Avoid inlining malloc/free across the replacement allocation functions.
#define QILIN_APART __attribute__((noinline))
#else
#define QILIN_APART
#endif
QILIN_APART void* operator new(size_t size) {
    if (fail_allocation_after == 0) throw std::bad_alloc{};
    if (fail_allocation_after > 0) --fail_allocation_after;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc{};
}
QILIN_APART void operator delete(void* p) noexcept { std::free(p); }
QILIN_APART void operator delete(void* p, size_t) noexcept { std::free(p); }
#undef QILIN_APART

namespace {

int g_failed = 0;
void check(bool ok, const char* what) {
    if (!ok) std::printf("nvn_test: FAILED: %s\n", what), ++g_failed;
}

std::map<std::string, nx::HleFn, std::less<>>& functions() {
    static std::map<std::string, nx::HleFn, std::less<>> map;
    return map;
}

// The driver's builders and states, as the test fills them (the runtime only reads them through the getters).
struct PoolBuilder {
    uint64_t memory = 0, size = 0;
    uint32_t flags = 0;
};
struct BufferBuilder {
    uint64_t pool = 0, offset = 0, size = 0;
};
struct SamplerBuilder {  // (0x60 bytes, as NVN's)
    uint32_t min = 1, mag = 1, wrap[3]{}, compare[2]{}, reduction = 0;
    float lod[2]{0, 1000}, border[4]{}, bias = 0, anisotropy = 1;
    uint32_t rest[8]{};
};
static_assert(sizeof(SamplerBuilder) == 0x60);
struct TextureBuilder {  // (0x80 bytes, as NVN's)
    uint64_t pool = 0, offset = 0;
    uint32_t flags = 0, target = 1, width = 64, height = 64, depth = 1, levels = 1, format = 0x25, samples = 1, stride = 0;
    uint32_t rest[19]{};
};
static_assert(sizeof(TextureBuilder) == 0x80);

constexpr const char* kGetters[] = {
    "", "nvnMemoryPoolBuilderGetMemory", "nvnMemoryPoolBuilderGetSize", "nvnMemoryPoolBuilderGetFlags",
    "nvnBufferBuilderGetMemoryPool", "nvnBufferBuilderGetMemoryOffset", "nvnBufferBuilderGetSize",
    "nvnSamplerBuilderGetMinMagFilter", "nvnSamplerBuilderGetWrapMode", "nvnSamplerBuilderGetLodClamp",
    "nvnSamplerBuilderGetCompare", "nvnSamplerBuilderGetBorderColor", "nvnSamplerBuilderGetReductionFilter",
    "nvnSamplerBuilderGetLodBias", "nvnSamplerBuilderGetMaxAnisotropy", "nvnTextureBuilderGetFormat",
    "nvnTextureBuilderGetTarget", "nvnTextureBuilderGetWidth", "nvnTextureBuilderGetHeight", "nvnTextureBuilderGetDepth",
    "nvnTextureBuilderGetLevels", "nvnTextureBuilderGetSamples", "nvnTextureBuilderGetStride", "nvnTextureBuilderGetFlags",
    "nvnTextureBuilderGetMemoryPool", "nvnTextureBuilderGetMemoryOffset", "nvnVertexAttribStateGetFormat",
    "nvnVertexAttribStateGetStreamIndex", "nvnVertexStreamStateGetStride", "nvnVertexStreamStateGetDivisor",
    "nvnTextureBuilderGetPackagedTextureLayout", "nvnTextureViewGetLayers", "nvnTextureViewGetLevels",
    "nvnTextureViewGetSwizzle", "nvnTextureViewGetFormat"};
uint64_t g_asked = 0;  // calls into the driver

std::vector<nx::render::TextureId> g_made, g_gone;  // textures the renderer heard of
std::vector<nx::render::TextureId> g_written;
size_t g_write_batches = 0;
std::vector<nx::render::TextureCreation> g_rebound;
std::vector<std::pair<uint64_t, uint64_t>> g_leaving;
size_t g_retirement_batches = 0;
size_t g_finished_tickets = 0;
size_t g_destroyed_at_finish = 0;
bool g_refuse_texture_batch = false;
std::vector<nx::render::Command> g_drawn;           // the commands submitted, in order

template <class T>
void put(uint64_t at, T v) {
    std::memcpy(reinterpret_cast<void*>(at), &v, sizeof v);
}

uint64_t call(const char* name, std::initializer_list<uint64_t> args) {
    static thread_local nx::CPU cpu{};
    const auto it = functions().find(std::string_view(name));
    if (it == functions().end()) {
        std::printf("nvn_test: no function %s\n", name);
        std::exit(2);
    }
    std::fill(std::begin(cpu.x), std::end(cpu.x), 0);
    size_t k = 0;
    for (const uint64_t a : args) cpu.x[k++] = a;
    it->second(cpu);
    return cpu.x[0];
}
template <class T>
uint64_t at(T& v) {
    return reinterpret_cast<uint64_t>(&v);
}

}  // namespace

// ---- what the NVN layer uses of the runtime ----------------------------------------------------------------------

namespace nx {
bool g_trace = false;
std::atomic<uint64_t> g_frame{0};
HleRegistrar::HleRegistrar(const char* name, HleFn fn) { functions()[name] = fn; }
std::mutex g_log_lock;
char g_last_log[512];  // (no allocation: some tests count them)
void log(const char* format, ...) {
    const std::lock_guard lock(g_log_lock);
    va_list args;
    va_start(args, format);
    std::vsnprintf(g_last_log, sizeof g_last_log, format, args);
    va_end(args);
}
void fatal(const char* format, ...) {
    va_list list;
    va_start(list, format);
    std::vprintf(format, list);
    va_end(list);
    std::exit(3);
}
const LoadedModule& texture_format_module() {
    static const auto formats = [] {
        std::array<std::array<uint32_t, 12>, 0xd0> table{};
        table[0][2] = 0x101; table[0][4] = 0x1000000;
        table[1][2] = 0x80101; table[1][4] = 0x1000001;
        table[0x25][2] = 0x8080101; table[0x25][4] = 0x1000004;
        table[0x49][2] = 0x404; table[0x49][4] = 0x1000008;
        table[0x87][2] = 0x404; table[0x87][4] = 0x1010010;
        return table;
    }();
    static const ModuleInfo info = [] {
        ModuleInfo metadata{};
        metadata.data_size = sizeof formats;
        return metadata;
    }();
    static const LoadedModule module{&info, reinterpret_cast<uint64_t>(formats.data()), sizeof formats, nullptr};
    return module;
}
uint64_t find_symbol(const char* name) {
    return std::string_view(name) == "nvnBootstrapLoader" ? texture_format_module().base : 0;
}
const LoadedModule* module_at(uint64_t address) {
    const auto& module = texture_format_module();
    return address == module.base ? &module : nullptr;
}
constinit thread_local KThread* t_self = nullptr;
uint64_t system_tick() { return 1000; }
uint64_t heap_size() { return 0; }
KernelCounts kernel_counts() { return {}; }
bool stub_report_enabled() { return false; }
void stub_hit(const char*, std::string_view) {}
const char* hle_current_name() { return ""; }
namespace sched {
bool on() { return false; }
void presented(KThread&) {}
}  // namespace sched
namespace pacing {
void set_present_interval(int) {}
uint64_t schedule_present() { return 0; }
void sleep_until(uint64_t) {}
uint64_t next_start(uint64_t flip) { return flip; }
uint64_t now_ns() { return 0; }
}  // namespace pacing

namespace nvn {
uint64_t literal_proc(CPU&, const char* name) {
    for (size_t k = 1; k < std::size(kGetters); ++k)
        if (!std::strcmp(kGetters[k], name)) return k;
    return 0;
}
uint64_t real_proc(CPU& c, const char* name) { return literal_proc(c, name); }
uint64_t scratch(size_t size) {
    static thread_local std::array<uint64_t, 64> room;
    return size <= sizeof room ? reinterpret_cast<uint64_t>(room.data()) : 0;
}
uint64_t guest_call(CPU& c, uint64_t fn, std::initializer_list<uint64_t> args) {
    ++g_asked;
    const uint64_t* a = args.begin();
    const std::string_view n = kGetters[fn];
    if (n.starts_with("nvnMemoryPoolBuilder")) {
        const auto& b = *reinterpret_cast<const PoolBuilder*>(a[0]);
        return n.ends_with("Memory") ? b.memory : n.ends_with("Size") ? b.size : b.flags;
    }
    if (n.starts_with("nvnBufferBuilder")) {
        const auto& b = *reinterpret_cast<const BufferBuilder*>(a[0]);
        return n.ends_with("Pool") ? b.pool : n.ends_with("Offset") ? b.offset : b.size;
    }
    if (n.starts_with("nvnSamplerBuilder")) {
        const auto& b = *reinterpret_cast<const SamplerBuilder*>(a[0]);
        if (n.ends_with("Filter") && args.size() == 3) put(a[1], b.min), put(a[2], b.mag);
        else if (n.ends_with("WrapMode")) put(a[1], b.wrap[0]), put(a[2], b.wrap[1]), put(a[3], b.wrap[2]);
        else if (n.ends_with("LodClamp")) put(a[1], b.lod[0]), put(a[2], b.lod[1]);
        else if (n.ends_with("Compare")) put(a[1], b.compare[0]), put(a[2], b.compare[1]);
        else if (n.ends_with("BorderColor")) std::memcpy(reinterpret_cast<void*>(a[1]), b.border, sizeof b.border);
        else if (n.ends_with("LodBias")) c.v[0].f32[0] = b.bias;
        else if (n.ends_with("MaxAnisotropy")) c.v[0].f32[0] = b.anisotropy;
        else return b.reduction;
        return 0;
    }
    if (n == "nvnTextureViewGetLayers") {
        put(a[1], ld<uint32_t>(a[0]));
        put(a[2], ld<uint32_t>(a[0] + 4));
        return 1;
    }
    if (n == "nvnTextureViewGetLevels") {
        const uint32_t count = ld<uint32_t>(a[0] + 12);
        if (!count) return 0;
        put(a[1], ld<uint32_t>(a[0] + 8));
        put(a[2], count);
        return 1;
    }
    if (n.starts_with("nvnTextureView")) return 0;
    if (n.starts_with("nvnTextureBuilder")) {
        const auto& b = *reinterpret_cast<const TextureBuilder*>(a[0]);
        if (n.ends_with("PackagedTextureLayout")) {
            put(a[1], uint64_t{b.rest[1]});
            return b.rest[0];
        }
        return n.ends_with("Format")   ? b.format
               : n.ends_with("Target") ? b.target
               : n.ends_with("Width")  ? b.width
               : n.ends_with("Height") ? b.height
               : n.ends_with("Depth")  ? b.depth
               : n.ends_with("Levels") ? b.levels
               : n.ends_with("Samples") ? b.samples
               : n.ends_with("Stride") ? b.stride
               : n.ends_with("Flags")  ? b.flags
               : n.ends_with("Pool")   ? b.pool
                                       : b.offset;
    }
    // Vertex states: a word (format << 8 | stream), two words (stride, divisor).
    if (n == "nvnVertexAttribStateGetFormat") {
        put(a[1], ld<uint32_t>(a[0]) >> 8), put(a[2], uint64_t{0});
        return 0;
    }
    if (n == "nvnVertexAttribStateGetStreamIndex") return ld<uint32_t>(a[0]) & 0xFF;
    return ld<uint32_t>(a[0] + (n.ends_with("Divisor") ? 4 : 0));
}
}  // namespace nvn

namespace render {
void create_texture(TextureId id, const TextureDesc&) { g_made.push_back(id); }
void replace_texture_backings(std::span<const TextureCreation> textures) {
    if (!textures.empty() && g_refuse_texture_batch) throw std::bad_alloc{};
    g_rebound.insert(g_rebound.end(), textures.begin(), textures.end());
}
void memory_leaving(uint64_t address, uint64_t size) { g_leaving.emplace_back(address, size); }
void memory_leaving(std::span<MemoryRange> ranges) {
    ranges = coalesce_memory_ranges(ranges);
    if (!ranges.empty()) ++g_retirement_batches;
    for (const auto range : ranges) memory_leaving(range.first, range.last - range.first + 1);
}
void destroy_texture(TextureId id) { g_gone.push_back(id); }
void texture_written(TextureId id) { g_written.push_back(id); }
void textures_written(std::span<const TextureId> ids) {
    ++g_write_batches;
    g_written.insert(g_written.end(), ids.begin(), ids.end());
}
void register_texture(uint64_t, uint32_t, TextureId, const TextureView&) {}
void register_sampler(uint64_t, uint32_t, const SamplerDesc&) {}
void set_address_resolver(const uint8_t* (*)(uint64_t)) {}
void set_window_origin(uint32_t) {}
void set_depth_mode(uint32_t) {}
void submit(std::vector<std::shared_ptr<const CommandList>>&& lists) {
    std::vector<std::span<const Command>> stretches;
    for (const auto& list : lists) append_stretches(*list, stretches);
    for (const auto& s : stretches) g_drawn.insert(g_drawn.end(), s.begin(), s.end());
}
void submit(std::span<const std::shared_ptr<const CommandList>> lists) {
    submit(std::vector<std::shared_ptr<const CommandList>>(lists.begin(), lists.end()));
}
void present(TextureId, uint64_t, Rect) {}
void flipped(uint64_t) {}
void finish() {}
uint64_t fence() { return 0; }
void finish_to(uint64_t) {
    ++g_finished_tickets;
    g_destroyed_at_finish = g_gone.size();
}
}  // namespace render
#if TOAD_REPLAY
namespace replay {
void on_present() {}
}  // namespace replay
#endif
}  // namespace nx

// ---- the tests -----------------------------------------------------------------------------------------------------

namespace {

using nx::render::CommandList;
using Opaque = std::array<uint64_t, 32>;  // an NVN object's memory in the game

struct Pool {
    std::unique_ptr<uint8_t[]> memory;
    Opaque object{};
    uint64_t size = 0;
    explicit Pool(uint64_t bytes) : memory(new uint8_t[bytes]()), size(bytes) { make(); }
    void make() {
        PoolBuilder b{reinterpret_cast<uint64_t>(memory.get()), size, 0};
        check(call("nvnMemoryPoolInitialize", {at(object), at(b)}) == 1, "a pool is made");
    }
    uint64_t gpu() { return call("nvnMemoryPoolGetBufferAddress", {at(object)}); }
};

uint64_t offset_in(const Pool& p, uint64_t gpu, uint64_t* available = nullptr) {
    const uint64_t host = nx::nvn::gpu_host(gpu, available);
    return host ? host - reinterpret_cast<uint64_t>(p.memory.get()) : UINT64_MAX;
}

void test_addresses() {
    std::vector<std::unique_ptr<Pool>> pools;  // more than a thread remembers
    for (int k = 0; k < 7; ++k) pools.push_back(std::make_unique<Pool>(0x1000u * unsigned(k + 1)));
    bool right = true;
    for (int round = 0; round < 3; ++round)
        for (auto& p : pools) {
            uint64_t available = 0;
            const uint64_t gpu = p->gpu();
            right = right && offset_in(*p, gpu + 0x123, &available) == 0x123 && available == p->size - 0x123;
            right = right && offset_in(*p, gpu + p->size - 1, &available) == p->size - 1 && available == 1;
            right = right && !nx::nvn::gpu_host(gpu + p->size, &available) && available == 0;
        }
    check(right && !nx::nvn::gpu_host(0) && !nx::nvn::gpu_host(0x1000), "addresses: each pool's, to its last byte");

    // A pool that goes takes its addresses with it, on every thread that knew them; made again it has new ones.
    Pool& gone = *pools[3];
    const uint64_t before = gone.gpu();
    bool knew = false, forgot = false;
    std::atomic<int> step{0};
    std::thread other([&] {
        knew = offset_in(gone, before) == 0;
        step = 1;
        while (step != 2) std::this_thread::yield();
        forgot = !nx::nvn::gpu_host(before);
    });
    while (step != 1) std::this_thread::yield();
    check(offset_in(gone, before) == 0, "addresses: a pool's first byte");
    call("nvnMemoryPoolFinalize", {at(gone.object)});
    step = 2;
    other.join();
    check(knew && forgot && !nx::nvn::gpu_host(before), "addresses: gone with their pool on every thread");
    gone.make();
    check(gone.gpu() != before && offset_in(gone, gone.gpu()) == 0 && !nx::nvn::gpu_host(before),
          "addresses: a pool made again has new ones");
    for (auto& p : pools) call("nvnMemoryPoolFinalize", {at(p->object)});
}

// A range of twenty steps, gone round many times over with pools that stay, come and go: no two that live or rest ever
// meet, a range that came back is given only after all the others, and nothing is lost for good.
void test_address_range() {
    using nx::nvn::GpuAddresses;
    constexpr uint64_t kFirst = 0x100000, kStep = GpuAddresses::kAlign, kLimit = kFirst + 20 * kStep;
    GpuAddresses addresses(kFirst, kLimit);
    const uint64_t stays = addresses.give(kStep, 0);  // (two steps: the gap)
    std::map<uint64_t, uint64_t> live{{stays, kStep}};
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> gone;  // -> (size, when)
    uint64_t now = 0, wraps = 0, last = stays;
    uint32_t random = 12345;
    bool apart = stays == kFirst, rested = true, inside = true;
    for (int k = 0; k < 20000; ++k) {
        random = random * 1664525u + 1013904223u;
        now += random >> 30;
        if (random >> 16 & 1 && live.size() > 1) {
            auto it = std::next(live.begin(), 1 + (random >> 17) % (live.size() - 1));
            addresses.take_back(it->first, now);
            gone[it->first] = {it->second, now};
            live.erase(it);
            continue;
        }
        const uint64_t size = 1 + (random >> 8) % (3 * kStep);
        const uint64_t at = addresses.give(size, now);
        if (!at) continue;
        wraps += at < last;
        last = at;
        inside = inside && at >= kFirst && at % kStep == 0 && at + size + GpuAddresses::kGap <= kLimit;
        for (const auto& [start, bytes] : live)
            apart = apart && (at + size + GpuAddresses::kGap <= start || start + bytes + GpuAddresses::kGap <= at);
        for (const auto& [start, left] : gone)
            if (at < start + left.first && start < at + size) rested = rested && now - left.second >= GpuAddresses::kRest;
        std::erase_if(gone, [&](const auto& g) { return at < g.first + g.second.first && g.first < at + size; });
        live[at] = size;
    }
    check(apart && inside, "address range: pools never meet, and stay a gap apart");
    check(rested, "address range: one that came back rests first");
    check(wraps > 500, "address range: gone round many times");

    GpuAddresses few(kFirst, kFirst + 6 * kStep);
    const uint64_t a = few.give(kStep, 0), b = few.give(kStep, 0), c = few.give(kStep, 0);
    few.take_back(b, 0);
    few.take_back(b, 0);  // (twice: nothing)
    check(a && b && c && !few.give(kStep, 1) && few.give(kStep, 1, true) == b && !few.give(1, 100),
          "address range: full, the rest given early only when the GPU is done, and full again");
    few.take_back(a, 100), few.take_back(c, 100);
    check(few.give(kStep, 200) == c && few.give(kStep, 200) == a, "address range: upwards first, then from the bottom");
    check(!few.give(UINT64_MAX, 300, true) && !few.give(6 * kStep, 300, true), "address range: more than there is");
}

// More buffers than a thread remembers, asked for in turns while some are made again, go, or become another object.
void test_buffers() {
    Pool pool(1 << 20);
    const uint64_t gpu = pool.gpu(), memory = reinterpret_cast<uint64_t>(pool.memory.get());
    constexpr size_t kCount = 5000;
    std::vector<Opaque> buffers(kCount);
    std::vector<uint64_t> offsets(kCount);
    const auto make = [&](size_t k, uint64_t offset) {
        BufferBuilder b{at(pool.object), offset, 16};
        offsets[k] = offset;
        call("nvnBufferInitialize", {at(buffers[k]), at(b)});
    };
    const auto right = [&] {
        for (size_t k = 0; k < kCount; ++k) {
            const bool there = offsets[k] != UINT64_MAX;
            if (call("nvnBufferGetAddress", {at(buffers[k])}) != (there ? gpu + offsets[k] : 0)) return false;
            if (call("nvnBufferMap", {at(buffers[k])}) != (there ? memory + offsets[k] : 0)) return false;
        }
        return true;
    };
    for (size_t k = 0; k < kCount; ++k) make(k, k * 16);
    check(right() && right(), "buffers: each at its place");
    bool other_right = true;
    std::thread([&] { other_right = right(); }).join();
    for (size_t k = 0; k < kCount; k += 7) make(k, k * 16 + 8);
    check(other_right && right(), "buffers: made again elsewhere");
    for (size_t k = 3; k < kCount; k += 11) call("nvnBufferFinalize", {at(buffers[k])}), offsets[k] = UINT64_MAX;
    check(right() && right(), "buffers: gone after their finalize");
    // One asked for a moment before (still remembered) goes, comes back elsewhere, and is made again in place.
    bool near = true;
    for (size_t k = 100; k < 200; ++k) {
        const auto address = [&] { return call("nvnBufferGetAddress", {at(buffers[k])}); };
        make(k, 32);
        near = near && address() == gpu + 32 && address() == gpu + 32;
        call("nvnBufferFinalize", {at(buffers[k])});
        near = near && address() == 0;
        make(k, 64);
        near = near && address() == gpu + 64;
        make(k, 128);
        near = near && address() == gpu + 128;
    }
    check(near && right(), "buffers: what was just looked up is looked up again after a change");
    call("nvnCommandBufferInitialize", {at(buffers[5]), 0});  // the same memory, another kind of object
    offsets[5] = UINT64_MAX;
    check(right(), "buffers: not found where another object was made");
    for (const Opaque& b : buffers) call("nvnBufferFinalize", {at(b)});
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_buffer_slot_lifetime() {
    Pool pool(4096);
    BufferBuilder builder{at(pool.object), 0, 16};
    Opaque first{}, next{};
    const auto start = nx::nvn::buffer_counts();
    check(call("nvnBufferInitialize", {at(first), at(builder)}) == 1, "buffer slots: create a buffer");
    Opaque alias = first;
    check(call("nvnBufferGetSize", {at(alias)}) == 16, "buffer slots: a current copy resolves to its buffer");
    call("nvnBufferFinalize", {at(first)});
    builder.offset = 64;
    builder.size = 32;
    check(call("nvnBufferInitialize", {at(next), at(builder)}) == 1, "buffer slots: recycle the slot");
    check(call("nvnBufferGetSize", {at(alias)}) == 0 && call("nvnBufferGetAddress", {at(alias)}) == 0 &&
              call("nvnBufferMap", {at(alias)}) == 0 && call("nvnBufferGetMemoryPool", {at(alias)}) == 0,
          "buffer slots: an old copy must not expose the recycled buffer or its old addresses");
    call("nvnBufferFinalize", {at(alias)});
    check(nx::nvn::buffer_counts().used == start.used + 1 &&
              call("nvnBufferGetSize", {at(next)}) == 32,
          "buffer slots: finalizing an old copy leaves the recycled slot live");

    Opaque previous = next;
    builder.offset = 128;
    check(call("nvnBufferInitialize", {at(next), at(builder)}) == 1 &&
              call("nvnBufferGetSize", {at(previous)}) == 32 && call("nvnBufferGetAddress", {at(previous)}) == pool.gpu() + 64 &&
              call("nvnBufferGetAddress", {at(next)}) == pool.gpu() + 128,
          "buffer slots: making another in the same struct leaves the copy of the one before alone");
    Opaque temporary = previous;
    call("nvnCommandBufferInitialize", {at(temporary), 0});
    check(call("nvnBufferGetSize", {at(temporary)}) == 0 && call("nvnBufferGetSize", {at(previous)}) == 32,
          "buffer slots: another object over one copy leaves the others alone");
    builder.offset = pool.size;
    check(call("nvnBufferInitialize", {at(next), at(builder)}) == 0 &&
              call("nvnBufferGetAddress", {at(next)}) == pool.gpu() + 128,
          "buffer slots: a failed replacement preserves the current handle");
    call("nvnBufferFinalize", {at(next)});
    call("nvnBufferFinalize", {at(previous)});
    check(nx::nvn::buffer_counts().used == start.used, "buffer slots: every lifetime is released exactly once");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_buffer_backing_lifetime() {
    Pool pool(4096);
    const BufferBuilder builder{at(pool.object), 32, 64};
    Opaque buffer{};
    check(call("nvnBufferInitialize", {at(buffer), at(builder)}) == 1, "buffer backing: initialize a live view");
    const uint64_t address = call("nvnBufferGetAddress", {at(buffer)});
    const uint64_t mapping = call("nvnBufferMap", {at(buffer)});
    check(address == pool.gpu() + 32 && mapping == reinterpret_cast<uint64_t>(pool.memory.get()) + 32,
          "buffer backing: expose the current pool addresses");

    // Find another pool address sharing the same change counter. Its creation must not invalidate the live buffer.
    std::vector<Opaque> addresses(2048);
    const auto colliding = std::find_if(addresses.begin(), addresses.end(), [&](const Opaque& candidate) {
        return &nx::nvn::made_at(at(candidate)) == &nx::nvn::made_at(at(pool.object));
    });
    check(colliding != addresses.end(), "buffer backing: choose a colliding pool counter");
    if (colliding != addresses.end()) {
        PoolBuilder other{reinterpret_cast<uint64_t>(pool.memory.get()), pool.size, 0};
        call("nvnMemoryPoolInitialize", {at(*colliding), at(other)});
        check(call("nvnBufferGetAddress", {at(buffer)}) == address && call("nvnBufferMap", {at(buffer)}) == mapping,
              "buffer backing: a different pool changing the same counter preserves the live view");
        call("nvnMemoryPoolFinalize", {at(*colliding)});
    }

    Opaque alias = buffer;
    call("nvnMemoryPoolFinalize", {at(pool.object)});
    check(call("nvnBufferGetAddress", {at(buffer)}) == 0 && call("nvnBufferMap", {at(alias)}) == 0,
          "buffer backing: finalizing the pool invalidates addresses in every buffer copy");
    pool.make();
    check(call("nvnBufferGetAddress", {at(alias)}) == 0 && call("nvnBufferMap", {at(buffer)}) == 0,
          "buffer backing: reusing the pool object and host address does not revive an old view");
    check(call("nvnBufferInitialize", {at(buffer), at(builder)}) == 1 &&
              call("nvnBufferGetAddress", {at(buffer)}) == pool.gpu() + 32 &&
              call("nvnBufferMap", {at(buffer)}) == mapping,
          "buffer backing: an explicitly recreated view sees the new pool");
    call("nvnBufferFinalize", {at(alias)});
    call("nvnBufferFinalize", {at(buffer)});
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_virtual_pool_recycled_backing() {
    using nx::nvn::GpuAddresses;
    constexpr uint64_t page = GpuAddresses::kAlign, bytes = 3 * page, limit = uint64_t{1} << 40;
    Pool physical(bytes);
    Opaque virtual_pool{}, reservation{};
    PoolBuilder virtual_storage{0, bytes, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(virtual_storage)}) == 1,
          "virtual backing: reserve a GPU range");
    const uint64_t virtual_gpu = call("nvnMemoryPoolGetBufferAddress", {at(virtual_pool)});
    // Reserve the remaining GPU address space without allocating host memory. The next physical
    // pool must recycle the freed address, even though the original virtual mappings still exist.
    PoolBuilder tail{0, limit - virtual_gpu - bytes - 2 * GpuAddresses::kGap, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(reservation), at(tail)}) == 1,
          "virtual backing: reserve the address space above the two test pools");
    const auto map_page = [&](uint64_t offset) {
        const std::array<uint64_t, 5> request{at(physical.object), offset, offset, page, 0};
        return call("nvnMemoryPoolMapVirtual", {at(virtual_pool), 1, at(request)}) == 1;
    };
    check(map_page(0) && map_page(page) && map_page(2 * page), "virtual backing: map three adjacent pages");
    const auto* mapped_pool = nx::nvn::get<nx::nvn::MemoryPool>(at(virtual_pool));
    check(mapped_pool && mapped_pool->mappings.size() == 1, "virtual backing: adjacent edits coalesce into one mapping");
    uint64_t available = 0;
    check(nx::nvn::gpu_host(virtual_gpu, &available) && available == bytes,
          "virtual backing: coalesce mappings of the same live physical pool");
    const auto original_memory = reinterpret_cast<uint64_t>(physical.memory.get());
    check(nx::nvn::gpu_host(virtual_gpu, &available, page + 1) == original_memory && available == page + 1,
          "virtual backing: a bound can end inside the next contiguous mapping");
    check(nx::nvn::gpu_host(virtual_gpu + page, &available, 0) == original_memory + page && available == 0,
          "virtual backing: a zero limit still resolves the address");
    const uint64_t original_gpu = physical.gpu();
    call("nvnMemoryPoolFinalize", {at(physical.object)});
    std::vector<uint8_t> replacement(bytes);
    const uint64_t new_memory = reinterpret_cast<uint64_t>(replacement.data());
    PoolBuilder new_storage{new_memory, bytes, 0};
    check(call("nvnMemoryPoolInitialize", {at(physical.object), at(new_storage)}) == 1 && physical.gpu() == original_gpu,
          "virtual backing: reuse the physical pool object and its GPU address");
    check(nx::nvn::gpu_host(virtual_gpu, &available) == 0 && available == 0,
          "virtual backing: recycled addresses cannot revive the old mapping");
    check(map_page(0) && nx::nvn::gpu_host(virtual_gpu, &available) == new_memory && available == page,
          "virtual backing: a refreshed page cannot extend into stale adjacent pages");
    check(map_page(page) && nx::nvn::gpu_host(virtual_gpu, &available) == new_memory && available == 2 * page,
          "virtual backing: adjacent refreshed pages can coalesce again");
    check(mapped_pool && mapped_pool->mappings.size() == 2,
          "virtual backing: coalescing preserves the boundary between physical pool lifetimes");
    call("nvnMemoryPoolFinalize", {at(reservation)});
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {at(physical.object)});
}

void test_virtual_mapping_coalescing() {
    constexpr uint64_t page = 4096;
    Pool physical(5 * page);
    Opaque virtual_pool{};
    PoolBuilder reservation{0, physical.size, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)}) == 1, "virtual merge: reserve the address range");
    const auto* state = nx::nvn::get<nx::nvn::MemoryPool>(at(virtual_pool));
    const uint64_t gpu = call("nvnMemoryPoolGetBufferAddress", {at(virtual_pool)});
    using Request = std::array<uint64_t, 5>;
    const auto map = [&](std::span<const Request> requests) {
        return call("nvnMemoryPoolMapVirtual", {at(virtual_pool), requests.size(), at(requests.front())}) == 1;
    };
    const uint64_t backing = at(physical.object);
    const Request middle{backing, page, page, page, 0};
    const std::array reverse{Request{backing, 2 * page, 2 * page, page, 0}, middle,
                             Request{backing, 0, 0, page, 0}};
    check(map(reverse) && state && state->mappings.size() == 1,
          "virtual merge: out-of-order adjacent ranges compact once the batch succeeds");
    const Request hole{0, 0, page, page, 0};
    uint64_t bytes = 0;
    check(map(std::span(&hole, 1)) && state && state->mappings.size() == 2 &&
              nx::nvn::gpu_host(gpu, &bytes) && bytes == page && !nx::nvn::gpu_host(gpu + page),
          "virtual merge: a partial unmap splits the combined mapping");
    const Request shifted{backing, 4 * page, page, page, 0};
    check(map(std::span(&shifted, 1)) && state && state->mappings.size() == 3 &&
              nx::nvn::gpu_host(gpu, &bytes) && bytes == page,
          "virtual merge: adjacent virtual pages with different physical offsets stay separate");
    check(map(std::span(&middle, 1)) && state && state->mappings.size() == 1 &&
              nx::nvn::gpu_host(gpu, &bytes) && bytes == 3 * page,
          "virtual merge: restoring a contiguous middle joins both neighbors");
    fail_allocation_after = 1;  // Allow validation's request list, but no replacement mapping nodes.
    const bool repeated = map(std::span(&middle, 1));
    fail_allocation_after = -1;
    check(repeated && state && state->mappings.size() == 1 && nx::nvn::gpu_host(gpu, &bytes) && bytes == 3 * page,
          "virtual merge: repeating an identical slice leaves its mapping untouched");
    const Request already_unmapped{0, 0, 4 * page, page, 0};
    check(map(std::span(&already_unmapped, 1)) && state && state->mappings.size() == 1,
          "virtual merge: unmapping an empty interval leaves existing mappings untouched");
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {backing});
}

void test_virtual_pool_mapping_allocation_failure() {
    constexpr uint64_t page = nx::nvn::GpuAddresses::kAlign;
    Pool physical(8 * page);
    Opaque virtual_pool{};
    PoolBuilder reservation{0, physical.size, 0x200};
    call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)});
    const uint64_t gpu = call("nvnMemoryPoolGetBufferAddress", {at(virtual_pool)});
    const uint64_t host = reinterpret_cast<uint64_t>(physical.memory.get());
    using Request = std::array<uint64_t, 5>;
    const Request original{at(physical.object), 0, 0, physical.size, 0};
    const std::array<Request, 3> requests{{{at(physical.object), 5 * page, page, 3 * page, 0},
                                            {0, 0, 2 * page, 3 * page, 0},
                                            {at(physical.object), 0, 3 * page, 2 * page, 0}}};
    const auto matches = [&](const std::array<int, 8>& expected) {
        for (size_t k = 0; k < expected.size(); ++k) {
            const uint64_t wanted = expected[k] < 0 ? 0 : host + uint64_t(expected[k]) * page;
            if (nx::nvn::gpu_host(gpu + k * page) != wanted) return false;
        }
        return true;
    };
    bool success = false, rollback = true, caught_in_runtime = true;
    int failures = 0;
    for (int fail = 0; fail < 64 && !success; ++fail) {
        call("nvnMemoryPoolMapVirtual", {at(virtual_pool), 1, at(original)});
        fail_allocation_after = fail;
        try {
            success = call("nvnMemoryPoolMapVirtual", {at(virtual_pool), requests.size(), at(requests)}) == 1;
        } catch (const std::bad_alloc&) {
            caught_in_runtime = false;
        }
        fail_allocation_after = -1;
        if (!success) {
            ++failures;
            rollback &= matches({0, 1, 2, 3, 4, 5, 6, 7});
        }
    }
    check(failures >= 3 && caught_in_runtime, "virtual mapping batch: report allocation failure through the API");
    check(rollback, "virtual mapping batch: allocation failure leaves every original page mapped");
    check(success && matches({0, 5, -1, 0, 1, 5, 6, 7}), "virtual mapping batch: retry applies overlapping requests in order");
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {at(physical.object)});
}

void test_virtual_mapping_page_model() {
    constexpr size_t pages = 32, page_size = 64;
    Pool first(pages * page_size), second(pages * page_size);
    const std::array backings{&first, &second};
    const auto value_at = [](size_t pool, size_t page) { return uint32_t((pool + 1) * 100 + page); };
    for (size_t pool = 0; pool < backings.size(); ++pool)
        for (size_t page = 0; page < pages; ++page)
            put(reinterpret_cast<uint64_t>(backings[pool]->memory.get()) + page * page_size, value_at(pool, page));

    Opaque virtual_pool{};
    PoolBuilder reservation{0, pages * page_size, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)}) == 1, "virtual model: reserve the pool");
    const uint64_t gpu = call("nvnMemoryPoolGetBufferAddress", {at(virtual_pool)});
    std::array<Opaque, pages> textures{};
    TextureBuilder builder;
    builder.pool = at(virtual_pool);
    builder.width = builder.height = 1;
    builder.stride = 32;
    for (size_t i = 0; i < pages; ++i) {
        builder.offset = i * page_size;
        check(call("nvnTextureInitialize", {at(textures[i]), at(builder)}) == 1, "virtual model: initialize an unmapped texture");
    }

    struct Binding {
        size_t pool = 2, offset = 0;  // pool 2 denotes an unmapped page.
        bool operator==(const Binding&) const = default;
    };
    std::array<Binding, pages> mapped{};
    uint32_t seed = 0x592137abu;
    const auto next = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
    };
    const std::array<int32_t, 6> region{0, 0, 0, 1, 1, 1};
    using Request = std::array<uint64_t, 5>;
    bool agrees = true;
    size_t rejections = 0, replacements = 0;
    for (size_t round = 0; round < 240 && agrees; ++round) {
        if (round && round % 29 == 0) {
            const size_t owner = replacements++ % backings.size();
            size_t retired = 0;
            for (auto& binding : mapped) {
                if (binding.pool != owner) continue;
                binding = {};
                ++retired;
            }
            const size_t fences = g_finished_tickets;
            g_rebound.clear();
            g_leaving.clear();
            backings[owner]->make();
            agrees &= g_rebound.size() == retired && g_finished_tickets == fences + (retired != 0);
            agrees &= std::ranges::all_of(g_rebound, [](const auto& update) {
                return !update.desc.memory && update.desc.storage_size == 0;
            });
        }
        auto wanted = mapped;
        std::array<Request, 5> requests{};
        size_t count = 1 + next() % 4;
        for (size_t i = 0; i < count; ++i) {
            const size_t length = 1 + next() % 6;
            const size_t destination = next() % (pages - length + 1);
            const size_t source = next() % (pages - length + 1);
            const size_t pool = next() % 3;
            requests[i] = {pool < backings.size() ? at(backings[pool]->object) : 0,
                           source * page_size, destination * page_size, length * page_size, 0};
            for (size_t j = 0; j < length; ++j)
                wanted[destination + j] = pool < backings.size() ? Binding{pool, source + j} : Binding{};
        }
        size_t changed = 0;
        bool retires_backing = false;
        for (size_t i = 0; i < pages; ++i) {
            if (mapped[i] == wanted[i]) continue;
            ++changed;
            retires_backing |= mapped[i].pool < backings.size();
        }
        const bool invalid = round % 17 == 0;
        const bool refused = !invalid && changed && round % 13 == 0;
        if (invalid) requests[count++] = {at(first.object), 0, pages * page_size, page_size, 0};
        const size_t fences = g_finished_tickets;
        g_rebound.clear();
        g_leaving.clear();
        g_refuse_texture_batch = refused;
        const bool applied = call("nvnMemoryPoolMapVirtual", {at(virtual_pool), count, at(requests)}) == 1;
        g_refuse_texture_batch = false;
        agrees &= applied == (!invalid && !refused);
        agrees &= g_rebound.size() == (applied ? changed : 0);
        agrees &= g_finished_tickets == fences + (applied && retires_backing);
        if (applied) mapped = wanted;
        else ++rejections;

        for (size_t page = 0; page < pages; ++page) {
            const auto binding = mapped[page];
            const bool backed = binding.pool < backings.size();
            uint64_t memory = 0, span = 0;
            uint32_t value = UINT32_MAX;
            if (backed) {
                memory = reinterpret_cast<uint64_t>(backings[binding.pool]->memory.get()) + binding.offset * page_size;
                value = value_at(binding.pool, binding.offset);
                size_t end = page + 1;
                while (end < pages && mapped[end] == Binding{binding.pool, binding.offset + end - page}) ++end;
                span = (end - page) * page_size;
            }
            uint64_t available = UINT64_MAX;
            agrees &= nx::nvn::gpu_host(gpu + page * page_size, &available) == memory && available == span;
            agrees &= nx::nvn::gpu_host(gpu + page * page_size, &available, 32) == memory &&
                      available == std::min<uint64_t>(span, 32);
            uint32_t actual = UINT32_MAX;
            call("nvnTextureReadTexels", {at(textures[page]), 0, at(region), at(actual)});
            agrees &= actual == value;
        }
        if (!agrees) std::printf("virtual model: mismatch in batch %zu\n", round);
    }
    check(agrees && rejections >= 20 && replacements == 8,
          "virtual model: CPU reads, GPU spans, renderer changes and rollback match 240 batches and eight backing pool replacements");
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {at(first.object)});
    call("nvnMemoryPoolFinalize", {at(second.object)});
}

void test_buffer_pool_storage() {
    Pool pool(4096);
    BufferBuilder builder{at(pool.object), 4096 - 64, 64};
    Opaque exact{}, too_short{}, absent{}, empty{};
    check(call("nvnBufferInitialize", {at(exact), at(builder)}) == 1 &&
              call("nvnBufferGetAddress", {at(exact)}) == pool.gpu() + builder.offset,
          "buffers: storage can end at the pool boundary");
    ++builder.offset;
    check(call("nvnBufferInitialize", {at(too_short), at(builder)}) == 0 &&
              call("nvnBufferMap", {at(too_short)}) == 0,
          "buffers: reject a range one byte beyond the memory pool");
    builder.pool = 0;
    check(call("nvnBufferInitialize", {at(absent), at(builder)}) == 0, "buffers: reject an absent pool");
    builder = {at(pool.object), pool.size, 0};
    check(call("nvnBufferInitialize", {at(empty), at(builder)}) == 1 &&
              call("nvnBufferGetSize", {at(empty)}) == 0,
          "buffers: an empty buffer can end at the pool boundary");
    for (auto* buffer : {&exact, &too_short, &absent, &empty}) call("nvnBufferFinalize", {at(*buffer)});

    Opaque gpu_only{}, virtual_pool{}, direct_buffer{}, virtual_buffer{};
    const uint64_t host = reinterpret_cast<uint64_t>(pool.memory.get());
    PoolBuilder gpu_only_storage{host, pool.size, 0x21};  // CPU_NO_ACCESS | GPU_CACHED
    PoolBuilder reservation{0, pool.size, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(gpu_only), at(gpu_only_storage)}) == 1 &&
              call("nvnMemoryPoolMap", {at(gpu_only)}) == 0,
          "buffers: a GPU-only pool does not expose a guest CPU mapping");
    builder = {at(gpu_only), 64, 128};
    check(call("nvnBufferInitialize", {at(direct_buffer), at(builder)}) == 1 &&
              call("nvnBufferMap", {at(direct_buffer)}) == 0 &&
              nx::nvn::gpu_host(call("nvnBufferGetAddress", {at(direct_buffer)})) == host + 64,
          "buffers: GPU-only buffers resolve for rendering without exposing host memory through Map");
    check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)}) == 1, "buffers: reserve a virtual pool");
    const std::array<uint64_t, 5> mapping{at(pool.object), 0, 0, pool.size, 0};
    check(call("nvnMemoryPoolMapVirtual", {at(virtual_pool), 1, at(mapping)}) == 1, "buffers: back the virtual pool");
    builder.pool = at(virtual_pool);
    check(call("nvnBufferInitialize", {at(virtual_buffer), at(builder)}) == 1 &&
              call("nvnBufferMap", {at(virtual_buffer)}) == 0 &&
              nx::nvn::gpu_host(call("nvnBufferGetAddress", {at(virtual_buffer)})) == host + 64,
          "buffers: virtual backing supplies a GPU address without exposing a guest CPU mapping");
    call("nvnBufferFinalize", {at(direct_buffer)});
    call("nvnBufferFinalize", {at(virtual_buffer)});
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {at(gpu_only)});
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_samplers() {
    SamplerBuilder a, b;
    b.wrap[0] = 3, b.bias = 0.5f, b.border[2] = 1;
    std::array<uint8_t, 0x60> first, again, other;
    first.fill(1), again.fill(2), other.fill(3);
    call("nvnSamplerInitialize", {at(first), at(a)});
    const uint64_t asked = g_asked;
    SamplerBuilder copy = a;  // (elsewhere, as a builder on the game's stack is)
    call("nvnSamplerInitialize", {at(again), at(copy)});
    check(asked && g_asked == asked, "samplers: the driver isn't asked again about the same builder");
    call("nvnSamplerInitialize", {at(other), at(b)});
    check(first == again && first != other, "samplers: the same state is the same bytes, another state isn't");
    std::array<uint32_t, 3> wrap{9, 9, 9}, plain{9, 9, 9};
    std::array<float, 4> border{};
    call("nvnSamplerGetWrapMode", {at(other), at(wrap[0]), at(wrap[1]), at(wrap[2])});
    call("nvnSamplerGetWrapMode", {at(again), at(plain[0]), at(plain[1]), at(plain[2])});
    call("nvnSamplerGetBorderColor", {at(other), at(border)});
    check(wrap[0] == 3 && plain[0] == 0 && border[2] == 1.0f, "samplers: each has its own state");
}

void test_textures() {
    Pool pool(1 << 20);
    TextureBuilder b;
    b.pool = at(pool.object), b.offset = 0x2000;
    Opaque first{}, again{}, other{};
    g_made.clear(), g_gone.clear();
    call("nvnTextureInitialize", {at(first), at(b)});
    const uint64_t asked = g_asked;
    call("nvnTextureInitialize", {at(again), at(b)});
    const uint64_t second = g_asked;
    call("nvnTextureInitialize", {at(again), at(b)});
    check(second >= asked && g_asked == second && nx::nvn::object_id(at(first)) == nx::nvn::object_id(at(again)) &&
              g_made.size() == 1, "textures: the same memory and shape is the same texture, not asked about again");
    b.width = 128;
    call("nvnTextureInitialize", {at(other), at(b)});
    check(nx::nvn::object_id(at(other)) != nx::nvn::object_id(at(first)) && g_made.size() == 2 &&
              call("nvnTextureGetWidth", {at(other)}) == 128 && call("nvnTextureGetWidth", {at(first)}) == 64,
          "textures: another shape is another one");
    // They go with their pool; the same builder afterwards makes the texture anew.
    g_leaving.clear();
    const size_t finished = g_finished_tickets;
    call("nvnMemoryPoolFinalize", {at(pool.object)});
    check(g_gone.size() == 2, "textures: gone with their pool");
    check(g_leaving == std::vector<std::pair<uint64_t, uint64_t>>{{reinterpret_cast<uint64_t>(pool.memory.get()), pool.size}} &&
              g_finished_tickets == finished + 1 && g_destroyed_at_finish == g_gone.size(),
          "textures: a physical pool drains prefetch and renderer work after queuing its texture removals");
    pool.make();
    call("nvnTextureInitialize", {at(other), at(b)});
    check(g_made.size() == 3 && call("nvnTextureGetWidth", {at(other)}) == 128, "textures: made anew in the pool made again");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_storage_bounds() {
    TextureBuilder builder;
    builder.target = 2;
    builder.width = UINT32_MAX;
    builder.height = 1;
    builder.depth = 1;
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) == (uint64_t{1} << 37),
          "textures: rounding a wide level to GOBs keeps its full width");
    builder.width = UINT32_MAX - 1024;
    builder.height = UINT32_MAX - 1024;
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) == 0,
          "textures: reject block-linear storage whose level size overflows");
    builder.height = 1'000'000'000;
    builder.levels = 2;
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) == 0,
          "textures: reject a mip chain that overflows even though its levels fit separately");
    builder.height = UINT32_MAX - 1024;
    builder.levels = 1;
    builder.depth = 2;
    builder.width = 64;
    builder.stride = UINT32_MAX;
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) == 0,
          "textures: reject pitch-linear storage whose slice chain overflows");

    Pool pool(1 << 16);
    builder = {};
    builder.pool = at(pool.object);
    builder.levels = 8;  // A 64x64 texture stops at its seventh level, 1x1.
    Opaque texture{};
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) == 0,
          "textures: reject a mip chain extending below 1x1");
    const size_t renderer_textures = g_made.size();
    check(call("nvnTextureInitialize", {at(texture), at(builder)}) == 0 && g_made.size() == renderer_textures,
          "textures: invalid storage cannot register a renderer texture");
    check(std::strstr(nx::g_last_log, "64 x 64 x 1, format 25, target 1, levels 8") != nullptr,
          "textures: the log says what was refused");
    builder.width = 1;
    builder.height = 1;
    builder.depth = 8;
    builder.levels = 4;
    builder.target = 2;
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) > 0,
          "textures: a volume can mipmap along its depth");
    builder.target = 4;
    check(call("nvnTextureBuilderGetStorageSize", {at(builder)}) == 0,
          "textures: array layers cannot extend the mip chain");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_pool_replacement() {
    Pool pool(1 << 16), unrelated(1 << 16);
    TextureBuilder builder;
    builder.pool = at(pool.object);
    Opaque original{}, other{};
    call("nvnTextureInitialize", {at(original), at(builder)});
    const uint64_t id = nx::nvn::object_id(at(original));
    builder.pool = at(unrelated.object);
    call("nvnTextureInitialize", {at(other), at(builder)});
    const uint64_t other_id = nx::nvn::object_id(at(other));
    const uint64_t gpu = pool.gpu();
    const size_t destroyed = g_gone.size();
    std::vector<uint8_t> replacement(pool.size);
    PoolBuilder storage{reinterpret_cast<uint64_t>(replacement.data()), pool.size, 0};
    check(call("nvnMemoryPoolInitialize", {at(pool.object), at(storage)}) == 1, "textures: replace a pool in place");
    check(!nx::nvn::get<nx::nvn::Texture>(id) && g_gone.size() == destroyed + 1 && g_gone.back() == id,
          "textures: replacing the pool retires its old renderer texture");
    check(nx::nvn::get<nx::nvn::Texture>(other_id) != nullptr && pool.gpu() != gpu && !nx::nvn::gpu_host(gpu),
          "textures: only the replaced pool loses its textures and addresses");
    builder.pool = at(pool.object);
    Opaque remade{};
    const size_t created = g_made.size();
    check(call("nvnTextureInitialize", {at(remade), at(builder)}) == 1 && g_made.size() == created + 1,
          "textures: the same builder on the replacement pool must announce a fresh image");
    const auto* texture = nx::nvn::get<nx::nvn::Texture>(nx::nvn::object_id(at(remade)));
    check(texture && texture->memory == storage.memory && texture->gpu == pool.gpu(),
          "textures: recreated textures use the replacement pool's CPU and GPU addresses");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
    const size_t kept = g_made.size();
    builder.pool = at(unrelated.object);
    builder.target = 4;  // The other pool's 2D array of one layer still uses its existing 2D image.
    Opaque alias{};
    check(call("nvnTextureInitialize", {at(alias), at(builder)}) == 1 &&
              nx::nvn::render_texture(at(alias)) == other_id && g_made.size() == kept,
          "textures: pool teardown preserves the other pool's shared image index");
    call("nvnMemoryPoolFinalize", {at(unrelated.object)});
}

void test_texture_pool_flush() {
    Pool pool(1 << 16), unrelated(1 << 16);
    TextureBuilder builder;
    builder.pool = at(pool.object);
    builder.width = 1;
    builder.height = 1;
    Opaque first{}, alias{}, second{}, other{};
    call("nvnTextureInitialize", {at(first), at(builder)});
    builder.target = 4;
    call("nvnTextureInitialize", {at(alias), at(builder)});
    const uint64_t first_image = nx::nvn::render_texture(at(first));
    check(first_image == nx::nvn::render_texture(at(alias)), "texture flush: the two views share an image");
    builder.target = 1;
    builder.offset = 1024;
    call("nvnTextureInitialize", {at(second), at(builder)});
    const uint64_t second_image = nx::nvn::render_texture(at(second));
    builder.pool = at(unrelated.object);
    builder.offset = 0;
    call("nvnTextureInitialize", {at(other), at(builder)});
    const auto flush = [&](uint64_t offset, uint64_t size) {
        g_written.clear();
        call("nvnMemoryPoolFlushMappedRange", {at(pool.object), offset, size});
    };
    flush(512, 512);
    check(g_written.empty(), "texture flush: touching an endpoint does not dirty an image");
    flush(0, 0);
    check(g_written.empty(), "texture flush: an empty write does not dirty an image");
    flush(511, 1);
    check(g_written == std::vector<uint64_t>{first_image}, "texture flush: notify an aliased image once");
    flush(1024, 1);
    check(g_written == std::vector<uint64_t>{second_image}, "texture flush: notify just the later image");
    const auto before_batch = g_write_batches;
    flush(0, pool.size);
    check(g_written == std::vector<uint64_t>{std::min(first_image, second_image), std::max(first_image, second_image)} &&
              g_write_batches == before_batch + 1,
          "texture flush: batch the distinct overlapping images without touching another pool");

    Opaque buffer{};
    BufferBuilder buffer_builder{at(pool.object), 768, 512};
    check(call("nvnBufferInitialize", {at(buffer), at(buffer_builder)}) == 1, "buffer flush: make a shared buffer");
    g_written.clear();
    call("nvnBufferFlushMappedRange", {at(buffer), 256, 1});
    check(g_written == std::vector<uint64_t>{second_image}, "buffer flush: use the buffer's offset within the pool");
    g_written.clear();
    call("nvnBufferFlushMappedRange", {at(buffer), 256, 257});
    call("nvnBufferFlushMappedRange", {at(buffer), 256, 0});
    check(g_written.empty(), "buffer flush: ignore empty or out-of-range writes");
    pool.make();
    builder.pool = at(pool.object);
    builder.offset = 1024;
    Opaque replacement{};
    check(call("nvnTextureInitialize", {at(replacement), at(builder)}) == 1, "buffer flush: recreate the shared texture");
    call("nvnBufferFlushMappedRange", {at(buffer), 256, 1});
    check(g_written.empty(), "buffer flush: an old buffer cannot dirty an image in the replacement pool");
    call("nvnBufferFinalize", {at(buffer)});
    call("nvnMemoryPoolFinalize", {at(pool.object)});
    call("nvnMemoryPoolFinalize", {at(unrelated.object)});
}

void test_indexed_texture_pool_flush() {
    Pool pool(1 << 16);
    TextureBuilder builder;
    builder.pool = at(pool.object);
    builder.width = builder.height = 64;
    builder.stride = 256;
    Opaque wide{};
    check(call("nvnTextureInitialize", {at(wide), at(builder)}) == 1, "indexed flush: make one texture spanning many narrow textures");
    const auto wide_image = nx::nvn::render_texture(at(wide));
    builder.width = builder.height = 1;
    builder.stride = 32;
    std::array<Opaque, 96> narrow{};
    for (size_t i = narrow.size(); i != 0; --i) {
        builder.offset = i * 64;
        check(call("nvnTextureInitialize", {at(narrow[i - 1]), at(builder)}) == 1, "indexed flush: register textures out of offset order");
    }
    const auto flush = [&](uint64_t offset, uint64_t size, std::vector<uint64_t> expected) {
        g_written.clear();
        call("nvnMemoryPoolFlushMappedRange", {at(pool.object), offset, size});
        std::ranges::sort(expected);
        return g_written == expected;
    };
    const auto middle_image = nx::nvn::render_texture(at(narrow[31]));
    for (unsigned i = 0; i < 32; ++i)
        check(flush(32 * 64 + 3, 1, {wide_image, middle_image}), "indexed flush: repeated writes preserve the set of images");
    {
        const std::shared_lock lock(nx::nvn::objects_lock());
        const auto* entries = nx::nvn::pool_textures(at(pool.object));
        check(entries && std::ranges::is_sorted(*entries, {}, &nx::nvn::PoolTexture::offset),
              "indexed flush: repeated writes build the offset index");
    }
    check(flush(32 * 64 + 3, 1, {wide_image, middle_image}),
          "indexed flush: find an overlapping texture that starts before the write");
    check(flush(32 * 64 + 4, 1, {wide_image}), "indexed flush: do not dirty the narrow texture past its final texel");
    Opaque late{};
    builder.offset = 64 + 16;
    check(call("nvnTextureInitialize", {at(late), at(builder)}) == 1, "indexed flush: append a texture inside the indexed range");
    check(flush(builder.offset, 1, {wide_image, nx::nvn::render_texture(at(late))}),
          "indexed flush: a newly registered texture is included in the first write");
    check(flush(UINT64_MAX - 8, 64, {}), "indexed flush: an overflowing end does not wrap into the pool");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_inline_texture_flush() {
    constexpr uint64_t spacing = 64;
    Pool pool(12 * spacing);
    std::array<Opaque, 12> textures{};
    std::array<uint64_t, 12> images{};
    TextureBuilder builder;
    builder.pool = at(pool.object);
    builder.width = builder.height = 1;
    builder.stride = 32;
    for (size_t i = 0; i < textures.size(); ++i) {
        builder.offset = i * spacing;
        check(call("nvnTextureInitialize", {at(textures[i]), at(builder)}) == 1, "inline flush: register a texture");
        images[i] = nx::nvn::render_texture(at(textures[i]));
    }
    constexpr size_t inline_images = 6;
    std::array<Opaque, inline_images> aliases{};
    builder.target = 4;
    for (size_t i = 0; i < aliases.size(); ++i) {
        builder.offset = i * spacing;
        check(call("nvnTextureInitialize", {at(aliases[i]), at(builder)}) == 1 &&
                  nx::nvn::render_texture(at(aliases[i])) == images[i], "inline flush: register an overlapping alias");
    }
    std::vector<uint64_t> small(images.begin(), images.begin() + inline_images);
    std::ranges::sort(small);
    g_written.clear();
    g_written.reserve(images.size());
    bool allocated = false;
    fail_allocation_after = 0;
    try {
        call("nvnMemoryPoolFlushMappedRange", {at(pool.object), 0, inline_images * spacing});
    } catch (const std::bad_alloc&) {
        allocated = true;
    }
    fail_allocation_after = -1;
    check(!allocated && g_written == small, "inline flush: a small multi-image flush needs no allocation and coalesces aliases");
    g_written.clear();
    call("nvnMemoryPoolFlushMappedRange", {at(pool.object), 0, pool.size});
    std::ranges::sort(images);
    check(std::ranges::equal(g_written, images), "inline flush: spilling preserves every image and still coalesces aliases");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_layout_identity() {
    Pool pool(1 << 20);
    TextureBuilder builder;
    builder.pool = at(pool.object);
    Opaque tiled{}, narrow_pitch{}, wide_pitch{}, packaged{}, repeat{};
    call("nvnTextureInitialize", {at(tiled), at(builder)});
    builder.stride = 256;
    call("nvnTextureInitialize", {at(narrow_pitch), at(builder)});
    builder.stride = 512;
    call("nvnTextureInitialize", {at(wide_pitch), at(builder)});
    builder.stride = 0;
    builder.rest[0] = 1;  // A packaged layout with one GOB per block, rather than eight.
    call("nvnTextureInitialize", {at(packaged), at(builder)});
    call("nvnTextureInitialize", {at(repeat), at(builder)});
    const uint64_t tiled_id = nx::nvn::render_texture(at(tiled));
    const uint64_t narrow_id = nx::nvn::render_texture(at(narrow_pitch));
    const uint64_t wide_id = nx::nvn::render_texture(at(wide_pitch));
    const uint64_t packaged_id = nx::nvn::render_texture(at(packaged));
    check(tiled_id != narrow_id && narrow_id != wide_id &&
              call("nvnTextureGetStride", {at(narrow_pitch)}) == 256 && call("nvnTextureGetStride", {at(wide_pitch)}) == 512,
          "textures: different pitches keep separate images even at the same pool offset");
    check(packaged_id != tiled_id && packaged_id == nx::nvn::render_texture(at(repeat)),
          "textures: packaged block height selects its own image and identical layouts still share it");
    check(call("nvnTextureCompare", {at(narrow_pitch), at(wide_pitch)}) == 0 &&
              call("nvnTextureCompare", {at(tiled), at(packaged)}) == 0 &&
              call("nvnTextureCompare", {at(packaged), at(repeat)}) == 1,
          "textures: comparison includes storage layout");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_copy_view_layers() {
    Pool pool(1 << 16);
    for (const uint32_t stride : {32u, 0u}) {
        TextureBuilder builder;
        builder.pool = at(pool.object);
        builder.offset = stride ? 0 : 4096;
        builder.width = 4;
        builder.height = 2;
        builder.depth = 3;
        builder.target = 4;
        builder.stride = stride;
        Opaque texture{};
        check(call("nvnTextureInitialize", {at(texture), at(builder)}) == 1, "texture views: create a layered texture");
        const std::array<uint32_t, 8> view{1, 1};  // Base layer 1, one layer visible.
        const uint32_t rgba = 0x80706050;
        std::array<int32_t, 6> region{0, 0, 0, 1, 1, 1};
        call("nvnTextureWriteTexels", {at(texture), at(view), at(region), at(rgba)});
        const auto read = [&](uint64_t source_view, int32_t layer) {
            uint32_t value = UINT32_MAX;
            region[2] = layer;
            call("nvnTextureReadTexels", {at(texture), source_view, at(region), at(value)});
            return value;
        };
        check(read(0, 0) == 0 && read(0, 1) == rgba && read(at(view), 0) == rgba,
              "texture views: writes target the view's base layer in either storage layout");
        g_written.clear();
        region[2] = 1;
        call("nvnTextureWriteTexels", {at(texture), at(view), at(region), at(rgba)});
        check(g_written.empty() && read(at(view), 1) == UINT32_MAX && read(0, 2) == 0,
              "texture views: a region cannot cross the view into a neighboring layer");
    }
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_copy_compressed_edges() {
    Pool pool(1 << 16);
    for (const uint32_t stride : {32u, 0u}) {
        TextureBuilder builder;
        builder.pool = at(pool.object);
        builder.offset = stride ? 0 : 4096;
        builder.width = stride ? 7 : 15;
        builder.height = stride ? 5 : 11;
        builder.levels = stride ? 1 : 4;
        builder.format = 0x49;  // BC4, 4x4 texels and 8 bytes per block.
        builder.stride = stride;
        Opaque texture{};
        check(call("nvnTextureInitialize", {at(texture), at(builder)}) == 1, "texture edges: create compressed texture");
        const std::array<uint32_t, 8> view{0, 0, stride ? 0u : 1u, 1};  // A 7x5 level in both layouts.
        const uint64_t pattern = 0x1122334455667788ull, replacement = ~pattern;
        const std::array<int32_t, 6> edge{4, 4, 0, 3, 1, 1};
        const std::array<int32_t, 6> too_wide{4, 4, 0, 4, 1, 1};
        const std::array<int32_t, 6> too_tall{4, 4, 0, 3, 2, 1};
        const auto read = [&](const auto& region) {
            uint64_t block = 0;
            call("nvnTextureReadTexels", {at(texture), at(view), at(region), at(block)});
            return block;
        };
        call("nvnTextureWriteTexels", {at(texture), at(view), at(edge), at(pattern)});
        check(read(edge) == pattern, "texture edges: transfer a valid partial block at the mip edge");
        g_written.clear();
        call("nvnTextureWriteTexels", {at(texture), at(view), at(too_wide), at(replacement)});
        call("nvnTextureWriteTexels", {at(texture), at(view), at(too_tall), at(replacement)});
        check(g_written.empty() && read(edge) == pattern,
              "texture edges: reject writes beyond the texel extent even inside the final block");
        check(read(too_wide) == 0 && read(too_tall) == 0,
              "texture edges: reject reads beyond the texel extent even inside the final block");
    }
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_copy_overlapping_memory() {
    Pool pool(1 << 16);
    for (const uint32_t stride : {8u, 0u}) {
        TextureBuilder builder;
        builder.pool = at(pool.object);
        builder.offset = stride ? 0 : 4096;
        builder.width = 2;
        builder.height = 3;
        builder.stride = stride;
        Opaque texture{};
        check(call("nvnTextureInitialize", {at(texture), at(builder)}) == 1, "overlapping texture copy: create texture");
        const auto base = reinterpret_cast<uint64_t>(pool.memory.get() + builder.offset);
        const std::array<uint32_t, 4> source{0x12345678, 0xFEDCBA98, 0xAABBCCDD, 0x55667788};
        put(base, source);
        const std::array<int32_t, 6> lower{0, 1, 0, 2, 2, 1}, upper{0, 0, 0, 2, 2, 1};
        const auto before = nx::nvn::ld<std::array<uint8_t, 48>>(base);
        g_written.clear();
        fail_allocation_after = 0;
        call("nvnTextureWriteTexels", {at(texture), 0, at(lower), base});
        fail_allocation_after = -1;
        check(g_written.empty() && nx::nvn::ld<std::array<uint8_t, 48>>(base) == before,
              "overlapping texture copy: allocation failure preserves all original texels");
        call("nvnTextureWriteTexels", {at(texture), 0, at(lower), base});
        std::array<uint32_t, 4> result{};
        call("nvnTextureReadTexels", {at(texture), 0, at(lower), at(result)});
        check(result == source, "overlapping texture copy: a write snapshots all rows before changing the texture");

        call("nvnTextureWriteTexels", {at(texture), 0, at(upper), at(source)});
        call("nvnTextureReadTexels", {at(texture), 0, at(upper), base + 8});
        std::memcpy(result.data(), reinterpret_cast<const void*>(base + 8), sizeof result);
        check(result == source, "overlapping texture copy: a read preserves all source rows until the output is ready");
    }
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_texture_copy_tracks_virtual_backing() {
    constexpr size_t page = nx::nvn::GpuAddresses::kAlign;
    Pool first(page), second(page);
    Opaque virtual_pool{}, texture{};
    PoolBuilder reservation{0, 2 * page, 0x200};
    call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)});
    TextureBuilder builder;
    builder.pool = at(virtual_pool);
    builder.width = builder.height = 1;
    builder.stride = 32;
    check(call("nvnTextureInitialize", {at(texture), at(builder)}) == 1, "virtual texels: create before mapping");
    Opaque alias{}, unrelated{};
    builder.target = 4;
    call("nvnTextureInitialize", {at(alias), at(builder)});
    builder.target = 1;
    builder.offset = page;
    call("nvnTextureInitialize", {at(unrelated), at(builder)});
    builder.offset = 0;
    const auto image = nx::nvn::render_texture(at(texture));
    check(nx::nvn::render_texture(at(alias)) == image, "virtual texels: both views use the same renderer image");
    uint64_t active = at(texture);
    const std::array<int32_t, 6> region{0, 0, 0, 1, 1, 1};
    const auto map = [&](uint64_t backing, uint64_t offset = 0) {
        const std::array<uint64_t, 5> request{backing, 0, offset, page, 0};
        return call("nvnMemoryPoolMapVirtual", {at(virtual_pool), 1, at(request)}) == 1;
    };
    const auto read = [&] {
        uint32_t value = UINT32_MAX;
        call("nvnTextureReadTexels", {active, 0, at(region), at(value)});
        return value;
    };
    const auto write = [&](uint32_t value) {
        call("nvnTextureWriteTexels", {active, 0, at(region), at(value)});
    };
    const uint64_t a = reinterpret_cast<uint64_t>(first.memory.get());
    const uint64_t b = reinterpret_cast<uint64_t>(second.memory.get());
    put(a, uint32_t{11});
    put(b, uint32_t{22});
    check(read() == UINT32_MAX, "virtual texels: an unmapped texture cannot be read");
    g_rebound.clear();
    g_leaving.clear();
    const size_t before_mapping = g_finished_tickets;
    check(map(at(first.object)) && read() == 11, "virtual texels: a texture created before residency sees its first mapping");
    check(g_rebound.size() == 1 && g_rebound.front().id == image &&
              g_rebound.front().desc.memory == first.memory.get(),
          "virtual texels: first residency republishes only the affected shared renderer image");
    g_rebound.clear();
    check(map(at(first.object)) && g_rebound.empty(), "virtual texels: an identical mapping preserves its image");
    check(g_leaving.empty() && g_finished_tickets == before_mapping,
          "virtual texels: first and unchanged mappings have no previous renderer reads to drain");
    g_refuse_texture_batch = true;
    const bool refused = !map(at(second.object));
    g_refuse_texture_batch = false;
    check(refused && read() == 11 && g_rebound.empty(),
          "virtual texels: a refused renderer batch restores the previous CPU mapping");
    check(g_leaving.empty() && g_finished_tickets == before_mapping,
          "virtual texels: a refused remap leaves previous renderer work in place");
    write(33);
    check(nx::nvn::ld<uint32_t>(a) == 33, "virtual texels: a CPU write reaches the mapped page");
    Opaque resident{};
    builder.flags = 8;  // Separate texture created with an already resident page.
    check(call("nvnTextureInitialize", {at(resident), at(builder)}) == 1, "virtual texels: create after mapping");
    active = at(resident);
    check(map(at(second.object)) && read() == 22, "virtual texels: remapped reads see the replacement page");
    check(g_rebound.size() == 2 && std::ranges::all_of(g_rebound, [&](const auto& updated) {
              return updated.desc.memory == second.memory.get();
          }), "virtual texels: remapping supplies the new pixels to each affected renderer image");
    check(g_leaving == std::vector<std::pair<uint64_t, uint64_t>>{{a, builder.stride}} &&
              g_finished_tickets == before_mapping + 1,
          "virtual texels: replacing a mapping drains the old backing once even when two images share it");
    write(44);
    check(nx::nvn::ld<uint32_t>(a) == 33 && nx::nvn::ld<uint32_t>(b) == 44,
          "virtual texels: remapped writes avoid the old backing");
    g_rebound.clear();
    g_leaving.clear();
    check(map(0) && read() == UINT32_MAX, "virtual texels: unmapping suppresses CPU reads");
    check(g_rebound.size() == 2 && std::ranges::all_of(g_rebound, [](const auto& updated) {
              return !updated.desc.memory && updated.desc.storage_size == 0;
          }), "virtual texels: unmapping withdraws old backing from the renderer");
    check(g_leaving == std::vector<std::pair<uint64_t, uint64_t>>{{b, builder.stride}} &&
              g_finished_tickets == before_mapping + 2,
          "virtual texels: unmapping drains old reads before the backing can be reused");
    write(55);
    check(nx::nvn::ld<uint32_t>(b) == 44, "virtual texels: unmapping suppresses CPU writes");
    check(map(at(second.object)), "virtual texels: restore a mapping");
    check(map(at(first.object), page), "virtual texels: use a different physical pool for the neighboring texture");
    g_rebound.clear();
    g_leaving.clear();
    const size_t finished = g_finished_tickets;
    second.make();
    check(read() == UINT32_MAX, "virtual texels: replacing the physical pool invalidates unrefreshed mappings");
    check(g_rebound.size() == 2 && std::ranges::all_of(g_rebound, [](const auto& update) {
              return update.desc.memory == nullptr && update.desc.storage_size == 0;
          }), "virtual texels: replacing a physical pool removes only its backing from the renderer");
    check(g_leaving == std::vector<std::pair<uint64_t, uint64_t>>{{b, page}} && g_finished_tickets == finished + 1,
          "virtual texels: retiring backing drains prefetch reads and queued renderer work");
    check(map(at(second.object)), "virtual texels: explicitly map the new physical pool");
    g_rebound.clear();
    call("nvnMemoryPoolFinalize", {at(second.object)});
    check(g_rebound.size() == 2 && read() == UINT32_MAX,
          "virtual texels: finalizing a physical pool also withdraws renderer backing");
    Opaque neighbor{};
    builder.offset = page + 128;
    check(call("nvnTextureInitialize", {at(neighbor), at(builder)}) == 1,
          "virtual texels: create a second texture on the still-mapped page");
    g_leaving.clear();
    const size_t before_virtual_retirement = g_finished_tickets;
    const size_t before_batches = g_retirement_batches;
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    check(g_leaving == std::vector<std::pair<uint64_t, uint64_t>>{{a, builder.stride}, {a + 128, builder.stride}} &&
              g_retirement_batches == before_batches + 1 &&
              g_finished_tickets == before_virtual_retirement + 1 && g_destroyed_at_finish == g_gone.size(),
          "virtual texels: retiring a virtual pool drains scattered backing ranges in one batch");
    call("nvnMemoryPoolFinalize", {at(first.object)});
}

void test_scattered_virtual_texture_remap() {
    constexpr uint64_t page = 4096;
    Pool backing(3 * page), replacement(page);
    Opaque virtual_pool{};
    PoolBuilder reservation{0, 3 * page, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)}) == 1, "virtual remap: reserve the pool");
    using Request = std::array<uint64_t, 5>;
    const auto map = [&](std::span<const Request> requests) {
        return call("nvnMemoryPoolMapVirtual", {at(virtual_pool), requests.size(), at(requests.front())}) == 1;
    };
    const Request original{at(backing.object), 0, 0, 3 * page, 0};
    check(map(std::span(&original, 1)), "virtual remap: establish backing");
    std::array<Opaque, 3> textures{};
    TextureBuilder builder;
    builder.pool = at(virtual_pool);
    builder.width = builder.height = 1;
    builder.stride = 32;
    for (size_t i = 0; i < textures.size(); ++i) {
        builder.offset = i * page;
        check(call("nvnTextureInitialize", {at(textures[i]), at(builder)}) == 1, "virtual remap: create a texture on each page");
    }
    const auto first = nx::nvn::render_texture(at(textures.front()));
    const auto last = nx::nvn::render_texture(at(textures.back()));
    g_rebound.clear();
    const Request padding{0, 0, 4, builder.stride - 4, 0};
    check(map(std::span(&padding, 1)) && g_rebound.size() == 1 && g_rebound.front().id == first &&
              g_rebound.front().desc.memory == backing.memory.get() && g_rebound.front().desc.storage_size == 4,
          "virtual remap: unmapping only trailing padding updates the full backing size");
    g_rebound.clear();
    const std::array updates{Request{at(replacement.object), 0, 2 * page, page, 0},
                             Request{at(backing.object), 4, 4, builder.stride - 4, 0}};
    check(map(updates) && g_rebound.size() == 2 &&
              std::ranges::any_of(g_rebound, [&](const auto& image) {
                  return image.id == first && image.desc.storage_size == builder.stride;
              }) && std::ranges::any_of(g_rebound, [&](const auto& image) {
                  return image.id == last && image.desc.memory == replacement.memory.get();
              }), "virtual remap: scattered changes update both affected textures and preserve the middle one");
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {at(backing.object)});
    call("nvnMemoryPoolFinalize", {at(replacement.object)});
}

void test_texture_pool_bounds() {
    Pool pool(1 << 16);
    TextureBuilder builder;
    builder.pool = at(pool.object);
    for (const uint32_t stride : {0u, 512u}) {
        builder.stride = stride;
        const uint64_t storage = call("nvnTextureBuilderGetStorageSize", {at(builder)});
        const uint64_t last_row_padding = stride ? stride - 64 * 4 : 0;
        const uint64_t used = storage - last_row_padding;
        builder.offset = pool.size - used;
        Opaque exact{}, too_short{}, past_end{};
        check(call("nvnTextureInitialize", {at(exact), at(builder)}) == 1,
              "textures: the last texels can end exactly at the pool boundary, without trailing row padding");
        const auto* initialized = nx::nvn::get<nx::nvn::Texture>(nx::nvn::object_id(at(exact)));
        check(initialized && initialized->backed_size == used,
              "textures: expose only the bytes the pool really backs");
        const size_t registered = g_made.size();
        ++builder.offset;
        check(call("nvnTextureInitialize", {at(too_short), at(builder)}) == 0 && g_made.size() == registered,
              "textures: reject storage that runs beyond a pool by one byte");
        builder.offset = pool.size;
        check(call("nvnTextureInitialize", {at(past_end), at(builder)}) == 0 && g_made.size() == registered,
              "textures: do not register an image pointing at the pool's end");
    }
    struct Mapping {
        uint64_t pool, physical, offset, size, storage_class;
    };
    std::array<Opaque, 2> address_spaces{};
    for (const bool adjacent : {false, true}) {
        Opaque& virtual_pool = address_spaces[adjacent];
        PoolBuilder reservation{0, pool.size, 0};
        check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reservation)}) == 1, "textures: reserve a virtual pool");
        builder.pool = at(virtual_pool);
        builder.offset = 0;
        builder.stride = 0;
        const uint64_t half = call("nvnTextureBuilderGetStorageSize", {at(builder)}) / 2;
        std::array<Mapping, 2> mappings{{{at(pool.object), 0, 0, half, 0},
                                        {at(pool.object), adjacent ? half : 2 * half, half, half, 0}}};
        check(call("nvnMemoryPoolMapVirtual", {at(virtual_pool), mappings.size(), at(mappings)}) == 1,
              "textures: map the virtual pool in two parts");
        Opaque texture{};
        check(call("nvnTextureInitialize", {at(texture), at(builder)}) == 1,
              "textures: a virtual texture can be registered without linear host backing");
        const auto* initialized = nx::nvn::get<nx::nvn::Texture>(nx::nvn::object_id(at(texture)));
        const uint64_t expected = adjacent ? reinterpret_cast<uint64_t>(pool.memory.get()) : 0;
        check(initialized && initialized->memory == expected,
              "textures: only consecutive host mappings can supply a CPU pointer");
        call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    }
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

struct Recorder {
    Opaque object{};
    explicit Recorder(uint64_t memory) {
        call("nvnCommandBufferInitialize", {at(object), 0});
        call("nvnCommandBufferAddCommandMemory", {at(object), 0, memory, 1 << 24});
        call("nvnCommandBufferAddControlMemory", {at(object), 0, 1 << 20});
        begin();
    }
    ~Recorder() { call("nvnCommandBufferFinalize", {at(object)}); }
    void begin() { call("nvnCommandBufferBeginRecording", {at(object)}); }
    void draw(uint32_t first) { call("nvnCommandBufferDrawArrays", {at(object), 4, first, 3}); }
    void calls(uint64_t handle) { call("nvnCommandBufferCallCommands", {at(object), 1, at(handle)}); }
    uint64_t end() { return call("nvnCommandBufferEndRecording", {at(object)}); }
};
// The draws' first vertices, in the order submitted.
std::vector<uint32_t> submitted(uint64_t handle) {
    g_drawn.clear();
    call("nvnQueueSubmitCommands", {0, 1, at(handle)});
    std::vector<uint32_t> order;
    for (const auto& c : g_drawn)
        if (const auto* d = nx::render::command_if<nx::render::Draw>(&c)) order.push_back(d->first);
    return order;
}

void test_bounded_virtual_draw_ranges() {
    namespace render = nx::render;
    Pool backing(256);
    Opaque virtual_pool{};
    PoolBuilder reserve{0, backing.size, 0x200};
    check(call("nvnMemoryPoolInitialize", {at(virtual_pool), at(reserve)}) == 1, "draw ranges: reserve a virtual pool");
    using Request = std::array<uint64_t, 5>;
    const std::array map{Request{at(backing.object), 0, 0, 32, 0},
                         Request{at(backing.object), 32, 32, 32, 0},
                         Request{at(backing.object), 96, 64, 32, 0}};
    check(call("nvnMemoryPoolMapVirtual", {at(virtual_pool), map.size(), at(map)}) == 1, "draw ranges: map contiguous bytes and a break");
    const uint64_t gpu = call("nvnMemoryPoolGetBufferAddress", {at(virtual_pool)});
    {
        Recorder commands(backing.gpu());
        const uint64_t cmd = at(commands.object);
        call("nvnCommandBufferBindUniformBuffer", {cmd, 0, 0, gpu, 40});
        call("nvnCommandBufferBindStorageBuffer", {cmd, 0, 0, gpu, 80});
        call("nvnCommandBufferBindVertexBuffer", {cmd, 0, gpu, 16});
        call("nvnCommandBufferDrawElements", {cmd, 4, 0, 64, gpu});
        call("nvnCommandBufferDrawElements", {cmd, 4, 0, 65, gpu});
        call("nvnCommandBufferDrawElementsIndirect", {cmd, 4, 0, gpu, backing.gpu()});
        submitted(commands.end());
        uint64_t uniform = 0, storage = 0, vertex = 0, indirect = 0;
        std::vector<uint32_t> indices;
        for (const auto& command : g_drawn) {
            if (const auto* v = render::command_if<render::BindUniformBuffer>(&command)) uniform = v->size;
            if (const auto* v = render::command_if<render::BindStorageBuffer>(&command)) storage = v->size;
            if (const auto* v = render::command_if<render::BindVertexBuffer>(&command)) vertex = v->size;
            if (const auto* v = render::command_if<render::DrawIndexed>(&command)) indices.push_back(v->size);
            if (const auto* v = render::command_if<render::DrawIndexedIndirect>(&command)) indirect = v->size;
        }
        check(uniform == 40 && storage == 64 && vertex == 16,
              "draw ranges: bindings stop at the requested size or the first break in backing");
        check(indices == std::vector<uint32_t>{64} && indirect == 64,
              "draw ranges: reject indices across the break and keep the whole range for indirect draws");
    }
    call("nvnMemoryPoolFinalize", {at(virtual_pool)});
    call("nvnMemoryPoolFinalize", {at(backing.object)});
}

void test_lists() {
    // Lists called in place, one of them with a call of its own.
    Recorder inner(0x1000000), middle(0x3000000), outer(0x5000000);
    inner.draw(1), inner.draw(2);
    const uint64_t in = inner.end();
    middle.draw(10), middle.calls(in), middle.draw(11);
    const uint64_t mid = middle.end();
    outer.calls(mid), outer.draw(20), outer.calls(in);
    const uint64_t out = outer.end();
    const std::vector<uint32_t> expected{10, 1, 2, 11, 20, 1, 2};
    check(submitted(out) == expected, "lists: called ones run in their places");
    // Recorded over, a list lives on where it was called, as the commands copied in would.
    call("nvnCommandBufferAddCommandMemory", {at(inner.object), 0, 0x1000000, 1 << 24});
    inner.begin(), inner.draw(99);
    const uint64_t in2 = inner.end();
    check(submitted(out) == expected && submitted(in2) == std::vector<uint32_t>{99} && submitted(in).empty(),
          "lists: recorded over, still there where they were called");

    // Far longer than the room made for it, with calls between: every command once and in order, twice (the second
    // recording has the room).
    Recorder longer(0x7000000);
    for (int round = 0; round < 2; ++round) {
        if (round) longer.begin();
        std::vector<uint32_t> want;
        for (uint32_t k = 0; k < 20000; ++k) {
            longer.draw(1000 + k), want.push_back(1000 + k);
            if (k % 777 == 5) longer.calls(in2), want.push_back(99);
        }
        check(submitted(longer.end()) == want, "lists: a long one keeps every command, in order");
    }

    // The command memory used grows with what is recorded; a list with nothing recorded is the empty one.
    Recorder empty(0xB000000);
    const auto used = [&] { return call("nvnCommandBufferGetCommandMemoryUsed", {at(empty.object)}); };
    const uint64_t nothing = used(), none = empty.end();
    empty.begin(), empty.calls(in2);
    check(used() > nothing && submitted(none).empty() && submitted(empty.end()) == std::vector<uint32_t>{99},
          "lists: one that only calls another isn't empty");
}

void test_counters() {
    Pool pool(0x1000);
    std::array<uint64_t, 2> value{7, 7};
    const auto read = [&] { std::memcpy(value.data(), pool.memory.get() + 0x100, sizeof value); };
    std::memset(pool.memory.get(), 7, 0x1000);
    Recorder alone(0xD000000);
    call("nvnCommandBufferReportCounter", {at(alone.object), 0, pool.gpu() + 0x100});
    const uint64_t handle = alone.end();
    submitted(handle);
    read();
    check(value[0] == 0 && value[1] == 32000, "counters: a list of a report alone writes it");
    // Called from another list, the report is that list's.
    std::memset(pool.memory.get(), 7, 0x1000);
    Recorder caller(0xF000000);
    caller.draw(1), caller.calls(handle);
    check(submitted(caller.end()).size() == 1, "counters: a called list of a report alone draws nothing");
    read();
    check(value[1] == 32000, "counters: a called list's report is written");
    call("nvnMemoryPoolFinalize", {at(pool.object)});
}

void test_vertex_layouts() {
    Recorder r(0x11000000);
    std::array<uint32_t, 3> attribs{0x1100, 0x2201, 0x3302};
    std::array<uint32_t, 4> streams{32, 0, 16, 1};
    const auto bind = [&] {
        call("nvnCommandBufferBindVertexAttribState", {at(r.object), 3, at(attribs)});
        call("nvnCommandBufferBindVertexStreamState", {at(r.object), 2, at(streams)});
    };
    bind();
    const uint64_t asked = g_asked;
    bind();
    check(g_asked == asked, "vertex layouts: the driver isn't asked again about the same states");
    attribs[1] = 0x4401;
    bind();
    call("nvnCommandBufferBindVertexAttribState", {at(r.object), 1, at(attribs)});
    call("nvnCommandBufferBindVertexAttribState", {at(r.object), 0, 0});  // none at all
    submitted(r.end());
    std::vector<const nx::render::SetVertexAttribs*> a;
    std::vector<const nx::render::SetVertexStreams*> s;
    for (const auto& c : g_drawn) {
        if (const auto* x = nx::render::command_if<nx::render::SetVertexAttribs>(&c)) a.push_back(x);
        if (const auto* x = nx::render::command_if<nx::render::SetVertexStreams>(&c)) s.push_back(x);
    }
    const bool four = a.size() == 4 && s.size() == 1 && a[3]->attribs.empty();  // (the same again isn't recorded)
    check(four && a[0]->attribs.size() == 3 && a[0]->attribs[1].nvn_format == 0x22 &&
              a[0]->attribs[1].stream == 1 && a[1]->attribs[1].nvn_format == 0x44 && a[2]->attribs.size() == 1,
          "vertex layouts: each bind has its own attributes");
    check(four && s[0]->streams.size() == 2 && s[0]->streams[1].stride == 16 &&
              s[0]->streams[1].divisor == 1, "vertex layouts: and its streams");
}

// State set again to what it is already is left out of a recording: at every draw the state must still be what it would
// be with every command there. At random: few values (so that much is set again), other lists called in between (they
// may set anything), recordings far longer than their room, one command buffer used over and over.
void test_state_left_out() {
    namespace render = nx::render;
    uint32_t seed = 20261225;
    const auto next = [&](uint32_t below) {
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        return seed % below;
    };
    struct State {
        render::SetViewport viewport;
        render::SetPolygon polygon;
        render::BindProgram program;
        std::array<render::SetBlend, 8> blends{};
        std::array<render::BindTexture, 3 * 40> textures{};
        std::array<render::BindUniformBuffer, 3 * 20> uniforms{};
        std::vector<uint32_t> attribs;
        bool operator==(const State&) const = default;
        void apply(const render::Command& c) {
            if (const auto* v = render::command_if<render::SetViewport>(&c)) viewport = *v;
            if (const auto* v = render::command_if<render::SetPolygon>(&c)) polygon = *v;
            if (const auto* v = render::command_if<render::BindProgram>(&c)) program = *v;
            if (const auto* v = render::command_if<render::SetBlend>(&c)) blends[v->target] = *v;
            if (const auto* v = render::command_if<render::BindTexture>(&c)) textures[size_t(v->stage) * 40 + v->index] = *v;
            if (const auto* v = render::command_if<render::BindUniformBuffer>(&c)) uniforms[size_t(v->stage) * 20 + v->index] = *v;
            if (const auto* v = render::command_if<render::SetVertexAttribs>(&c)) {
                attribs.clear();
                for (const auto& a : v->attribs) attribs.push_back(a.nvn_format);
            }
        }
    };
    const auto buffer = std::make_unique<nx::nvn::CommandBuffer>();
    std::vector<std::shared_ptr<const render::CommandList>> made, plain;  // the same lists, filtered and not
    size_t written = 0, kept = 0;
    bool same = true;
    for (int round = 0; round < 400; ++round) {
        buffer->recording = {};
        buffer->forget_state();
        auto all = std::make_shared<render::CommandList>();
        const auto add = [&](auto command) {
            all->commands.emplace_back(command);
            buffer->add(command);
        };
        for (uint32_t n = next(4) ? next(200) : next(3000); n; --n) {
            const auto stage = render::Stage(next(3));
            switch (next(10)) {
                case 0: add(render::SetViewport{0, 0, float(next(3)), 1}); break;
                case 1: add(render::SetPolygon{.cull = next(3)}); break;
                case 2: add(render::BindProgram{next(4)}); break;
                case 3: add(render::SetBlend{.target = next(8), .src_rgb = 1 + next(2)}); break;
                case 4: add(render::BindTexture{stage, next(40), next(3)}); break;
                case 5: add(render::BindUniformBuffer{stage, next(20), nullptr, next(3)}); break;
                case 6: {
                    const render::SetVertexAttribs layout{{{.nvn_format = 0x22 + next(2)}}};
                    all->commands.emplace_back(all->keep(layout));
                    buffer->add(layout);
                    break;
                }
                case 7:
                    if (!made.empty() && !next(6)) {
                        const size_t k = next(uint32_t(made.size()));
                        buffer->recording.call(made[k]), all->call(plain[k]);
                        buffer->forget_state();
                    }
                    break;
                default: add(render::Draw{.first = n}); break;
            }
        }
        auto list = std::make_shared<render::CommandList>(std::move(buffer->recording));
        const auto draws = [&](const render::CommandList& l, size_t& count) {
            std::vector<std::span<const render::Command>> parts;
            render::append_stretches(l, parts);
            std::vector<std::pair<uint32_t, State>> out;
            State state;
            for (const auto& part : parts)
                for (const auto& c : part) {
                    ++count;
                    state.apply(c);
                    if (const auto* d = render::command_if<render::Draw>(&c)) out.emplace_back(d->first, state);
                }
            return out;
        };
        same = same && draws(*list, kept) == draws(*all, written);
        if (made.size() < 8) made.push_back(list), plain.push_back(all);
    }
    check(same, "state left out: at every draw the same state as with every command");
    check(kept < written * 9 / 10, "state left out: some of it is");
}

}  // namespace

int main() {
    test_virtual_pool_recycled_backing();
    test_virtual_mapping_coalescing();
    test_virtual_pool_mapping_allocation_failure();
    test_virtual_mapping_page_model();
    test_state_left_out();
    test_addresses();
    test_address_range();
    test_buffers();
    test_buffer_slot_lifetime();
    test_buffer_backing_lifetime();
    test_buffer_pool_storage();
    test_samplers();
    test_textures();
    test_texture_storage_bounds();
    test_texture_pool_replacement();
    test_texture_pool_flush();
    test_indexed_texture_pool_flush();
    test_inline_texture_flush();
    test_texture_layout_identity();
    test_texture_copy_view_layers();
    test_texture_copy_compressed_edges();
    test_texture_copy_overlapping_memory();
    test_texture_copy_tracks_virtual_backing();
    test_scattered_virtual_texture_remap();
    test_texture_pool_bounds();
    test_bounded_virtual_draw_ranges();
    test_lists();
    test_counters();
    test_vertex_layouts();
    if (!g_failed) std::puts("nvn_test: passed");
    return g_failed ? 1 : 0;
}
