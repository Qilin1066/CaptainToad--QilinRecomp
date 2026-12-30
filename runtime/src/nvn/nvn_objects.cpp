// NVN objects, CPU side: memory pools and their GPU addresses, buffers, textures, samplers, texture and sampler
// pools. Builder fields are read back through the SDK driver's getters. Textures, pool entries and samplers are
// announced to the renderer (nx::render), which keeps their GPU copies.
#include <algorithm>
#include <atomic>
#include <deque>
#include <vector>
#include <iterator>
#include <map>
#include <array>
#include <bit>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <unordered_map>

#include <nx/render/render.hpp>
#if TOAD_GPU
#include <nx/gpu/texture.hpp>
#endif

#include "gpu_addresses.hpp"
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

namespace {
struct PoolTextures {
    static constexpr size_t kIndexAt = 64;
    static constexpr unsigned kScansBeforeIndex = 16;
    std::vector<PoolTexture> entries;
    mutable std::atomic<unsigned> unindexed_flushes{0};
    bool indexed = true;
};

std::unordered_map<uint64_t, PoolTextures>& textures_by_pool() {
    static std::unordered_map<uint64_t, PoolTextures> map;
    return map;
}

PoolTextures* pool_texture_list(uint64_t pool) {
    const auto it = textures_by_pool().find(pool);
    return it == textures_by_pool().end() ? nullptr : &it->second;
}

void index_pool_textures(PoolTextures& list) {
    std::ranges::sort(list.entries, {}, &PoolTexture::offset);
    uint64_t last = 0;
    for (auto& entry : list.entries) {
        last = std::max(last, render::MemoryRange::from_size(entry.offset, entry.size).last);
        entry.last_in_prefix = last;
    }
    list.indexed = true;
}

void invalidate_pool_texture_index(PoolTextures& list) {
    if (!list.indexed) return;
    list.unindexed_flushes.store(0, std::memory_order_relaxed);
    list.indexed = false;
}
// (Physical pool lifetime, virtual-pool texture id). Keep unbacked textures at lifetime zero so remapping can
// move their existing nodes without allocating after publishing the renderer updates. Access under objects_lock.
std::set<std::pair<uint64_t, uint64_t>> virtual_textures_by_backing;
}  // namespace

const std::vector<PoolTexture>* pool_textures(uint64_t pool) {
    const auto* list = pool_texture_list(pool);
    return list ? &list->entries : nullptr;
}

void objects_replaced(uint64_t guest, const Object* old, const Object* now) {
    if (const auto* t = as<Texture>(old)) {
        if (t->virtual_pool) virtual_textures_by_backing.erase({t->backing_lifetime, guest});
        const auto it = textures_by_pool().find(t->pool);
        if (it != textures_by_pool().end()) {
            std::erase_if(it->second.entries, [&](const PoolTexture& p) { return p.guest == guest; });
            if (it->second.entries.empty()) textures_by_pool().erase(it);
            else invalidate_pool_texture_index(it->second);
        }
    }
    if (const auto* t = as<Texture>(now)) {
        auto& list = textures_by_pool()[t->pool];
        PoolTexture entry{guest, t->render, t->offset, t->layout.used_size, t->layout.size};
        const bool ordered = list.indexed && (list.entries.empty() || list.entries.back().offset <= entry.offset);
        if (ordered) {
            const uint64_t previous = list.entries.empty() ? 0 : list.entries.back().last_in_prefix;
            entry.last_in_prefix = std::max(previous, render::MemoryRange::from_size(entry.offset, entry.size).last);
        }
        list.entries.push_back(entry);
        if (!ordered) invalidate_pool_texture_index(list);
        if (t->virtual_pool) virtual_textures_by_backing.emplace(t->backing_lifetime, guest);
    }
}

namespace {
constexpr uint64_t kTagMagic = 0x6a626f2d6e766e54ull;   // "Tnvn-obj"
constexpr uint64_t kIdBase = 0x7000000000000000ull;     // above any guest address
std::atomic<uint64_t> g_next_id{1};
// Pool, offset, shape, flags, swizzle and storage layout. Zero is the default for the last two fields.
using TextureKey = std::array<uint64_t, 12>;
std::mutex g_texture_keys_lock;
std::map<TextureKey, uint64_t> g_texture_keys;  // -> the texture's id
// The same memory seen as one shape (a 2D texture and a 2D array of one layer over it, say): -> the texture the
// renderer was told of first, whose image all of them share.
std::map<TextureKey, uint64_t> g_texture_images;
}  // namespace

static void write_tag(uint64_t guest, uint64_t id) {
    st<uint64_t>(guest, kTagMagic);
    st<uint64_t>(guest + 8, id);
}

size_t texture_key_count() {
    std::lock_guard lk(g_texture_keys_lock);
    return g_texture_keys.size();
}

uint64_t tag_object(uint64_t guest) {
    const uint64_t id = kIdBase + g_next_id++;
    write_tag(guest, id);
    return id;
}

namespace {
// A texture's id from what it is (its memory and shape), not from when it was made: the game initializes textures
// on several threads, so a counter numbers them differently each run and an id seen in one run's trace misses in
// the next. These ids sit above the counter's (bit 59), so samplers' counted ids never meet them; a clash between
// two textures (another live texture already has the id) takes the next free one.
uint64_t texture_id(const TextureKey& key) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t k = 0; k < key.size(); ++k) {
        if (k >= 10 && !key[k]) continue;  // Keep existing IDs for default swizzles and layouts.
        // Layout and swizzle can both be small integers, even when only one is present.
        h ^= k == 11 ? key[k] | (uint64_t{1} << 63) : key[k];
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
    uint64_t id = kIdBase | (1ull << 59) | (h & ((1ull << 59) - 1));
    while (get<Texture>(id) || id == (kIdBase | (1ull << 59))) id = kIdBase | (1ull << 59) | ((id + 1) & ((1ull << 59) - 1));
    return id;
}
}  // namespace

uint64_t object_id(uint64_t guest) {
    if (guest && ld<uint64_t>(guest) == kTagMagic) return ld<uint64_t>(guest + 8);
    return guest;
}

uint64_t render_texture(uint64_t guest) {
    const uint64_t id = object_id(guest);
    const auto* t = id ? get<Texture>(id) : nullptr;
    return t && t->render ? t->render : id;
}

void destroy(uint64_t guest) {
    std::unique_ptr<Object> gone;  // destroyed outside the lock
    std::unique_lock lk(objects_lock());
    if (const auto it = objects().find(guest); it != objects().end()) {
        objects_replaced(guest, it->second.get(), nullptr);
        gone = std::move(it->second);
        objects().erase(it);
        gone->type->generation.fetch_add(1, std::memory_order_release);
        made_at(guest).fetch_add(1, std::memory_order_release);
    }
}

// ---- GPU virtual addresses --------------------------------------------------------------------------------------

namespace {

std::mutex g_gpu_lock;
std::map<uint64_t, MemoryPool*> g_pools_by_gpu;  // GPU start -> pool
GpuAddresses g_gpu_addresses{0x100000000ull, uint64_t{1} << 40};  // 0 and low GPU addresses stay invalid

uint64_t gpu_alloc(uint64_t size) {
    {
        std::lock_guard lk(g_gpu_lock);
        if (const uint64_t a = g_gpu_addresses.give(size, presents_so_far())) return a;
    }
    render::finish();  // (all but full: what is at rest can go once the renderer has drawn everything it was given)
    std::lock_guard lk(g_gpu_lock);
    return g_gpu_addresses.give(size, presents_so_far(), true);
}

// g_gpu_lock held: the pool's addresses are no pool's any more.
void leave_addresses(const MemoryPool& p) {
    if (const auto it = g_pools_by_gpu.find(p.gpu); it != g_pools_by_gpu.end() && it->second == &p) {
        g_pools_by_gpu.erase(it);
        g_gpu_addresses.take_back(p.gpu, presents_so_far());
    }
}

}  // namespace

uint64_t gpu_addresses_given() {
    std::lock_guard lk(g_gpu_lock);
    return g_gpu_addresses.given();
}

MemoryPool* pool_at_gpu(uint64_t gpu, uint64_t* offset) {
    std::lock_guard lk(g_gpu_lock);
    auto it = g_pools_by_gpu.upper_bound(gpu);
    if (it == g_pools_by_gpu.begin()) return nullptr;
    MemoryPool* p = (--it)->second;
    if (gpu - p->gpu >= p->size) return nullptr;
    if (offset) *offset = gpu - p->gpu;
    return p;
}

