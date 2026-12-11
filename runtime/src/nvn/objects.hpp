#pragma once
// The NVN objects the host keeps, keyed by the guest object's address (the NVNtexture*, NVNwindow*, ...). An object
// is made by its Initialize (a second Initialize replaces it) and goes at its Finalize. The game uses an object only
// between the two, so a pointer from get<T> stays good while the game uses that object.
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

#include "nvn.hpp"

namespace nx::nvn {

struct Object {
    virtual ~Object() = default;
};

std::shared_mutex& objects_lock();
std::map<uint64_t, std::unique_ptr<Object>>& objects();  // under objects_lock

template <class T>
T* get(uint64_t guest) {
    std::shared_lock lk(objects_lock());
    const auto it = objects().find(guest);
    return it == objects().end() ? nullptr : dynamic_cast<T*>(it->second.get());
}

template <class T>
T& make(uint64_t guest) {
    auto object = std::make_unique<T>();
    T& ref = *object;
    std::unique_lock lk(objects_lock());
    objects()[guest] = std::move(object);
    return ref;
}

void destroy(uint64_t guest);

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
    uint64_t memory = 0;  // host (= guest) address; 0 for a virtual pool
    uint64_t size = 0, gpu = 0;
    uint32_t flags = 0;
    struct Mapping {
        uint64_t physical = 0, physical_offset = 0, size = 0;  // the physical NVNmemoryPool*
    };
    std::map<uint64_t, Mapping> mappings;  // virtual pools: virtual offset -> mapping (under objects_lock)
};

// The host address of `offset` in a pool (through its mappings for a virtual pool); 0 when unmapped.
uint64_t pool_host(uint64_t pool, uint64_t offset);
// The pool holding GPU address `gpu`, and the offset in it.
MemoryPool* pool_at_gpu(uint64_t gpu, uint64_t* offset);

struct Texture : Object {
    TextureLayout layout;
    uint32_t flags = 0;
    uint64_t pool = 0, offset = 0;  // the NVNmemoryPool* and the offset in it
    uint64_t memory = 0, gpu = 0;
};

// A window's textures: announced to the renderer again as window textures.
void window_textures(std::span<const uint64_t> textures);

}  // namespace nx::nvn
