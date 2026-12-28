// Textures the card can't sample (BCn on many phones, ASTC on a PC) decoded before a draw first needs them: a course's
// come in by the dozen, each made a while before it is drawn, and decoding them at the draw held the picture up.
//
// A thread below the game's own takes them in the order they are made. The game may still change a texture's memory
// afterwards, so what was decoded counts only if the memory reads the same at the draw (a hash, some twenty times
// faster than decoding); else the renderer decodes as it always did. Textures the card samples as they are aren't
// taken: laying one out costs about as much as making sure would.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "nx/render/render.hpp"
#include "texture_data.hpp"

namespace nx::render::detail {

class TextureAhead {
public:
    static constexpr size_t kMostBytes = size_t{64} << 20;  // retained output, ready or queued for reuse
    struct Counts {
        uint64_t decoded = 0, used = 0, changed = 0, late = 0;  // late: still to be decoded at the draw
        size_t ready = 0;
    };

    // Any thread. A texture made, or written to anew: `desc` as create_texture's.
    void want(TextureId id, const TextureDesc& desc);
    void written(TextureId id);  // (one not known here: nothing)
    void written(std::span<const TextureId> ids);
    void forget(TextureId id);
    // The renderer, at the first draw: true with the texels in `out` if they were decoded and are still the memory's.
    bool take(TextureId id, const TextureDesc& desc, LinearData& out);
    // The guest is about to give [memory, memory + size) back to the system: nothing here reads it once this returns. What
    // lies elsewhere goes on. (The caller may hold the kernel's lock: it waits only for a texture that lies in there.)
    void leave_memory(const uint8_t* memory, uint64_t size);
    void leave_memory(std::span<const MemoryRange> ranges);  // sorted and coalesced
    void wait_idle();  // (tests)
    Counts counts() const;

private:
    friend struct TextureAheadTest;
    using Fingerprint = uint64_t (*)(const TextureSourceCheck&, const uint8_t*);
    using Queue = std::list<TextureId>;
    struct Entry {
        TextureDesc desc;
        HostFormat format;
        std::optional<Queue::iterator> queued;
        uint64_t turn = 0;  // which wish for it this is: a later one makes the earlier's result nothing
        std::optional<Queue::iterator> ready;
        TextureSourceCheck source;
        LinearData data;
    };
    using Entries = std::unordered_map<TextureId, Entry>;
    void work();
    void unlink_ready(Entry& e);  // (locked)
    LinearData take_data(Entry& e);
    void drop(Entry& e);
    Entries::iterator erase(Entries::iterator e);
    void enqueue(TextureId id, Entry& e);
    void cancel(Entry& e);
    bool finish_read(TextureId id, uint64_t turn);
    bool take(TextureId id, const TextureDesc& desc, LinearData& out, Fingerprint fingerprint);

    mutable std::mutex mutex_;
    std::condition_variable wake_, idle_;
    Entries entries_;
    std::atomic<bool> tracked_{false};  // empty tables let common native-texture operations bypass the mutex
    Queue queue_;  // at most one job queued per texture
    Queue decoding_;  // the worker's one node until its decode finishes
    Queue held_;   // exactly the ready entries, the oldest first
    size_t bytes_ = 0;  // output storage still owned by entries
    uint64_t turns_ = 0;
    bool started_ = false, refused_ = false, busy_ = false;
    TextureDesc reading_;  // the worker's source until its snapshot is ready
    const TextureDesc* checking_ = nullptr;  // the renderer's one in-progress fingerprint
    Counts counts_;
};

// The program's one, kept to its end (its thread sleeps on it).
TextureAhead& texture_ahead();

}  // namespace nx::render::detail