namespace {

const MemoryPool* find_pool(uint64_t guest) {  // objects_lock held
    const auto it = objects().find(guest);
    return it == objects().end() ? nullptr : as<MemoryPool>(it->second.get());
}

Texture* find_texture(uint64_t guest) {  // objects_lock held
    const auto it = objects().find(guest);
    return it == objects().end() ? nullptr : as<Texture>(it->second.get());
}

uint64_t cpu_mapping(const MemoryPool& pool) {
    constexpr uint32_t kCpuNoAccess = 0x1;
    return (pool.flags & kCpuNoAccess) ? 0 : pool.memory;
}

// objects_lock held. `available`: at most `limit` contiguous bytes in the pool or mappings.
uint64_t host_of(const MemoryPool& p, uint64_t offset, uint64_t* available, uint64_t limit, uint64_t* lifetime = nullptr) {
    if (available) *available = 0;
    if (lifetime) *lifetime = 0;
    if (offset >= p.size) return 0;
    if (p.memory) {
        if (available) *available = std::min(limit, p.size - offset);
        if (lifetime) *lifetime = p.lifetime;
        return p.memory + offset;
    }
    auto it = p.mappings.upper_bound(offset);
    if (it == p.mappings.begin()) return 0;
    --it;
    const uint64_t in = offset - it->first;
    if (in >= it->second.size) return 0;
    const MemoryPool* physical = find_pool(it->second.physical);
    if (!physical || !physical->memory || physical->lifetime != it->second.physical_lifetime) return 0;
    const uint64_t at = it->second.physical_offset + in;
    if (at >= physical->size) return 0;
    if (lifetime) *lifetime = physical->lifetime;
    if (available) {
        const uint64_t maximum = std::min(limit, physical->size - at);
        uint64_t length = it->second.size - in;
        auto next = it;
        while (length < maximum && ++next != p.mappings.end()) {
            const auto& adjacent = next->second;
            if (next->first != offset + length || adjacent.physical != it->second.physical ||
                adjacent.physical_lifetime != physical->lifetime || adjacent.physical_offset != at + length) break;
            length += adjacent.size;
        }
        *available = std::min(length, maximum);
    }
    return physical->memory + at;
}

}  // namespace

// g_gpu_lock, then objects_lock: a pool leaves g_pools_by_gpu before it is destroyed.
// Thousands of buffers are bound a frame, out of a few pools: each thread remembers the ordinary pools it met last (a
// virtual one's mappings change), until a pool is made or destroyed, and takes no lock then.
uint64_t gpu_host(uint64_t gpu, uint64_t* available, uint64_t limit) {
    struct Known {
        uint64_t gpu = 0, size = 0, memory = 0;
    };
    struct Recent {
        uint64_t generation = 0;
        uint32_t next = 0;
        std::array<Known, 4> pools;
    };
    thread_local Recent recent;
    const std::atomic<uint64_t>& made = type_tag<MemoryPool>()->generation;
    if (const uint64_t now = made.load(std::memory_order_acquire); recent.generation != now) {
        recent = {};
        recent.generation = now;
    }
    for (const Known& k : recent.pools)
        if (gpu - k.gpu < k.size) {
            if (available) *available = std::min(limit, k.size - (gpu - k.gpu));
            return k.memory + (gpu - k.gpu);
        }
    if (available) *available = 0;
    std::lock_guard glk(g_gpu_lock);
    auto it = g_pools_by_gpu.upper_bound(gpu);
    if (it == g_pools_by_gpu.begin()) return 0;
    const MemoryPool* p = (--it)->second;
    if (gpu - p->gpu >= p->size) return 0;
    std::shared_lock lk(objects_lock());
    // (kept only if nothing was made or destroyed since the generation was read above)
    if (p->memory && made.load(std::memory_order_relaxed) == recent.generation)
        recent.pools[recent.next++ % recent.pools.size()] = {p->gpu, p->size, p->memory};
    return host_of(*p, gpu - p->gpu, available, limit);
}

