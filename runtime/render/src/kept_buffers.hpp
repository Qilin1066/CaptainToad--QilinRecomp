#pragma once
// Vertices, indices and constants the game never writes again: its models, four fifths of what the draws read. Copied
// from its memory every frame they cost a memcpy, and the GPU a read across the bus; kept, both are saved. What has been
// written since is told by the processor (qilin/rt/page_watch.hpp), so nothing stale is ever drawn.
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "memory_pool.hpp"

namespace nx::render::detail {

struct KeptBuffer {
    enum class State : uint8_t {
        fresh,    // its pages are to be watched from its next use on
        watched,  // for a few frames: is it written?
        queued,   // it wasn't: to the graphics card at the next command buffer's start
        kept,     // in `buffer`
        lively,   // written too often: copied each frame, looked at again in a while
    };
    State state = State::fresh;
    uint8_t writes = 0;     // seen, in a row of being watched again
    uint64_t size = 0;      // of the guest's bytes
    uint64_t stamp = 0;     // page_watch's
    uint64_t seen = 0;      // page_watch_writes when the stamp was last right
    uint64_t since = 0;     // watched from, or lively until (presents)
    uint64_t used = 0;      // last (presents)
    PoolBuffer buffer;
};

struct KeptBuffers {
    uintptr_t from = 0, to = 0;  // the guest's memory; nothing is kept while it is empty
    std::unordered_map<const uint8_t*, KeptBuffer> buffers;  // by where the guest has them
    std::vector<const uint8_t*> queued;
    VkDeviceSize bytes = 0;  // on the card
    uint64_t swept = 0;      // the present of the last look for unused ones
    uint64_t count = 0;      // on the card
};

}  // namespace nx::render::detail
