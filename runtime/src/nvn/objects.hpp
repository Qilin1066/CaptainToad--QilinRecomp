#pragma once
// The NVN objects the host keeps, keyed by the guest object's address (the NVNtexture*, NVNwindow*, ...). An object
// is made by its Initialize (a second Initialize replaces it) and goes at its Finalize. The game uses an object only
// between the two, so a pointer from get<T> stays good while the game uses that object.
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

#include <nx/render/render.hpp>

#include "nvn.hpp"

namespace nx::nvn {

// The object types derive from Object directly and are final in use, so an object's type is known exactly: make
// records it, and as<T> checks it with one compare. (dynamic_cast compares type names with strcmp in this build's C++
// library: walking every object with it took 60-80 ms of the game thread when a pool went.)
// A type's tag also counts how often an object of the type was made or destroyed (moved on under objects_lock, held
// exclusively): what a thread remembers of all the pools, say, is good while it stands.
struct TypeTag {
    std::atomic<uint64_t> generation{0};
};
template <class T>
TypeTag* type_tag() {
    static TypeTag tag;
    return &tag;
}
struct Object {
    // How many lookups of the type a thread remembers (get; a power of two): more for what is asked for in turns.
    // Above 16 they are made at the thread's first lookup, not with every thread.
    static constexpr uint64_t kLookups = 1;
    virtual ~Object() = default;
    TypeTag* type = nullptr;  // type_tag<T>() of what make made
};

template <class T>
T* as(Object* o) {
    return o && o->type == type_tag<T>() ? static_cast<T*>(o) : nullptr;
}
template <class T>
const T* as(const Object* o) {
    return o && o->type == type_tag<T>() ? static_cast<const T*>(o) : nullptr;
}

// How often an object was made or destroyed at an address (addresses that share a count only look again more often;
// moved on as the types' counts are): what a thread remembers of the address is good while it stands. One count for
// all was moved on by the few buffers and samplers made in each frame, and everything was looked up again.
inline uint64_t mixed(uint64_t guest) { return (guest >> 3) * 0x9e3779b97f4a7c15ull; }
inline std::atomic<uint64_t>& made_at(uint64_t guest) {
    static std::array<std::atomic<uint64_t>, 512> counts{};
    return counts[mixed(guest) >> 55];
}

std::shared_mutex& objects_lock();
std::map<uint64_t, std::unique_ptr<Object>>& objects();  // under objects_lock
// The textures in each memory pool (under objects_lock), kept by make and destroy: what a pool's finalize and its
// flushes look at.
struct PoolTexture {
    uint64_t guest = 0, render = 0, offset = 0, size = 0;  // Texel bytes, for overlap with a write.
    uint64_t layout_size = 0;  // Including trailing padding that can affect the available backing size.
    uint64_t last_in_prefix = 0;  // Furthest texel byte in the offset-sorted prefix.
};
const std::vector<PoolTexture>* pool_textures(uint64_t pool);
// make and destroy (objects_lock held exclusively): `old` leaves the map at `guest`, `now` (or nothing) takes its place.
void objects_replaced(uint64_t guest, const Object* old, const Object* now);

// Each thread remembers its last lookups of each type: the game calls in with the same command buffer many times in a
// row and with every model's buffers in turn, and a hit costs no lock, map walk or cast. An object made or destroyed at
// the address since makes it look again.
template <class T>
T* get(uint64_t guest) {
    struct Last {
        uint64_t guest = 0, generation = ~uint64_t{0};
        T* object = nullptr;
    };
    static_assert(T::kLookups && !(T::kLookups & (T::kLookups - 1)));
    using Kept = std::array<Last, T::kLookups>;
    thread_local std::conditional_t<(T::kLookups > 16), std::unique_ptr<Kept>, Kept> store;
    Kept* kept;
    if constexpr (T::kLookups > 16) {
        if (!store) store = std::make_unique<Kept>();
        kept = store.get();
    } else {
        kept = &store;
    }
    std::atomic<uint64_t>& made = made_at(guest);
    const uint64_t generation = made.load(std::memory_order_acquire);
    // Four places for an address: with one, a third of a course's lookups found another buffer's there.
    constexpr uint64_t kWays = T::kLookups >= 16 ? 4 : 1;
    Last* const places = &(*kept)[(mixed(guest) >> 40) & (T::kLookups - kWays)];
    for (uint64_t k = 0; k < kWays; ++k)
        if (places[k].guest == guest && places[k].generation == generation) return places[k].object;
    std::shared_lock lk(objects_lock());
    const auto it = objects().find(guest);
    T* const object = it == objects().end() ? nullptr : as<T>(it->second.get());
    for (uint64_t k = kWays - 1; k; --k) places[k] = places[k - 1];  // (the newest first: the oldest goes)
    places[0] = {guest, made.load(std::memory_order_relaxed), object};  // (stable under the lock)
    return object;
}

// `init` (a whole object, say) is what the new one is made from: it is complete before other threads can see it. A
// field filled in after make returns is written while another thread may read the object (MemoryPoolFinalize and
// MemoryPoolFlushMappedRange walk every texture's pool and offset from other threads).
template <class T, class... Init>
T& make(uint64_t guest, Init&&... init) {
    auto object = std::make_unique<T>(std::forward<Init>(init)...);
    object->type = type_tag<T>();
    T& ref = *object;
    std::unique_ptr<Object> old;  // destroyed outside the lock
    std::unique_lock lk(objects_lock());
    std::unique_ptr<Object>& slot = objects()[guest];
    objects_replaced(guest, slot.get(), &ref);
    old = std::move(slot);
    slot = std::move(object);
    if (old && old->type != ref.type) old->type->generation.fetch_add(1, std::memory_order_release);
    ref.type->generation.fetch_add(1, std::memory_order_release);
    made_at(guest).fetch_add(1, std::memory_order_release);
    return ref;
}

void destroy(uint64_t guest);

// The game copies some NVN objects by value (a texture made in a stack temporary, then stored where it's used), so
// an object's address is not its identity. Textures and samplers carry an id in their struct's first two words
// (a magic word, then the id; the struct is opaque to the game and ours to fill), and the objects map and the
// renderer key them by that id. tag_object: a new id, written into the struct. object_id: the id a struct carries
// (a copy's too), or its address without one. Textures take ids derived from their memory and shape instead
// (nvn_objects.cpp), so they are the same from run to run.
uint64_t tag_object(uint64_t guest);
// Textures known by their memory and shape (TOAD_VK_MEMSTATS).
size_t texture_key_count();
// NVN buffers in use, and the places made for them (TOAD_VK_MEMSTATS): those a game leaves behind stay in use.
struct BufferCounts {
    size_t used = 0, places = 0;
};
BufferCounts buffer_counts();
// Another object is made where a buffer's struct may have been left: no buffer is found there any more (copies stay).
void forget_buffer(uint64_t guest);
uint64_t object_id(uint64_t guest);
// A memory pool is gone: the command lists recorded into its memory go too (nvn_queue.cpp).
void forget_command_memory(uint64_t gpu, uint64_t size);
// GPU addresses given to memory pools so far (TOAD_VK_MEMSTATS).
uint64_t gpu_addresses_given();
uint64_t presents_so_far();  // (nvn_queue.cpp)

template <class T>
T ld(uint64_t addr) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof v);
    return v;
}
template <class T>
void st(uint64_t addr, T v) {
    std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof v);
}