namespace {

// ---- memory pools -----------------------------------------------------------------------------------------------

const uint8_t* resolve_gpu(uint64_t gpu) { return reinterpret_cast<const uint8_t*>(gpu_host(gpu)); }
bool retire_virtual_backings(const MemoryPool& physical);
using HostRanges = std::vector<render::MemoryRange>;

// The texture registration lock is held until the old pool is removed or replaced.
bool retire_pool_textures(uint64_t pool, HostRanges* virtual_ranges) {
    std::vector<PoolTexture> textures;
    {
        std::unique_lock lk(objects_lock());
        auto& by_pool = textures_by_pool();
        const auto it = by_pool.find(pool);
        if (it == by_pool.end()) return false;
        if (virtual_ranges) {
            for (const PoolTexture& member : it->second.entries) {
                const auto* t = find_texture(member.guest);
                if (t && t->memory && (member.guest == member.render || t->window))
                    virtual_ranges->push_back(render::MemoryRange::from_size(t->memory, t->backed_size));
            }
        }
        // Detach the whole list so destroy() doesn't search it once per texture.
        textures = std::move(it->second.entries);
        by_pool.erase(it);
    }
    const TextureKey first{pool};
    TextureKey last;
    last.fill(UINT64_MAX);
    last.front() = pool;
    for (auto* index : {&g_texture_keys, &g_texture_images})
        index->erase(index->lower_bound(first), index->upper_bound(last));

    std::ranges::sort(textures, {}, &PoolTexture::guest);
    for (const PoolTexture& texture : textures) {
        render::destroy_texture(texture.guest);
        destroy(texture.guest);
    }
    return !textures.empty();
}

void retire_pool_backing(uint64_t guest, const MemoryPool* pool) {
    const bool dependents = pool && retire_virtual_backings(*pool);
    HostRanges virtual_ranges;
    const bool direct = retire_pool_textures(guest, pool && !pool->memory ? &virtual_ranges : nullptr);
    const bool physical = pool && pool->memory && (direct || dependents);
    if (physical) render::memory_leaving(pool->memory, pool->size);
    render::memory_leaving(virtual_ranges);
    // All invalidations and removals precede this ticket. Drain once per pool before its bytes can be reused.
    if (physical || !virtual_ranges.empty()) render::finish_to(render::fence());
}

void MemoryPoolInitialize(CPU& c) {  // NVNboolean (NVNmemoryPool*, const NVNmemoryPoolBuilder*)
    static std::once_flag resolver;
    std::call_once(resolver, [] { render::set_address_resolver(resolve_gpu); });
    const uint64_t guest = c.x[0], builder = c.x[1];
    MemoryPool made;
    made.memory = driver(c, "nvnMemoryPoolBuilderGetMemory", {builder});
    made.size = driver(c, "nvnMemoryPoolBuilderGetSize", {builder});
    made.flags = uint32_t(driver(c, "nvnMemoryPoolBuilderGetFlags", {builder}));
    if (made.memory && made.size > UINT64_MAX - made.memory) {
        c.x[0] = 0;
        return;
    }
    made.gpu = gpu_alloc(made.size);
    if (!made.gpu) {
        log("nvn: GPU address space is full while allocating a %llu-byte pool",
            static_cast<unsigned long long>(made.size));
        c.x[0] = 0;
        return;
    }
    MemoryPool* pool = nullptr;
    {
        const std::lock_guard texture_lock(g_texture_keys_lock);
        const auto* old = get<MemoryPool>(guest);
        retire_pool_backing(guest, old);
        std::lock_guard lk(g_gpu_lock);
        if (old) {
            forget_command_memory(old->gpu, old->size);
            leave_addresses(*old);
        }
        static uint64_t next_pool_lifetime = 1;  // g_gpu_lock held
        made.lifetime = next_pool_lifetime++;
        pool = &make<MemoryPool>(guest, std::move(made));
        g_pools_by_gpu[pool->gpu] = pool;
    }
    auto& p = *pool;
    if (g_trace)
        log("nvn: pool %llx: memory %llx size %llx flags %x gpu %llx", static_cast<unsigned long long>(guest),
            static_cast<unsigned long long>(p.memory), static_cast<unsigned long long>(p.size), p.flags,
            static_cast<unsigned long long>(p.gpu));
    c.x[0] = 1;
}

void MemoryPoolFinalize(CPU& c) {
    const std::lock_guard texture_lock(g_texture_keys_lock);
    const auto* p = get<MemoryPool>(c.x[0]);
    retire_pool_backing(c.x[0], p);
    if (p) {
        forget_command_memory(p->gpu, p->size);  // (first: its range may be another pool's right after)
        std::lock_guard lk(g_gpu_lock);
        leave_addresses(*p);
    }
    destroy(c.x[0]);
}

void MemoryPoolMap(CPU& c) {  // void* (const NVNmemoryPool*)
    const auto* p = get<MemoryPool>(c.x[0]);
    c.x[0] = p ? cpu_mapping(*p) : 0;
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
struct MappingUndo {
    uint64_t offset;
    decltype(MemoryPool::mappings)::node_type previous;  // Empty for a newly inserted node.
};

bool consecutive_mappings(uint64_t left_start, const MemoryPool::Mapping& left,
                          uint64_t right_start, const MemoryPool::Mapping& right) {
    return left_start + left.size == right_start && left.physical == right.physical &&
           (!left.physical || (left.physical_lifetime == right.physical_lifetime &&
                               left.physical_offset + left.size == right.physical_offset));
}

// Restore a compact map over the changed intervals and their immediate neighbors. Erasing a merged node cannot allocate.
void coalesce_mappings(MemoryPool& pool, std::span<const render::MemoryRange> changed) {
    for (const auto range : changed) {
        auto first = pool.mappings.lower_bound(range.first);
        if (first != pool.mappings.begin()) --first;
        if (first == pool.mappings.end()) continue;
        auto next = std::next(first);
        while (next != pool.mappings.end() && first->first <= range.last) {
            if (consecutive_mappings(first->first, first->second, next->first, next->second)) {
                first->second.size += next->second.size;
                next = pool.mappings.erase(next);
            } else {
                first = next++;
            }
        }
    }
}

// objects_lock held exclusively; changed offsets are sorted and coalesced.
void refresh_virtual_textures(uint64_t guest, const MemoryPool& pool, std::span<const render::MemoryRange> changed,
                              HostRanges& previous);

// Update one interval while retaining the portions of existing mappings outside it. Return whether it changed.
bool replace_mapping(MemoryPool& pool, uint64_t start, const MemoryPool::Mapping& mapping,
                     std::vector<MappingUndo>* undo) {
    const uint64_t end = start + mapping.size;
    auto first = pool.mappings.upper_bound(start);
    if (first != pool.mappings.begin()) {
        const auto previous = std::prev(first);
        if (previous->second.size > start - previous->first) first = previous;
    }
    if (mapping.physical && first != pool.mappings.end() && first->first <= start) {
        const auto& current = first->second;
        const uint64_t within = start - first->first;
        if (mapping.size <= current.size - within && mapping.physical == current.physical &&
            mapping.physical_lifetime == current.physical_lifetime &&
            mapping.physical_offset == current.physical_offset + within) return false;
    }
    const auto last = pool.mappings.lower_bound(end);
    if (!mapping.physical && first == last) return false;
    decltype(pool.mappings) replacement;
    if (first != last) {
        if (first->first < start) {
            auto prefix = first->second;
            prefix.size = start - first->first;
            replacement.emplace(first->first, prefix);
        }
        const auto tail = std::prev(last);
        if (tail->second.size > end - tail->first) {
            auto suffix = tail->second;
            const uint64_t skipped = end - tail->first;
            suffix.physical_offset += skipped;
            suffix.size -= skipped;
            replacement.emplace(end, suffix);
        }
    }
    if (mapping.physical) replacement.emplace(start, mapping);
    if (!undo) {
        pool.mappings.erase(first, last);
        pool.mappings.merge(replacement);
        return true;
    }

    // Journal each change before making it. The detached nodes can be restored without allocating.
    while (first != last) {
        undo->push_back({first->first, {}});
        undo->back().previous = pool.mappings.extract(first++);
    }
    while (!replacement.empty()) {
        const auto next = replacement.begin();
        undo->push_back({next->first, {}});
        pool.mappings.insert(replacement.extract(next));
    }
    return true;
}

bool remap_virtual_pool(uint64_t target, int32_t count, uint64_t requests, HostRanges& previous) try {
    std::unique_lock lk(objects_lock());
    const auto entry = objects().find(target);
    auto* v = entry == objects().end() ? nullptr : as<MemoryPool>(entry->second.get());
    if (!v || v->memory) return false;
    std::vector<std::pair<uint64_t, MemoryPool::Mapping>> updates;
    for (int32_t k = 0; k < count; ++k) {
        const uint64_t r = requests + 0x28ull * uint32_t(k);
        const uint64_t physical = ld<uint64_t>(r), offset = ld<uint64_t>(r + 8);
        const uint64_t start = ld<uint64_t>(r + 16), size = ld<uint64_t>(r + 24);
        if (start > v->size || size > v->size - start) return false;
        if (!size) continue;
        uint64_t lifetime = 0;
        if (physical) {
            const auto* backing = find_pool(physical);
            if (!backing || !backing->memory || offset > backing->size || size > backing->size - offset) return false;
            // Both the guest pool address and its GPU address can be reused.
            lifetime = backing->lifetime;
        }
        const MemoryPool::Mapping mapping{physical, lifetime, offset, size};
        // Consecutive requests that touch without overlapping can share one edit.
        if (!updates.empty() && consecutive_mappings(updates.back().first, updates.back().second, start, mapping))
            updates.back().second.size += size;
        else
            updates.emplace_back(start, mapping);
    }
    std::vector<MappingUndo> undo;
    const bool refresh = !updates.empty() && pool_textures(target);
    std::array<render::MemoryRange, 1> single;
    std::vector<render::MemoryRange> many(updates.size() > 1 ? updates.size() : 0);
    std::span<render::MemoryRange> changed_offsets =
        many.empty() ? std::span<render::MemoryRange>(single) : std::span<render::MemoryRange>(many);
    size_t changed = 0;
    try {
        for (const auto& [start, mapping] : updates)
            if (replace_mapping(*v, start, mapping, refresh || updates.size() > 1 ? &undo : nullptr))
                changed_offsets[changed++] = render::MemoryRange::from_size(start, mapping.size);
        changed_offsets = render::coalesce_memory_ranges(changed_offsets.first(changed));
        if (refresh && !changed_offsets.empty()) refresh_virtual_textures(target, *v, changed_offsets, previous);
    } catch (const std::bad_alloc&) {
        // Rewind overlapping requests in reverse order under the same lock.
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
            if (it->previous.empty()) v->mappings.erase(it->offset);
            else v->mappings.insert(std::move(it->previous));
        }
        return false;
    }
    // Joining equivalent nodes cannot affect the texture descriptors just published or the backing they point to.
    coalesce_mappings(*v, changed_offsets);
    return true;
} catch (const std::bad_alloc&) {
    // Validation and staging of the request list have no mapping side effects.
    return false;
}

void MemoryPoolMapVirtual(CPU& c) {
    const uint64_t target = c.x[0], requests = c.x[2];
    const int32_t count = int32_t(c.x[1]);
    c.x[0] = 0;
    if (count < 0 || (count && (!requests || uint64_t(count) > (UINT64_MAX - requests) / 0x28))) return;
    const std::lock_guard texture_lock(g_texture_keys_lock);
    HostRanges previous;
    if (!remap_virtual_pool(target, count, requests, previous)) return;
    if (!previous.empty()) {
        // The replacement is queued and the object lock is free. Old texels can be returned to the
        // game only after prefetch and queued draws have finished using the previous host ranges.
        render::memory_leaving(previous);
        render::finish_to(render::fence());
    }
    c.x[0] = 1;
}

// Guest memory is host memory: buffers need nothing on a flush. A flush over a texture means the CPU wrote its
// texels (a glyph cache does): the renderer uploads it again.
void flush_pool_textures(uint64_t pool, uint64_t off, uint64_t size, uint64_t expected_lifetime = 0) {
    if (!size) return;
    std::array<uint64_t, 8> local;
    size_t used = 0;
    std::vector<uint64_t> overflow;
    const auto find_list = [&]() -> PoolTextures* {
        if (expected_lifetime) {
            const auto* p = find_pool(pool);
            if (!p || p->lifetime != expected_lifetime) return nullptr;
        }
        return pool_texture_list(pool);
    };
    {
        std::shared_lock lk(objects_lock());
        const auto* list = find_list();
        if (!list) return;
        if (!list->indexed && list->entries.size() >= PoolTextures::kIndexAt &&
            list->unindexed_flushes.fetch_add(1, std::memory_order_relaxed) >= PoolTextures::kScansBeforeIndex) {
            lk.unlock();
            {
                const std::unique_lock write_lock(objects_lock());
                if (auto* current = find_list(); current && !current->indexed && current->entries.size() >= PoolTextures::kIndexAt)
                    index_pool_textures(*current);
            }
            lk.lock();
            list = find_list();  // The pool or its texture list may have changed while the lock was released.
            if (!list) return;
        }
        std::span<const PoolTexture> candidates = list->entries;
        if (list->indexed && candidates.size() >= PoolTextures::kIndexAt) {
            const auto begin = std::ranges::lower_bound(candidates, off, {}, &PoolTexture::last_in_prefix);
            const uint64_t last = render::MemoryRange::from_size(off, size).last;
            const auto end = std::ranges::upper_bound(std::span(begin, candidates.end()), last, {}, &PoolTexture::offset);
            candidates = std::span(begin, end);
        }
        for (const PoolTexture& t : candidates) {
            if (!t.size) continue;
            const bool overlaps = t.offset < off ? off - t.offset < t.size : t.offset - off < size;
            if (!overlaps) continue;
            if (overflow.empty()) {
                const auto known = std::span(local).first(used);
                if (std::ranges::find(known, t.render) != known.end()) continue;
                if (used < local.size()) {
                    local[used++] = t.render;
                    continue;
                }
                overflow.reserve(local.size() * 2);
                overflow.insert(overflow.end(), local.begin(), local.end());
            }
            if (t.render != local.front()) overflow.push_back(t.render);
        }
    }
    if (!used) return;
    if (used == 1) return render::texture_written(local.front());
    std::span<uint64_t> written = overflow.empty() ? std::span<uint64_t>(local).first(used) : std::span<uint64_t>(overflow);
    std::ranges::sort(written);
    const auto end = std::ranges::unique(written).begin();
    render::textures_written(std::span(written.begin(), end));
}

void MemoryPoolFlushMappedRange(CPU& c) {  // (NVNmemoryPool*, ptrdiff_t offset, size_t size)
    flush_pool_textures(c.x[0], c.x[1], c.x[2]);
}

void MemoryPoolInvalidateMappedRange(CPU&) { render::finish(); }  // the CPU reads what the GPU wrote

// ---- buffers ----------------------------------------------------------------------------------------------------

struct Buffer {
    uint64_t pool = 0, offset = 0, size = 0;
    uint64_t memory = 0, gpu = 0;
    uint64_t pool_lifetime = 0;
};
struct BufferSlot {
    std::atomic<uint64_t> lifetime{0};
    std::atomic<const std::atomic<uint64_t>*> pool_changes{nullptr};
    std::atomic<uint64_t> pool_snapshot{0};
    Buffer buffer;
};
// Asked for thousands of times a frame (each model's address, map and size), so not in the map of objects: the struct
// (the game's to keep, ours to fill) names its place here in its second word, and a copy of the struct does too.
// A slot can be recycled, but a copied handle still carries its original lifetime. GPU address, CPU mapping and size
// live in the guest handle so the common queries need only validate the lifetime before returning them.
constexpr uint64_t kBufferMagic = 0x5265666675426E76ull;
struct BufferPlaces {
    std::mutex lock;
    std::deque<BufferSlot> all;
    std::vector<BufferSlot*> free;
    uint64_t next_lifetime = 1;
} g_buffers;

BufferSlot* buffer_slot(uint64_t guest) {
    return guest && ld<uint64_t>(guest) == kBufferMagic ? reinterpret_cast<BufferSlot*>(ld<uint64_t>(guest + 8)) : nullptr;
}

bool live_buffer(uint64_t guest, const BufferSlot& slot) {
    const uint64_t lifetime = slot.lifetime.load(std::memory_order_acquire);
    return lifetime != 0 && lifetime == ld<uint64_t>(guest + 32);
}

// g_buffers.lock held. Copies of an older lifetime cannot release a subsequently reused slot.
void retire_buffer(uint64_t guest) {
    auto* slot = buffer_slot(guest);
    if (!slot) return;
    if (live_buffer(guest, *slot)) {
        g_buffers.free.push_back(slot);
        slot->lifetime.store(0, std::memory_order_release);
    }
    st<uint64_t>(guest, 0);
}

Buffer buffer_snapshot(uint64_t guest) {
    const std::lock_guard lk(g_buffers.lock);
    const auto* slot = buffer_slot(guest);
    return slot && live_buffer(guest, *slot) ? slot->buffer : Buffer{};
}

bool buffer_backing_current(uint64_t guest, BufferSlot& slot) {
    // Most queries hit the unchanged pool's counter. A collision only forces a lookup;
    // the pool's own lifetime decides whether the backing is still valid.
    const auto* changes = slot.pool_changes.load(std::memory_order_relaxed);
    const uint64_t snapshot = slot.pool_snapshot.load(std::memory_order_acquire);
    if (changes && changes->load(std::memory_order_acquire) == snapshot)
        return live_buffer(guest, slot);

    const std::lock_guard buffers_lock(g_buffers.lock);
    if (!live_buffer(guest, slot)) return false;
    const std::shared_lock pool_lock(objects_lock());
    const auto* pool = find_pool(slot.buffer.pool);
    if (!pool || pool->lifetime != slot.buffer.pool_lifetime) return false;
    slot.pool_snapshot.store(made_at(slot.buffer.pool).load(std::memory_order_relaxed), std::memory_order_release);
    return true;
}

void BufferInitialize(CPU& c) {  // NVNboolean (NVNbuffer*, const NVNbufferBuilder*)
    const uint64_t guest = c.x[0], builder = c.x[1];
    Buffer b;
    b.pool = driver(c, "nvnBufferBuilderGetMemoryPool", {builder});
    b.offset = driver(c, "nvnBufferBuilderGetMemoryOffset", {builder});
    b.size = driver(c, "nvnBufferBuilderGetSize", {builder});
    const auto& pool_changes = made_at(b.pool);
    uint64_t pool_snapshot;
    {
        std::shared_lock lk(objects_lock());
        const auto* p = find_pool(b.pool);
        if (!p || b.offset > p->size || b.size > p->size - b.offset) {
            c.x[0] = 0;
            return;
        }
        b.gpu = p->gpu + b.offset;
        b.pool_lifetime = p->lifetime;
        pool_snapshot = pool_changes.load(std::memory_order_relaxed);
        if (const uint64_t cpu = cpu_mapping(*p)) b.memory = cpu + b.offset;
    }
    const std::lock_guard lk(g_buffers.lock);
    // Whatever buffer the struct held stays: the game may have copied it by value from this temporary, or the words may be
    // an old copy's on the stack. Only a finalize ends one.
    BufferSlot* place;
    if (g_buffers.free.empty()) {
        place = &g_buffers.all.emplace_back();
    } else {
        place = g_buffers.free.back();
        g_buffers.free.pop_back();
    }
    const uint64_t lifetime = g_buffers.next_lifetime++;
    place->buffer = b;
    place->pool_changes.store(&pool_changes, std::memory_order_relaxed);
    place->pool_snapshot.store(pool_snapshot, std::memory_order_relaxed);
    place->lifetime.store(lifetime, std::memory_order_release);
    st<uint64_t>(guest + 8, reinterpret_cast<uintptr_t>(place));
    st<uint64_t>(guest + 16, b.gpu);
    st<uint64_t>(guest + 24, b.memory);
    st<uint64_t>(guest + 32, lifetime);
    st<uint64_t>(guest + 40, b.size);
    st<uint64_t>(guest, kBufferMagic);
    c.x[0] = 1;
}

}  // namespace

