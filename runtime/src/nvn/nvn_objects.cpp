// NVN objects, CPU side: memory pools and their GPU addresses, buffers, textures, texture and sampler pools. Builder
// fields are read back through the SDK driver's getters. Textures are announced to the renderer (nx::render), which
// keeps their GPU copies.
#include <algorithm>
#include <atomic>
#include <span>

#include <nx/render/render.hpp>

#include "objects.hpp"

namespace nx::nvn {

std::shared_mutex& objects_lock() {
    static std::shared_mutex lock;
    return lock;
}

std::map<uint64_t, std::unique_ptr<Object>>& objects() {
    static std::map<uint64_t, std::unique_ptr<Object>> map;
    return map;
}

void destroy(uint64_t guest) {
    std::unique_ptr<Object> gone;  // destroyed outside the lock
    std::unique_lock lk(objects_lock());
    if (const auto it = objects().find(guest); it != objects().end()) {
        gone = std::move(it->second);
        objects().erase(it);
    }
}

// ---- GPU virtual addresses --------------------------------------------------------------------------------------

namespace {

std::mutex g_gpu_lock;
std::map<uint64_t, MemoryPool*> g_pools_by_gpu;  // GPU start -> pool
uint64_t g_gpu_next = 0x100000000ull;            // NVN GPU addresses are 40-bit; 0 and low values stay invalid

uint64_t gpu_alloc(uint64_t size) {
    std::lock_guard lk(g_gpu_lock);
    const uint64_t a = g_gpu_next;
    g_gpu_next = (a + size + 0x1FFFF) & ~0xFFFFull;  // 64 KiB aligned, a guard gap between pools
    return a;
}

}  // namespace

MemoryPool* pool_at_gpu(uint64_t gpu, uint64_t* offset) {
    std::lock_guard lk(g_gpu_lock);
    auto it = g_pools_by_gpu.upper_bound(gpu);
    if (it == g_pools_by_gpu.begin()) return nullptr;
    MemoryPool* p = (--it)->second;
    if (gpu - p->gpu >= p->size) return nullptr;
    if (offset) *offset = gpu - p->gpu;
    return p;
}

uint64_t pool_host(uint64_t pool, uint64_t offset) {
    std::shared_lock lk(objects_lock());
    const auto find = [](uint64_t guest) -> MemoryPool* {
        const auto it = objects().find(guest);
        return it == objects().end() ? nullptr : dynamic_cast<MemoryPool*>(it->second.get());
    };
    const MemoryPool* p = find(pool);
    if (!p) return 0;
    if (p->memory) return p->memory + offset;
    auto it = p->mappings.upper_bound(offset);
    if (it == p->mappings.begin()) return 0;
    --it;
    if (offset - it->first >= it->second.size) return 0;
    const MemoryPool* physical = find(it->second.physical);
    return physical && physical->memory ? physical->memory + it->second.physical_offset + (offset - it->first) : 0;
}

namespace {

// ---- memory pools -----------------------------------------------------------------------------------------------

void MemoryPoolInitialize(CPU& c) {  // NVNboolean (NVNmemoryPool*, const NVNmemoryPoolBuilder*)
    const uint64_t guest = c.x[0], builder = c.x[1];
    auto& p = make<MemoryPool>(guest);
    p.memory = driver(c, "nvnMemoryPoolBuilderGetMemory", {builder});
    p.size = driver(c, "nvnMemoryPoolBuilderGetSize", {builder});
    p.flags = uint32_t(driver(c, "nvnMemoryPoolBuilderGetFlags", {builder}));
    p.gpu = gpu_alloc(p.size);
    {
        std::lock_guard lk(g_gpu_lock);
        g_pools_by_gpu[p.gpu] = &p;
    }
    if (g_trace)
        log("nvn: pool %llx: memory %llx size %llx flags %x gpu %llx", static_cast<unsigned long long>(guest),
            static_cast<unsigned long long>(p.memory), static_cast<unsigned long long>(p.size), p.flags,
            static_cast<unsigned long long>(p.gpu));
    c.x[0] = 1;
}

void MemoryPoolFinalize(CPU& c) {
    if (auto* p = get<MemoryPool>(c.x[0])) {
        std::lock_guard lk(g_gpu_lock);
        g_pools_by_gpu.erase(p->gpu);
    }
    destroy(c.x[0]);
}

void MemoryPoolMap(CPU& c) {  // void* (const NVNmemoryPool*)
    const auto* p = get<MemoryPool>(c.x[0]);
    c.x[0] = p ? p->memory : 0;
}

void MemoryPoolGetBufferAddress(CPU& c) {  // NVNbufferAddress (const NVNmemoryPool*)
    const auto* p = get<MemoryPool>(c.x[0]);
    c.x[0] = p ? p->gpu : 0;
}

void MemoryPoolGetSize(CPU& c) {
    const auto* p = get<MemoryPool>(c.x[0]);
    c.x[0] = p ? p->size : 0;
}

void MemoryPoolGetFlags(CPU& c) {
    const auto* p = get<MemoryPool>(c.x[0]);
    c.x[0] = p ? p->flags : 0;
}

// NVNboolean (NVNmemoryPool* virtualPool, int count, const NVNmappingRequest* requests). A request (0x28 bytes):
// {NVNmemoryPool* physicalPool; s64 physicalOffset; s64 virtualOffset; u64 size; NVNstorageClass storageClass}; a
// null physical pool unmaps.
void MemoryPoolMapVirtual(CPU& c) {
    auto* v = get<MemoryPool>(c.x[0]);
    if (v) {
        std::unique_lock lk(objects_lock());
        for (uint32_t k = 0; k < uint32_t(c.x[1]); k++) {
            const uint64_t r = c.x[2] + 0x28ull * k;
            const uint64_t physical = ld<uint64_t>(r), voff = ld<uint64_t>(r + 16);
            if (physical)
                v->mappings[voff] = {physical, ld<uint64_t>(r + 8), ld<uint64_t>(r + 24)};
            else
                v->mappings.erase(voff);
        }
    }
    c.x[0] = 1;
}

// Guest memory is host memory: buffers need nothing on a flush. A flush over a texture means the CPU wrote its
// texels (a glyph cache does): the renderer uploads it again.
void MemoryPoolFlushMappedRange(CPU& c) {  // (NVNmemoryPool*, ptrdiff_t offset, size_t size)
    const uint64_t pool = c.x[0], off = c.x[1], size = c.x[2];
    std::vector<uint64_t> written;
    {
        std::shared_lock lk(objects_lock());
        for (const auto& [guest, object] : objects())
            if (const auto* t = dynamic_cast<const Texture*>(object.get()))
                if (t->pool == pool && t->offset < off + size && off < t->offset + t->layout.size)
                    written.push_back(guest);
    }
    for (uint64_t guest : written) render::texture_written(guest);
}

void MemoryPoolInvalidateMappedRange(CPU&) { render::finish(); }  // the CPU reads what the GPU wrote

// ---- buffers ----------------------------------------------------------------------------------------------------

struct Buffer : Object {
    uint64_t pool = 0, offset = 0, size = 0;
    uint64_t memory = 0, gpu = 0;
};

void BufferInitialize(CPU& c) {  // NVNboolean (NVNbuffer*, const NVNbufferBuilder*)
    const uint64_t guest = c.x[0], builder = c.x[1];
    Buffer b;
    b.pool = driver(c, "nvnBufferBuilderGetMemoryPool", {builder});
    b.offset = driver(c, "nvnBufferBuilderGetMemoryOffset", {builder});
    b.size = driver(c, "nvnBufferBuilderGetSize", {builder});
    b.memory = pool_host(b.pool, b.offset);
    if (const auto* p = get<MemoryPool>(b.pool)) b.gpu = p->gpu + b.offset;
    make<Buffer>(guest) = b;
    c.x[0] = 1;
}

void BufferFinalize(CPU& c) { destroy(c.x[0]); }

template <uint64_t Buffer::* Field>
void buffer_get(CPU& c) {
    const auto* b = get<Buffer>(c.x[0]);
    c.x[0] = b ? b->*Field : 0;
}

void BufferFlushMappedRange(CPU&) {}
void BufferInvalidateMappedRange(CPU&) { render::finish(); }

// ---- textures ---------------------------------------------------------------------------------------------------

render::Dim dim_of(uint32_t target) {
    using enum render::Dim;
    switch (target) {  // NVNtextureTarget
    case 0: return D1;
    case 2: return D3;
    case 3: return D1Array;
    case 4: return D2Array;
    case 5: return D2Multisample;
    case 6: return D2MultisampleArray;
    case 7: return Rectangle;
    case 8: return Cube;
    case 9: return CubeArray;
    case 10: return Buffer;
    default: return D2;
    }
}

constexpr uint32_t kTextureFlagDisplay = 0x1, kTextureFlagCompressible = 0x8;

void announce(uint64_t guest, const Texture& t, bool window) {
    render::TextureDesc d;
    d.nvn_format = t.layout.format;
    d.dim = dim_of(t.layout.target);
    d.width = t.layout.width, d.height = t.layout.height, d.depth = t.layout.depth;
    d.levels = t.layout.levels, d.samples = t.layout.samples;
    d.memory = reinterpret_cast<const uint8_t*>(t.memory);
    d.storage_size = t.layout.size;
    d.stride = t.layout.stride;
    d.block_height_log2 = t.layout.block_height_log2;
    d.render_target = (t.flags & (kTextureFlagDisplay | kTextureFlagCompressible)) != 0;
    d.window = window;
    render::create_texture(guest, d);
}

void TextureInitialize(CPU& c) {  // NVNboolean (NVNtexture*, const NVNtextureBuilder*)
    const uint64_t guest = c.x[0], builder = c.x[1];
    Texture t;
    t.layout = texture_layout(c, builder);
    t.flags = uint32_t(driver(c, "nvnTextureBuilderGetFlags", {builder}));
    t.pool = driver(c, "nvnTextureBuilderGetMemoryPool", {builder});
    t.offset = driver(c, "nvnTextureBuilderGetMemoryOffset", {builder});
    t.memory = pool_host(t.pool, t.offset);
    if (const auto* p = get<MemoryPool>(t.pool)) t.gpu = p->gpu + t.offset;
    if (g_trace)
        log("nvn: texture %llx: target %u format %#x %ux%ux%u levels %u flags %x memory %llx size %llx",
            static_cast<unsigned long long>(guest), t.layout.target, t.layout.format, t.layout.width,
            t.layout.height, t.layout.depth, t.layout.levels, t.flags, static_cast<unsigned long long>(t.memory),
            static_cast<unsigned long long>(t.layout.size));
    make<Texture>(guest) = t;
    announce(guest, t, false);
    c.x[0] = 1;
}

void TextureFinalize(CPU& c) {
    render::destroy_texture(c.x[0]);
    destroy(c.x[0]);
}

// (const NVNtexture*, const NVNtextureView*, const NVNcopyRegion*, const void* data[, rowStride, imageStride]):
// the driver tiles the texels into the texture's memory. Not done yet: the texture is only marked written.
void TextureWriteTexels(CPU& c) { render::texture_written(c.x[0]); }
void TextureFlushTexels(CPU&) {}

template <auto Field>
void texture_get(CPU& c) {
    const auto* t = get<Texture>(c.x[0]);
    c.x[0] = t ? uint64_t(Field(*t)) : 0;
}

// NVNboolean (const NVNtexture*, const NVNtexture*)
void TextureCompare(CPU& c) {
    const auto* a = get<Texture>(c.x[0]);
    const auto* b = get<Texture>(c.x[1]);
    c.x[0] = a && b ? a->memory == b->memory && a->layout.format == b->layout.format &&
                          a->layout.target == b->layout.target && a->layout.width == b->layout.width &&
                          a->layout.height == b->layout.height && a->layout.depth == b->layout.depth &&
                          a->layout.levels == b->layout.levels
                    : a == b;
}

// ---- texture and sampler pools ----------------------------------------------------------------------------------

struct DescriptorPool : Object {
    uint64_t pool = 0, offset = 0;
    uint32_t count = 0;
    std::map<uint32_t, uint64_t> textures;  // texture pools: id -> NVNtexture*
};

// NVNboolean nvn{Texture,Sampler}PoolInitialize(pool, const NVNmemoryPool*, ptrdiff_t offset, int numDescriptors)
void DescriptorPoolInitialize(CPU& c) {
    auto& d = make<DescriptorPool>(c.x[0]);
    d.pool = c.x[1], d.offset = c.x[2], d.count = uint32_t(c.x[3]);
    c.x[0] = 1;
}

void DescriptorPoolFinalize(CPU& c) { destroy(c.x[0]); }

// nvnTexturePoolRegisterTexture / RegisterImage(pool, int id, const NVNtexture*, const NVNtextureView*)
void TexturePoolRegister(CPU& c) {
    if (auto* d = get<DescriptorPool>(c.x[0])) {
        std::unique_lock lk(objects_lock());
        d->textures[uint32_t(c.x[1])] = c.x[2];
    }
}

void SamplerPoolRegister(CPU&) {}  // samplers come with draws

void DescriptorPoolGetMemoryPool(CPU& c) {
    const auto* d = get<DescriptorPool>(c.x[0]);
    c.x[0] = d ? d->pool : 0;
}
void DescriptorPoolGetMemoryOffset(CPU& c) {
    const auto* d = get<DescriptorPool>(c.x[0]);
    c.x[0] = d ? d->offset : 0;
}
void DescriptorPoolGetSize(CPU& c) {
    const auto* d = get<DescriptorPool>(c.x[0]);
    c.x[0] = d ? d->count : 0;
}

// nvnDeviceGetTextureHandle(device, int textureID, int samplerID): Maxwell's bindless handle, the texture id in the
// low 20 bits and the sampler id above. Texel fetches and images: the texture id alone.
void DeviceGetTextureHandle(CPU& c) { c.x[0] = (c.x[1] & 0xFFFFF) | ((c.x[2] & 0xFFF) << 20); }
void DeviceGetTexelFetchHandle(CPU& c) { c.x[0] = c.x[1] & 0xFFFFF; }

void SamplerInitialize(CPU& c) { c.x[0] = 1; }  // NVNboolean (NVNsampler*, const NVNsamplerBuilder*)
void SamplerFinalize(CPU&) {}

}  // namespace

void window_textures(std::span<const uint64_t> textures) {
    for (uint64_t guest : textures)
        if (const auto* t = get<Texture>(guest)) announce(guest, *t, true);
}

NX_HLE("nvnMemoryPoolInitialize", MemoryPoolInitialize);
NX_HLE("nvnMemoryPoolFinalize", MemoryPoolFinalize);
NX_HLE("nvnMemoryPoolMap", MemoryPoolMap);
NX_HLE("nvnMemoryPoolMapVirtual", MemoryPoolMapVirtual);
NX_HLE("nvnMemoryPoolGetBufferAddress", MemoryPoolGetBufferAddress);
NX_HLE("nvnMemoryPoolGetSize", MemoryPoolGetSize);
NX_HLE("nvnMemoryPoolGetFlags", MemoryPoolGetFlags);
NX_HLE("nvnMemoryPoolFlushMappedRange", MemoryPoolFlushMappedRange);
NX_HLE("nvnMemoryPoolInvalidateMappedRange", MemoryPoolInvalidateMappedRange);
NX_HLE("nvnBufferInitialize", BufferInitialize);
NX_HLE("nvnBufferFinalize", BufferFinalize);
NX_HLE("nvnBufferMap", buffer_get<&Buffer::memory>);
NX_HLE("nvnBufferGetAddress", buffer_get<&Buffer::gpu>);
NX_HLE("nvnBufferGetSize", buffer_get<&Buffer::size>);
NX_HLE("nvnBufferGetMemoryPool", buffer_get<&Buffer::pool>);
NX_HLE("nvnBufferGetMemoryOffset", buffer_get<&Buffer::offset>);
NX_HLE("nvnBufferFlushMappedRange", BufferFlushMappedRange);
NX_HLE("nvnBufferInvalidateMappedRange", BufferInvalidateMappedRange);
NX_HLE("nvnTextureInitialize", TextureInitialize);
NX_HLE("nvnTextureFinalize", TextureFinalize);
NX_HLE("nvnTextureWriteTexels", TextureWriteTexels);
NX_HLE("nvnTextureWriteTexelsStrided", TextureWriteTexels);
NX_HLE("nvnTextureFlushTexels", TextureFlushTexels);
NX_HLE("nvnTextureCompare", TextureCompare);
NX_HLE("nvnTextureGetWidth", texture_get<[](const Texture& t) { return t.layout.width; }>);
NX_HLE("nvnTextureGetHeight", texture_get<[](const Texture& t) { return t.layout.height; }>);
NX_HLE("nvnTextureGetDepth", texture_get<[](const Texture& t) { return t.layout.depth; }>);
NX_HLE("nvnTextureGetFormat", texture_get<[](const Texture& t) { return t.layout.format; }>);
NX_HLE("nvnTextureGetTarget", texture_get<[](const Texture& t) { return t.layout.target; }>);
NX_HLE("nvnTextureGetLevels", texture_get<[](const Texture& t) { return t.layout.levels; }>);
NX_HLE("nvnTextureGetSamples", texture_get<[](const Texture& t) { return t.layout.samples; }>);
NX_HLE("nvnTextureGetStride", texture_get<[](const Texture& t) { return t.layout.stride; }>);
NX_HLE("nvnTextureGetStorageSize", texture_get<[](const Texture& t) { return t.layout.size; }>);
NX_HLE("nvnTextureGetFlags", texture_get<[](const Texture& t) { return t.flags; }>);
NX_HLE("nvnTextureGetMemoryPool", texture_get<[](const Texture& t) { return t.pool; }>);
NX_HLE("nvnTextureGetMemoryOffset", texture_get<[](const Texture& t) { return t.offset; }>);
NX_HLE("nvnTextureGetTextureAddress", texture_get<[](const Texture& t) { return t.gpu; }>);
NX_HLE("nvnSamplerPoolInitialize", DescriptorPoolInitialize);
NX_HLE("nvnTexturePoolInitialize", DescriptorPoolInitialize);
NX_HLE("nvnSamplerPoolFinalize", DescriptorPoolFinalize);
NX_HLE("nvnTexturePoolFinalize", DescriptorPoolFinalize);
NX_HLE("nvnTexturePoolRegisterTexture", TexturePoolRegister);
NX_HLE("nvnTexturePoolRegisterImage", TexturePoolRegister);
NX_HLE("nvnSamplerPoolRegisterSampler", SamplerPoolRegister);
NX_HLE("nvnSamplerPoolRegisterSamplerBuilder", SamplerPoolRegister);
NX_HLE("nvnSamplerPoolGetMemoryPool", DescriptorPoolGetMemoryPool);
NX_HLE("nvnTexturePoolGetMemoryPool", DescriptorPoolGetMemoryPool);
NX_HLE("nvnSamplerPoolGetMemoryOffset", DescriptorPoolGetMemoryOffset);
NX_HLE("nvnTexturePoolGetMemoryOffset", DescriptorPoolGetMemoryOffset);
NX_HLE("nvnSamplerPoolGetSize", DescriptorPoolGetSize);
NX_HLE("nvnTexturePoolGetSize", DescriptorPoolGetSize);
NX_HLE("nvnSamplerInitialize", SamplerInitialize);
NX_HLE("nvnSamplerFinalize", SamplerFinalize);
NX_HLE("nvnDeviceGetTextureHandle", DeviceGetTextureHandle);
NX_HLE("nvnDeviceGetTexelFetchHandle", DeviceGetTexelFetchHandle);
NX_HLE("nvnDeviceGetImageHandle", DeviceGetTexelFetchHandle);

}  // namespace nx::nvn