struct MemoryPool : Object {
    static constexpr uint64_t kLookups = 16;  // (one alone was another pool's most times)
    uint64_t memory = 0;  // host (= guest) address; 0 for a virtual pool
    uint64_t size = 0, gpu = 0;
    uint64_t lifetime = 0;
    uint32_t flags = 0;
    struct Mapping {
        uint64_t physical = 0, physical_lifetime = 0, physical_offset = 0, size = 0;  // the physical NVNmemoryPool*
    };
    std::map<uint64_t, Mapping> mappings;  // virtual pools: virtual offset -> mapping (under objects_lock)
};

// The pool holding GPU address `gpu`, and the offset in it.
MemoryPool* pool_at_gpu(uint64_t gpu, uint64_t* offset);
// The host address of GPU address `gpu` (0 when unmapped), and up to `limit` contiguous host bytes.
uint64_t gpu_host(uint64_t gpu, uint64_t* available = nullptr, uint64_t limit = UINT64_MAX);

struct Texture : Object {
    static constexpr uint64_t kLookups = 64;  // the render targets of every pass, and what samples them
    TextureLayout layout;
    uint32_t flags = 0;
    uint64_t pool = 0, offset = 0;  // the NVNmemoryPool* and the offset in it
    uint64_t memory = 0, gpu = 0;
    uint64_t backed_size = 0;  // Contiguous host storage, capped to the texture's allocation size.
    uint64_t backing_lifetime = 0;
    bool virtual_pool = false;
    bool window = false;
    std::array<uint8_t, 4> swizzle{2, 3, 4, 5};  // what a view that sets none reads each channel as (NVNtextureSwizzle)
    uint64_t render = 0;  // the renderer's texture: its own id, or another's over the same memory and shape
};
// The renderer's texture for an NVNtexture* (or a texture id): what commands name.
uint64_t render_texture(uint64_t guest);

// A window's textures: announced to the renderer again as window textures.
void window_textures(std::span<const uint64_t> textures);

// An NVNtextureView, read through the driver's getters; a null view gives the defaults.
// `swizzled`: whether the view sets the channels itself (else the texture's own apply).
render::TextureView read_view(CPU& c, uint64_t view, bool* swizzled = nullptr);

// nvnCommandBufferReportCounter: a counter report, written when the list is submitted.
void record_counter(uint64_t command_buffer, render::CounterReport report);

// TOAD_NVN_STATS=1: the commands recorded and the programs' stages, logged at the power-of-two presents.
void stat_program(uint32_t stages, uint32_t translated);
// SetStencilRef / ValueMask / Mask: the command buffer keeps both faces' values (faces: bit 0 front, bit 1 back),
// sets `field` of the faces given and records both.
void record_stencil(uint64_t command_buffer, uint32_t faces, uint32_t render::StencilValues::* field, uint32_t value);

}  // namespace nx::nvn