void forget_buffer(uint64_t guest) {
    if (buffer_slot(guest)) st<uint64_t>(guest, 0);
}

BufferCounts buffer_counts() {
    std::lock_guard lk(g_buffers.lock);
    return {g_buffers.all.size() - g_buffers.free.size(), g_buffers.all.size()};
}

namespace {

void BufferFinalize(CPU& c) {
    if (!buffer_slot(c.x[0])) return;
    const std::lock_guard lk(g_buffers.lock);
    retire_buffer(c.x[0]);
}

template <uint64_t Buffer::* Field>
void buffer_get(CPU& c) {
    c.x[0] = buffer_snapshot(c.x[0]).*Field;
}

template <uint64_t Word>
void buffer_word(CPU& c) {
    auto* slot = buffer_slot(c.x[0]);
    const bool current = slot && (Word == 5 ? live_buffer(c.x[0], *slot) : buffer_backing_current(c.x[0], *slot));
    c.x[0] = current ? ld<uint64_t>(c.x[0] + 8 * Word) : 0;
}

void BufferFlushMappedRange(CPU& c) {
    const Buffer b = buffer_snapshot(c.x[0]);
    const uint64_t off = c.x[1], size = c.x[2];
    if (!b.memory || off > b.size || size > b.size - off) return;
    // A buffer write can also change a texture backed by the same pool bytes.
    flush_pool_textures(b.pool, b.offset + off, size, b.pool_lifetime);
}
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

// NVNtextureTarget as the memory sees it: an array of one layer is laid out as the texture without layers
// (1D_ARRAY 3 as 1D 0, 2D_ARRAY 4 as 2D 1).
uint64_t image_target(uint32_t target, uint32_t depth) {
    if (depth == 1 && target == 3) return 0;
    if (depth == 1 && target == 4) return 1;
    return target;
}

render::TextureDesc texture_desc(const Texture& t, uint32_t pool_flags) {
    render::TextureDesc d;
    d.nvn_format = t.layout.format;
    d.dim = dim_of(t.layout.target);
    d.width = t.layout.width, d.height = t.layout.height, d.depth = t.layout.depth;
    d.levels = t.layout.levels, d.samples = t.layout.samples;
    d.memory = reinterpret_cast<const uint8_t*>(t.memory);
    d.storage_size = t.backed_size;
    d.stride = t.layout.stride;
    d.block_height_log2 = t.layout.block_height_log2;
    d.render_target = (t.flags & (kTextureFlagDisplay | kTextureFlagCompressible)) != 0;
    d.window = t.window;
    // NVNmemoryPoolFlags CPU_UNCACHED 2, CPU_CACHED 4: the game can read what the GPU writes there.
    d.cpu_visible = !t.window && (pool_flags & 6) != 0;
    return d;
}

// The game makes the same samplers and textures again in every frame (some 140 samplers), each from a builder asked
// for its fields with eight to fourteen calls into the driver. The driver only reads the builder there, so a builder
// with the same bytes gives the same object: each thread remembers what the last ones gave.
template <size_t Bytes, class Made, size_t Places>
class Remade {
public:
    struct Entry {
        std::array<uint64_t, Bytes / 8> builder{};
        uint64_t generation = 0;
        bool filled = false;
        Made made{};
    };
    // The entry for the builder's bytes; `known`: it holds what they gave, while `generation` stands.
    Entry& find(uint64_t builder, uint64_t generation, bool* known) {
        std::array<uint64_t, Bytes / 8> bytes;
        std::memcpy(bytes.data(), reinterpret_cast<const void*>(builder), Bytes);
        uint64_t h = 0;
        for (const uint64_t w : bytes) h = (h ^ w) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
        if (!entries_) entries_ = std::make_unique<std::array<Entry, Places>>();
        Entry& e = (*entries_)[h % Places];
        *known = e.filled && e.generation == generation && e.builder == bytes;
        if (!*known) {
            e.filled = false;  // (until keep: what it is filled with may fail)
            e.builder = bytes;
            e.generation = generation;
        }
        return e;
    }
    static void keep(Entry& e, const Made& made) { e.made = made, e.filled = true; }

private:
    std::unique_ptr<std::array<Entry, Places>> entries_;
};

// The caller holds objects_lock. Virtual backing may change between CPU transfers.
uint64_t texture_memory(const MemoryPool& pool, const Texture& texture, uint64_t& bytes, uint64_t* lifetime = nullptr) {
    uint64_t available = 0;
    const uint64_t memory = host_of(pool, texture.offset, &available, texture.layout.size, lifetime);
    // Expose a CPU pointer only when the entire image is accessible through it.
    bytes = available >= texture.layout.used_size ? available : 0;
    if (!bytes && lifetime) *lifetime = 0;
    return bytes ? memory : 0;
}

// The caller holds objects_lock and has already queued the renderer's change.
void set_virtual_backing(uint64_t id, Texture& texture, uint64_t memory, uint64_t bytes, uint64_t lifetime) {
    if (texture.backing_lifetime != lifetime) {
        auto node = virtual_textures_by_backing.extract({texture.backing_lifetime, id});
        if (!node.empty()) {
            node.value().first = lifetime;
            virtual_textures_by_backing.insert(std::move(node));
        }
    }
    texture.memory = memory;
    texture.backed_size = bytes;
    texture.backing_lifetime = lifetime;
}

void refresh_virtual_textures(uint64_t guest, const MemoryPool& pool, std::span<const render::MemoryRange> changed,
                              HostRanges& previous) {
    struct Changed {
        Texture* texture;
        uint64_t id, memory, bytes, lifetime;
    };
    std::vector<Changed> changes;
    std::vector<render::TextureCreation> images;
    for (const PoolTexture& member : *pool_textures(guest)) {
        // The full texture layout bounds the mapping that can change its exposed host backing.
        const auto first = std::ranges::lower_bound(changed, member.offset, {}, &render::MemoryRange::last);
        if (first == changed.end() || !member.layout_size ||
            (first->first > member.offset && first->first - member.offset >= member.layout_size)) continue;
        auto* t = find_texture(member.guest);
        if (!t) continue;
        uint64_t bytes, lifetime;
        const uint64_t memory = texture_memory(pool, *t, bytes, &lifetime);
        if (memory == t->memory && bytes == t->backed_size && lifetime == t->backing_lifetime) continue;
        changes.push_back({t, member.guest, memory, bytes, lifetime});
        if (member.guest == member.render || t->window) {
            if (t->memory) previous.push_back(render::MemoryRange::from_size(t->memory, t->backed_size));
            auto desc = texture_desc(*t, pool.flags);
            desc.memory = reinterpret_cast<const uint8_t*>(memory);
            desc.storage_size = bytes;
            images.push_back({member.guest, desc});
        }
    }
    render::replace_texture_backings(images);
    for (const auto& [texture, id, memory, bytes, lifetime] : changes)
        set_virtual_backing(id, *texture, memory, bytes, lifetime);
}

bool retire_virtual_backings(const MemoryPool& physical) {
    if (!physical.memory) return false;
    std::vector<render::TextureCreation> images;
    {
        const std::unique_lock lock(objects_lock());
        std::vector<std::pair<uint64_t, Texture*>> affected;
        for (auto it = virtual_textures_by_backing.lower_bound({physical.lifetime, 0});
             it != virtual_textures_by_backing.end() && it->first == physical.lifetime; ++it) {
            const uint64_t id = it->second;
            auto* t = find_texture(id);
            if (!t || t->backing_lifetime != physical.lifetime) continue;
            affected.emplace_back(id, t);
            if (id == t->render || t->window) {
                const auto* virtual_pool = find_pool(t->pool);
                auto desc = texture_desc(*t, virtual_pool ? virtual_pool->flags : 0);
                desc.memory = nullptr;
                desc.storage_size = 0;
                images.push_back({id, desc});
            }
        }
        render::replace_texture_backings(images);
        for (const auto& [id, texture] : affected) set_virtual_backing(id, *texture, 0, 0, 0);
    }
    return !images.empty();
}

bool bind_texture_memory(Texture& t) {
    if (!t.pool) return true;
    std::shared_lock lk(objects_lock());
    const auto* p = find_pool(t.pool);
    if (!p || t.offset > p->size || t.layout.used_size > p->size - t.offset) {
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8)
            log("nvn: texture storage outside pool: pool %llx size %llu, offset %llu, texture bytes %llu (%u x %u x %u, format %x, flags %x)",
                static_cast<unsigned long long>(t.pool), static_cast<unsigned long long>(p ? p->size : 0),
                static_cast<unsigned long long>(t.offset), static_cast<unsigned long long>(t.layout.used_size),
                t.layout.width, t.layout.height, t.layout.depth, t.layout.format, t.flags);
        return false;
    }
    t.gpu = p->gpu + t.offset;
    t.virtual_pool = !p->memory;
    t.memory = texture_memory(*p, t, t.backed_size, &t.backing_lifetime);
    return true;
}

void TextureInitialize(CPU& c) {  // NVNboolean (NVNtexture*, const NVNtextureBuilder*)
    const uint64_t object = c.x[0], builder = c.x[1];
    // (a pool or a texture made or destroyed since: from the start)
    const uint64_t generation = type_tag<MemoryPool>()->generation.load(std::memory_order_acquire) +
                                type_tag<Texture>()->generation.load(std::memory_order_acquire);
    thread_local Remade<0x80, uint64_t, 64> remade;
    bool again = false;
    auto& last = remade.find(builder, generation, &again);
    if (again) {
        write_tag(object, last.made);
        c.x[0] = 1;
        return;
    }
    Texture t;
    t.layout = texture_layout(c, builder);
    if (!t.layout.size) {
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8)
            log("nvn: texture refused, no layout for it: %u x %u x %u, format %x, target %x, levels %u, samples %u", t.layout.width,
                t.layout.height, t.layout.depth, t.layout.format, t.layout.target, t.layout.levels, t.layout.samples);
        c.x[0] = 0;
        return;
    }
    t.flags = uint32_t(driver(c, "nvnTextureBuilderGetFlags", {builder}));
    t.pool = driver(c, "nvnTextureBuilderGetMemoryPool", {builder});
    t.offset = driver(c, "nvnTextureBuilderGetMemoryOffset", {builder});
    // Its id, which copies of the struct carry too: the same memory with the same shape is the same texture again
    // (the game re-initializes them often, in stack temporaries), so the objects stay bounded.
    // The channels it reads as, where it was built with others than its own (agl does so for formats that hold a grey
    // or an alpha in one channel); a view may set its own over them.
    uint64_t swizzle_word = 0;
    if (const uint64_t get_swizzle = literal_proc(c, "nvnTextureBuilderGetSwizzle")) {
        const uint64_t tmp = scratch(16);
        for (uint32_t k = 0; k < 4; ++k) st<uint32_t>(tmp + 4 * k, 2 + k);
        guest_call(c, get_swizzle, {builder, tmp, tmp + 4, tmp + 8, tmp + 12});
        std::array<uint8_t, 4> set{};
        bool known = true, any = false;
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t v = ld<uint32_t>(tmp + 4 * k);
            known = known && v <= 5, any = any || v;
            set[k] = uint8_t(v);
        }
        if (known && any) {
            t.swizzle = set;
            for (uint32_t k = 0; k < 4; ++k) swizzle_word |= uint64_t(set[k] ^ (2 + k)) << (8 * k);
        }
    }
    // A pitch is at most 32 bits. Reserve the next bit for a nondefault GOB height.
    const uint64_t storage = t.layout.custom_block_height ? (uint64_t{1} << 32) | t.layout.block_height_log2 : t.layout.stride;
    const TextureKey key{t.pool, t.offset, t.layout.format, t.layout.target, t.layout.width, t.layout.height,
                         t.layout.depth, t.layout.levels, t.layout.samples, t.flags, swizzle_word, storage};
    // Looked up and made under one lock: two threads initializing the same texture for the first time would each
    // make it, and the second object would replace the first while the other thread still used it.
    uint64_t guest = 0;
    {
        std::lock_guard lk(g_texture_keys_lock);
        if (const auto it = g_texture_keys.find(key); it != g_texture_keys.end() && get<Texture>(it->second)) {
            write_tag(object, it->second);
            remade.keep(last, it->second);
            c.x[0] = 1;
            return;
        }
        if (!bind_texture_memory(t)) {
            c.x[0] = 0;
            return;
        }
        guest = texture_id(key);
        // The same memory as another texture of the same shape but another target (agl draws its scene colour
        // into a 2D array of one layer and reads it back as a 2D texture): on the console those are the same
        // texels, so here they are the same image; else what one is drawn into the other never sees.
        TextureKey image = key;
        image[10] = 0;  // (the same texels, whatever channels they are read as)
        image[3] = image_target(t.layout.target, t.layout.depth);
        const auto shared = g_texture_images.find(image);
        const auto* other = shared != g_texture_images.end() ? get<Texture>(shared->second) : nullptr;
        t.render = other ? shared->second : guest;
        make<Texture>(guest, t);
        g_texture_keys[key] = guest;
        if (!other) {
            g_texture_images[image] = guest;
            const auto* pool = get<MemoryPool>(t.pool);
            render::create_texture(guest, texture_desc(t, pool ? pool->flags : 0));
        }
    }
    write_tag(object, guest);
    if (g_trace)
        log("nvn: texture %llx (id %llx): target %u format %#x %ux%ux%u levels %u flags %x memory %llx size %llx",
            static_cast<unsigned long long>(object), static_cast<unsigned long long>(guest), t.layout.target,
            t.layout.format, t.layout.width, t.layout.height, t.layout.depth, t.layout.levels, t.flags,
            static_cast<unsigned long long>(t.memory), static_cast<unsigned long long>(t.layout.size));
    c.x[0] = 1;
}

// A texture is a view of its pool's memory, and the game finalizes copies of one while others stay in use (agl's
// texture data is copied by value). Finalizing frees nothing on the console, so here too: the texture lives until
// its memory pool is finalized.
void TextureFinalize(CPU&) {}

// nvnTextureWriteTexels / ReadTexels (const NVNtexture*, const NVNtextureView*, const NVNcopyRegion*, data) and
// the Strided forms (+ ptrdiff_t rowStride, ptrdiff_t imageStride; 0: tightly packed). The CPU copies texels between
// linear rows and the texture's own memory, tiling them for a block-linear texture, as the driver does: the renderer
// reads textures from that memory. NVNcopyRegion {x, y, z, width, height, depth} is in texels of the view's base
// level; z is the slice of a 3D texture, or the layer (from the view's base layer) of an array or cube.
bool copy_texels(CPU& c, bool write, uint64_t row_stride, uint64_t image_stride) try {
    const uint64_t id = object_id(c.x[0]);
    const uint64_t region = c.x[2], data = c.x[3];
    if (!region || !data || (c.x[1] && !get<Texture>(id))) return false;
    const render::TextureView view = read_view(c, c.x[1]);
    // Hold the mapping stable until the copy completes, including when a physical pool is retired.
    const std::shared_lock backing_lock(objects_lock());
    const auto* t = find_texture(id);
    if (!t) return false;
    uint64_t memory = t->memory, backed = t->backed_size;
    if (const auto* pool = find_pool(t->pool); pool && !pool->memory)
        memory = texture_memory(*pool, *t, backed);
    if (!memory) return false;
    const FormatBlock fb = format_block(t->layout.format);
    const int32_t r[6] = {ld<int32_t>(region),      ld<int32_t>(region + 4),  ld<int32_t>(region + 8),
                          ld<int32_t>(region + 12), ld<int32_t>(region + 16), ld<int32_t>(region + 20)};
    if (r[0] < 0 || r[1] < 0 || r[2] < 0 || r[3] <= 0 || r[4] <= 0 || r[5] <= 0) return false;
    if (uint32_t(r[0]) % fb.width || uint32_t(r[1]) % fb.height) return false;  // compressed: whole blocks only
    const uint32_t level = view.base_level;
    if (level >= t->layout.levels) return false;
    // Validate the texel coordinates before rounding to blocks. The final block can extend past the mip edge.
    const uint32_t width = std::max(1u, t->layout.width >> level);
    const uint32_t height = std::max(1u, t->layout.height >> level);
    if (uint64_t(r[0]) + uint32_t(r[3]) > width || uint64_t(r[1]) + uint32_t(r[4]) > height) return false;
    const uint32_t target = t->layout.target;
    const bool is3d = target == 2;
    const uint32_t slices = uint32_t(r[5]);
    const uint64_t relative_slice = uint32_t(r[2]);
    const uint64_t first_slice = relative_slice + (is3d ? 0 : view.base_layer);
    if (!is3d && view.layers && relative_slice + slices > view.layers) return false;
    const uint32_t ew = (uint32_t(r[3]) + fb.width - 1) / fb.width, eh = (uint32_t(r[4]) + fb.height - 1) / fb.height;
    const uint64_t row = uint64_t(ew) * fb.bytes;
    const uint64_t row_pitch = row_stride ? row_stride : row;
    if (!row || row > SIZE_MAX || row_pitch < row || eh - 1 > (SIZE_MAX - row) / row_pitch) return false;
    const uint64_t image_bytes = row_pitch * (eh - 1) + row;
    uint64_t slice_pitch = image_stride;
    if (slices > 1) {
        if (!slice_pitch) {
            if (eh > SIZE_MAX / row_pitch) return false;
            slice_pitch = row_pitch * eh;
        }
        if (slice_pitch < image_bytes || slices - 1 > (SIZE_MAX - image_bytes) / slice_pitch) return false;
    }
    auto* mem = reinterpret_cast<uint8_t*>(memory);
    auto* lin = reinterpret_cast<uint8_t*>(data);
    const uint64_t linear_size = (slices - 1) * slice_pitch + image_bytes;
    if (data > UINT64_MAX - (linear_size - 1)) return false;
    const bool aliases = memory <= data ? data - memory < backed : memory - data < linear_size;
    const auto copy_rows = [&](uint8_t* dst, uint64_t dst_row, uint64_t dst_slice,
                              const uint8_t* src, uint64_t src_row, uint64_t src_slice) {
        for (uint32_t z = 0; z < slices; ++z)
            for (uint32_t y = 0; y < eh; ++y)
                std::memcpy(dst + z * dst_slice + y * dst_row, src + z * src_slice + y * src_row, row);
    };
    const auto transfer = [&](auto copy) {
        if (!aliases) return copy(lin, row_pitch, slice_pitch);
        // Rows or layers may overwrite later source bytes. Snapshot all input for a write or
        // collect all output for a read before touching the overlapping allocation.
        const uint64_t packed_slice = row * eh;
        const uint64_t packed_size = packed_slice * slices;
        std::vector<uint8_t> staging;
        if (packed_size > staging.max_size()) return false;
        staging.resize(static_cast<size_t>(packed_size));
        if (write) copy_rows(staging.data(), row, packed_slice, lin, row_pitch, slice_pitch);
        if (!copy(staging.data(), row, packed_slice)) return false;
        if (!write) copy_rows(lin, row_pitch, slice_pitch, staging.data(), row, packed_slice);
        return true;
    };
    if (t->layout.stride) {  // pitch linear: one level, rows `stride` apart
        const uint64_t rows = (uint64_t(t->layout.height) + fb.height - 1) / fb.height;
        const uint32_t ex = uint32_t(r[0]) / fb.width, ey = uint32_t(r[1]) / fb.height;
        if (level || first_slice + slices > t->layout.depth) return false;
        const uint64_t col = uint64_t(ex) * fb.bytes;
        const uint64_t stride = t->layout.stride;
        if (col > stride || row > stride - col || col + row > backed) return false;
        const uint64_t last_row = (first_slice + slices - 1) * rows + ey + eh - 1;
        if (last_row > (backed - col - row) / stride) return false;
        auto* box = mem + (first_slice * rows + ey) * stride + col;
        return transfer([&](uint8_t* linear, uint64_t pitch, uint64_t image) {
            if (write) copy_rows(box, stride, rows * stride, linear, pitch, image);
            else copy_rows(linear, pitch, image, box, stride, rows * stride);
            return true;
        });
    }
#if TOAD_GPU
    // The texture's layout as the renderer reads it (render/src/texture_data.cpp).
    const bool arrayed = target == 3 || target == 4 || target == 8 || target == 9;
    gpu::TextureDesc d;
    d.width = t->layout.width, d.height = t->layout.height;
    d.depth = is3d ? t->layout.depth : 1;
    d.layers = arrayed ? t->layout.depth : 1;
    d.levels = t->layout.levels;
    d.block_width = fb.width, d.block_height = fb.height, d.bytes_per_element = fb.bytes;
    d.block_height_log2 = t->layout.block_height_log2;
    const gpu::TextureLayout layout = gpu::describe_texture(d);
    if (level >= layout.levels.size() || layout.tiled_size > backed) return false;
    const gpu::LevelLayout& l = layout.levels[level];
    const gpu::Box box{uint32_t(r[0]) / fb.width, uint32_t(r[1]) / fb.height, is3d ? uint32_t(r[2]) : 0, ew, eh,
                       is3d ? uint32_t(r[5]) : 1};
    const uint64_t first_layer = is3d ? 0 : first_slice;
    const uint32_t layers = is3d ? 1 : slices;
    if (first_layer + layers > layout.layers) return false;
    return transfer([&](uint8_t* linear, uint64_t pitch, uint64_t image) {
        for (uint32_t k = 0; k < layers; ++k) {
            const uint64_t at = (first_layer + k) * layout.tiled_layer_stride + l.tiled_offset;
            const auto tiled = std::span(mem + at, size_t(l.tiled_size));
            uint8_t* slice = linear + k * image;
            const bool ok = write ? gpu::swizzle_box(tiled, l.surface, box, slice, pitch, image)
                                  : gpu::deswizzle_box(tiled, l.surface, box, slice, pitch, image);
            if (!ok) return false;
        }
        return true;
    });
#else
    (void)write, (void)mem, (void)lin, (void)row_pitch, (void)slice_pitch;
    return false;
#endif
} catch (const std::bad_alloc&) {
    return false;
}

template <bool Strided>
void TextureWriteTexels(CPU& c) {
    if (copy_texels(c, true, Strided ? c.x[4] : 0, Strided ? c.x[5] : 0)) {
        render::texture_written(render_texture(c.x[0]));
    } else {
        static std::atomic<uint32_t> logged{0};
        if (logged++ < 8)
            log("nvn: WriteTexels into %llx not done (format, region or layout not handled)",
                static_cast<unsigned long long>(c.x[0]));
    }
}

template <bool Strided>
void TextureReadTexels(CPU& c) {
    render::finish();  // what the GPU wrote before, as the driver's caller waits for it
    if (!copy_texels(c, false, Strided ? c.x[4] : 0, Strided ? c.x[5] : 0)) {
        static std::atomic<uint32_t> logged{0};
        if (logged++ < 8)
            log("nvn: ReadTexels from %llx not done (format, region or layout not handled)",
                static_cast<unsigned long long>(c.x[0]));
    }
}

void TextureFlushTexels(CPU&) {}
void TextureInvalidateTexels(CPU&) {}

template <auto Field>
void texture_get(CPU& c) {
    const auto* t = get<Texture>(object_id(c.x[0]));
    c.x[0] = t ? uint64_t(Field(*t)) : 0;
}

// (const NVNtexture*, NVNtextureSwizzle* r, g, b, a)
void TextureGetSwizzle(CPU& c) {
    const auto* t = get<Texture>(object_id(c.x[0]));
    for (uint32_t k = 0; k < 4; ++k)
        if (c.x[1 + k]) st<uint32_t>(c.x[1 + k], t ? t->swizzle[k] : 2 + k);
}

// NVNboolean (const NVNtexture*, const NVNtexture*)
void TextureCompare(CPU& c) {
    const std::shared_lock lock(objects_lock());
    const auto* a = find_texture(object_id(c.x[0]));
    const auto* b = find_texture(object_id(c.x[1]));
    c.x[0] = a && b ? a->memory == b->memory && a->layout.format == b->layout.format &&
                          a->layout.target == b->layout.target && a->layout.width == b->layout.width &&
                          a->layout.height == b->layout.height && a->layout.depth == b->layout.depth &&
                          a->layout.levels == b->layout.levels && a->layout.stride == b->layout.stride &&
                          a->layout.block_height_log2 == b->layout.block_height_log2
                    : a == b;
}

// ---- texture and sampler pools ----------------------------------------------------------------------------------

struct DescriptorPool : Object {
    uint64_t pool = 0, offset = 0;
    uint32_t count = 0;
};

// NVNboolean nvn{Texture,Sampler}PoolInitialize(pool, const NVNmemoryPool*, ptrdiff_t offset, int numDescriptors)
void DescriptorPoolInitialize(CPU& c) {
    DescriptorPool d;
    d.pool = c.x[1], d.offset = c.x[2], d.count = uint32_t(c.x[3]);
    make<DescriptorPool>(c.x[0], std::move(d));
    c.x[0] = 1;
}

void DescriptorPoolFinalize(CPU& c) { destroy(c.x[0]); }

// nvnTexturePoolRegisterTexture / RegisterImage(pool, int id, const NVNtexture*, const NVNtextureView*)
void TexturePoolRegister(CPU& c) {
    bool swizzled = false;
    render::TextureView view = read_view(c, c.x[3], &swizzled);
    if (const auto* t = swizzled ? nullptr : get<Texture>(object_id(c.x[2])))
        std::copy(t->swizzle.begin(), t->swizzle.end(), view.swizzle);
    render::register_texture(c.x[0], uint32_t(c.x[1]), render_texture(c.x[2]), view);
}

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

// ---- samplers ---------------------------------------------------------------------------------------------------

float float_result(CPU& c, const char* name, uint64_t arg, float fallback) {
    const uint64_t fn = literal_proc(c, name);
    if (!fn) return fallback;
    guest_call(c, fn, {arg});
    return c.v[0].f32[0];
}

render::SamplerDesc read_sampler_builder(CPU& c, uint64_t builder) {
    render::SamplerDesc s;
    const uint64_t tmp = scratch(16);
    driver(c, "nvnSamplerBuilderGetMinMagFilter", {builder, tmp, tmp + 4});
    s.min_filter = ld<uint32_t>(tmp), s.mag_filter = ld<uint32_t>(tmp + 4);
    driver(c, "nvnSamplerBuilderGetWrapMode", {builder, tmp, tmp + 4, tmp + 8});
    s.wrap_s = ld<uint32_t>(tmp), s.wrap_t = ld<uint32_t>(tmp + 4), s.wrap_r = ld<uint32_t>(tmp + 8);
    driver(c, "nvnSamplerBuilderGetLodClamp", {builder, tmp, tmp + 4});
    s.min_lod = ld<float>(tmp), s.max_lod = ld<float>(tmp + 4);
    driver(c, "nvnSamplerBuilderGetCompare", {builder, tmp, tmp + 4});
    s.compare_mode = ld<uint32_t>(tmp), s.compare_func = ld<uint32_t>(tmp + 4);
    driver(c, "nvnSamplerBuilderGetBorderColor", {builder, tmp});
    for (int k = 0; k < 4; k++) s.border[k] = ld<float>(tmp + 4 * k);
    s.reduction = uint32_t(driver(c, "nvnSamplerBuilderGetReductionFilter", {builder}));
    s.lod_bias = float_result(c, "nvnSamplerBuilderGetLodBias", builder, 0);
    s.max_anisotropy = float_result(c, "nvnSamplerBuilderGetMaxAnisotropy", builder, 1);
    return s;
}

struct Sampler : Object {
    static constexpr uint64_t kLookups = 16;
    render::SamplerDesc desc;
};

// An NVNsampler's bytes are what it samples with, as the driver's are: agl's sampler table finds a sampler it has
// registered by a hash of bytes 8 to 0x60 and nvnSamplerCompare, and registers it again in a free slot when that
// misses. So the same state is the same object (its id, in the tag's second word) and the same bytes after the tag
// (the state's words, then zeros), whatever the struct held before; else every sampler made again (some 140 a
// frame) took a new slot, the slots went round in a few frames, and a slot a material still drew with was given to
// another sampler (the environment's mip-level sampler: the scene lost its ambient light for a while).
constexpr uint64_t kSamplerBytes = 0x60, kSamplerTag = 16;
using SamplerWords = std::array<uint32_t, 16>;
SamplerWords sampler_words(const render::SamplerDesc& d) {
    const auto bits = [](float f) { return std::bit_cast<uint32_t>(f); };
    return {d.min_filter, d.mag_filter, d.wrap_s, d.wrap_t, d.wrap_r, d.compare_mode, d.compare_func, d.reduction,
            bits(d.min_lod), bits(d.max_lod), bits(d.lod_bias), bits(d.max_anisotropy), bits(d.border[0]),
            bits(d.border[1]), bits(d.border[2]), bits(d.border[3])};
}
std::mutex g_sampler_ids_lock;
std::map<SamplerWords, uint64_t> g_sampler_ids;  // -> the object with that state

void SamplerInitialize(CPU& c) {  // NVNboolean (NVNsampler*, const NVNsamplerBuilder*)
    struct Made {
        SamplerWords words{};
        uint64_t id = 0;
    };
    const uint64_t object = c.x[0];
    static_assert(kSamplerTag + sizeof(SamplerWords) <= kSamplerBytes);
    const auto write = [object](const Made& m) {
        write_tag(object, m.id);
        std::array<uint8_t, kSamplerBytes - kSamplerTag> bytes{};
        std::memcpy(bytes.data(), m.words.data(), sizeof m.words);
        std::memcpy(reinterpret_cast<void*>(object + kSamplerTag), bytes.data(), bytes.size());
    };
    thread_local Remade<0x60, Made, 64> remade;
    bool known = false;  // (a state's object stays for good: no generation)
    auto& last = remade.find(c.x[1], 0, &known);
    if (known) {
        write(last.made);
        c.x[0] = 1;
        return;
    }
    const render::SamplerDesc desc = read_sampler_builder(c, c.x[1]);
    const SamplerWords words = sampler_words(desc);
    Made made{words, 0};
    {
        std::lock_guard lk(g_sampler_ids_lock);
        const auto it = g_sampler_ids.find(words);
        if (it != g_sampler_ids.end() && get<Sampler>(it->second)) {
            made.id = it->second;
        } else {
            Sampler s;
            s.desc = desc;
            const uint64_t id = made.id = tag_object(object);
            make<Sampler>(id, std::move(s));
            g_sampler_ids[words] = id;
        }
    }
    write(made);
    remade.keep(last, made);
    c.x[0] = 1;
}

// One object stands for every sampler with its state (copies of the struct carry its id too), so finalizing one of
// them frees nothing; there are as many objects as states the game uses.
void SamplerFinalize(CPU&) {}

render::SamplerDesc sampler_desc(uint64_t guest) {
    const auto* s = get<Sampler>(object_id(guest));
    return s ? s->desc : render::SamplerDesc{};
}

bool same(const render::SamplerDesc& a, const render::SamplerDesc& b) {
    return a.min_filter == b.min_filter && a.mag_filter == b.mag_filter && a.wrap_s == b.wrap_s &&
           a.wrap_t == b.wrap_t && a.wrap_r == b.wrap_r && a.compare_mode == b.compare_mode &&
           a.compare_func == b.compare_func && a.reduction == b.reduction && a.min_lod == b.min_lod &&
           a.max_lod == b.max_lod && a.lod_bias == b.lod_bias && a.max_anisotropy == b.max_anisotropy &&
           std::equal(a.border, a.border + 4, b.border);
}

void SamplerCompare(CPU& c) {  // NVNboolean (const NVNsampler*, const NVNsampler*)
    const auto* a = get<Sampler>(object_id(c.x[0]));
    const auto* b = get<Sampler>(object_id(c.x[1]));
    c.x[0] = a && b ? same(a->desc, b->desc) : a == b;
}

// The sampler's own getters, from what it was made with.
void SamplerGetMinMagFilter(CPU& c) {  // (const NVNsampler*, NVNminFilter*, NVNmagFilter*)
    const auto s = sampler_desc(c.x[0]);
    if (c.x[1]) st<uint32_t>(c.x[1], s.min_filter);
    if (c.x[2]) st<uint32_t>(c.x[2], s.mag_filter);
}
void SamplerGetWrapMode(CPU& c) {  // (const NVNsampler*, NVNwrapMode* s, t, r)
    const auto s = sampler_desc(c.x[0]);
    const uint32_t wrap[3]{s.wrap_s, s.wrap_t, s.wrap_r};
    for (int k = 0; k < 3; k++)
        if (c.x[1 + k]) st<uint32_t>(c.x[1 + k], wrap[k]);
}
void SamplerGetLodClamp(CPU& c) {  // (const NVNsampler*, float* min, float* max)
    const auto s = sampler_desc(c.x[0]);
    if (c.x[1]) st<float>(c.x[1], s.min_lod);
    if (c.x[2]) st<float>(c.x[2], s.max_lod);
}
void SamplerGetLodBias(CPU& c) { c.v[0].f32[0] = sampler_desc(c.x[0]).lod_bias; }
void SamplerGetMaxAnisotropy(CPU& c) { c.v[0].f32[0] = sampler_desc(c.x[0]).max_anisotropy; }
void SamplerGetReductionFilter(CPU& c) { c.x[0] = sampler_desc(c.x[0]).reduction; }
void SamplerGetCompare(CPU& c) {  // (const NVNsampler*, NVNcompareMode*, NVNcompareFunc*)
    const auto s = sampler_desc(c.x[0]);
    if (c.x[1]) st<uint32_t>(c.x[1], s.compare_mode);
    if (c.x[2]) st<uint32_t>(c.x[2], s.compare_func);
}
void SamplerGetBorderColor(CPU& c) {  // (const NVNsampler*, float* rgba)
    const auto s = sampler_desc(c.x[0]);
    if (c.x[1])
        for (int k = 0; k < 4; k++) st<float>(c.x[1] + 4 * k, s.border[k]);
}

void SamplerPoolRegisterSampler(CPU& c) {  // (NVNsamplerPool*, int id, const NVNsampler*)
    render::register_sampler(c.x[0], uint32_t(c.x[1]), sampler_desc(c.x[2]));
}

void SamplerPoolRegisterSamplerBuilder(CPU& c) {  // (NVNsamplerPool*, int id, const NVNsamplerBuilder*)
    const uint64_t pool = c.x[0];
    const uint32_t id = uint32_t(c.x[1]);
    render::register_sampler(pool, id, read_sampler_builder(c, c.x[2]));
}

void SetDebugLabel(CPU&) {}

}  // namespace

render::TextureView read_view(CPU& c, uint64_t view, bool* swizzled) {
    render::TextureView v;
    if (!view) return v;
    // Its first 32 bytes hold all that the driver's getters below read: the same ones again (a frame binds the same targets as the one before)
    // need no calls into the driver.
    struct Read {
        render::TextureView view;
        bool swizzled = false;
    };
    thread_local Remade<0x20, Read, 64> remade;
    bool known = false;
    auto& last = remade.find(view, 0, &known);
    if (known) {
        if (swizzled) *swizzled = last.made.swizzled;
        return last.made.view;
    }
    const uint64_t tmp = scratch(16);
    // Each getter returns whether the view sets that property.
    if (driver(c, "nvnTextureViewGetLevels", {view, tmp, tmp + 4}) & 1)
        v.base_level = ld<uint32_t>(tmp), v.levels = ld<uint32_t>(tmp + 4);
    if (driver(c, "nvnTextureViewGetLayers", {view, tmp, tmp + 4}) & 1)
        v.base_layer = ld<uint32_t>(tmp), v.layers = ld<uint32_t>(tmp + 4);
    const bool sets_swizzle = driver(c, "nvnTextureViewGetSwizzle", {view, tmp, tmp + 4, tmp + 8, tmp + 12}) & 1;
    if (swizzled) *swizzled = sets_swizzle;
    if (sets_swizzle)
        for (int k = 0; k < 4; k++) v.swizzle[k] = uint8_t(std::min<uint32_t>(ld<uint32_t>(tmp + 4 * k), 5));
    if (driver(c, "nvnTextureViewGetFormat", {view, tmp}) & 1) v.nvn_format = ld<uint32_t>(tmp);
    remade.keep(last, {v, sets_swizzle});
    return v;
}

void window_textures(std::span<const uint64_t> textures) {
    const std::lock_guard texture_lock(g_texture_keys_lock);
    const std::unique_lock lock(objects_lock());
    for (uint64_t guest : textures)
        if (auto* t = find_texture(guest)) {
            log("nvn: window texture %llx: format %#x %ux%u flags %x", static_cast<unsigned long long>(guest),
                t->layout.format, t->layout.width, t->layout.height, t->flags);
            t->window = true;
            const auto* pool = find_pool(t->pool);
            render::create_texture(guest, texture_desc(*t, pool ? pool->flags : 0));
        }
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
NX_HLE("nvnBufferMap", buffer_word<3>);
NX_HLE("nvnBufferGetAddress", buffer_word<2>);
NX_HLE("nvnBufferGetSize", buffer_word<5>);
NX_HLE("nvnBufferGetMemoryPool", buffer_get<&Buffer::pool>);
NX_HLE("nvnBufferGetMemoryOffset", buffer_get<&Buffer::offset>);
NX_HLE("nvnBufferFlushMappedRange", BufferFlushMappedRange);
NX_HLE("nvnBufferInvalidateMappedRange", BufferInvalidateMappedRange);
NX_HLE("nvnTextureInitialize", TextureInitialize);
NX_HLE("nvnTextureFinalize", TextureFinalize);
NX_HLE("nvnTextureWriteTexels", TextureWriteTexels<false>);
NX_HLE("nvnTextureWriteTexelsStrided", TextureWriteTexels<true>);
NX_HLE("nvnTextureReadTexels", TextureReadTexels<false>);
NX_HLE("nvnTextureReadTexelsStrided", TextureReadTexels<true>);
NX_HLE("nvnTextureFlushTexels", TextureFlushTexels);
NX_HLE("nvnTextureInvalidateTexels", TextureInvalidateTexels);
NX_HLE("nvnTextureCompare", TextureCompare);
NX_HLE("nvnTextureGetSwizzle", TextureGetSwizzle);
NX_HLE("nvnTextureGetStorageClass", [](CPU& c) { c.x[0] = 0; });  // (as the builder's: nvn_texture_layout.cpp)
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
NX_HLE("nvnSamplerPoolRegisterSampler", SamplerPoolRegisterSampler);
NX_HLE("nvnSamplerPoolRegisterSamplerBuilder", SamplerPoolRegisterSamplerBuilder);
NX_HLE("nvnSamplerPoolGetMemoryPool", DescriptorPoolGetMemoryPool);
NX_HLE("nvnTexturePoolGetMemoryPool", DescriptorPoolGetMemoryPool);
NX_HLE("nvnSamplerPoolGetMemoryOffset", DescriptorPoolGetMemoryOffset);
NX_HLE("nvnTexturePoolGetMemoryOffset", DescriptorPoolGetMemoryOffset);
NX_HLE("nvnSamplerPoolGetSize", DescriptorPoolGetSize);
NX_HLE("nvnTexturePoolGetSize", DescriptorPoolGetSize);
NX_HLE("nvnSamplerInitialize", SamplerInitialize);
NX_HLE("nvnSamplerFinalize", SamplerFinalize);
NX_HLE("nvnSamplerCompare", SamplerCompare);
NX_HLE("nvnSamplerGetMinMagFilter", SamplerGetMinMagFilter);
NX_HLE("nvnSamplerGetWrapMode", SamplerGetWrapMode);
NX_HLE("nvnSamplerGetLodClamp", SamplerGetLodClamp);
NX_HLE("nvnSamplerGetLodBias", SamplerGetLodBias);
NX_HLE("nvnSamplerGetMaxAnisotropy", SamplerGetMaxAnisotropy);
NX_HLE("nvnSamplerGetReductionFilter", SamplerGetReductionFilter);
NX_HLE("nvnSamplerGetCompare", SamplerGetCompare);
NX_HLE("nvnSamplerGetBorderColor", SamplerGetBorderColor);
NX_HLE("nvnSamplerSetDebugLabel", SetDebugLabel);
NX_HLE("nvnMemoryPoolSetDebugLabel", SetDebugLabel);
NX_HLE("nvnBufferSetDebugLabel", SetDebugLabel);
NX_HLE("nvnDeviceGetTextureHandle", DeviceGetTextureHandle);
NX_HLE("nvnDeviceGetTexelFetchHandle", DeviceGetTexelFetchHandle);
NX_HLE("nvnDeviceGetImageHandle", DeviceGetTexelFetchHandle);

}  // namespace nx::nvn
