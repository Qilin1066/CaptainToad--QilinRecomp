#pragma once
// NVN on the host: the game's graphics API, implemented at the API level.
//
// The game links one NVN symbol, nvnBootstrapLoader, and gets every other function by name through
// nvnDeviceGetProcAddress. Three kinds of procs:
//   - builders and state objects (plain structs the driver fills and reads): the SDK's own NVN driver serves them,
//     recompiled in sdk, so their layout and the sizes it computes are exactly the real ones;
//   - objects that do work (device, memory pools, textures, queues, command buffers, windows): host functions
//     (NX_HLE with the NVN name), keyed by the guest object's address;
//   - anything not done yet: a tracing stub that records the call (<data>/nvn_trace.txt) and returns a neutral
//     value.
#include <cstdint>
#include <initializer_list>

#include <nx/runtime.h>

namespace nx::nvn {

// The SDK driver's implementation of a proc (0 if it has none).
uint64_t real_proc(CPU& c, const char* name);

// Calls guest function `fn` with integer arguments; returns x0. The caller's registers are restored afterwards.
uint64_t guest_call(CPU& c, uint64_t fn, std::initializer_list<uint64_t> args);

// real_proc for a name that is a string literal: found by where the text lies, without a look-up by its letters under
// a lock. The recorder asks for the same few dozen getters thousands of times a frame.
uint64_t literal_proc(CPU& c, const char* literal);

// The SDK driver's getter or setter `name` on a builder or state object.
inline uint64_t driver(CPU& c, const char* name, std::initializer_list<uint64_t> args) {
    const uint64_t fn = literal_proc(c, name);
    if (!fn) fatal("NVN driver procedure %s not found", name);
    return guest_call(c, fn, args);
}

// Guest memory for out-parameters of driver calls, private to the calling thread.
uint64_t scratch(size_t size);

// An NVNformat's block: texels across and down, and bytes (1x1x4 when the driver's format table is not found).
struct FormatBlock {
    uint32_t width = 1, height = 1, bytes = 4;
};
FormatBlock format_block(uint32_t format);

// A texture builder's storage, as the real driver lays it out.
struct TextureLayout {
    uint32_t format = 0, target = 0, width = 1, height = 1, depth = 1, levels = 1, samples = 1;
    uint32_t stride = 0;             // linear textures: bytes per row; 0: block linear
    uint32_t block_height_log2 = 0;  // block linear, level 0: GOBs per block
    bool custom_block_height = false;
    uint64_t size = 0, alignment = 512;
    uint64_t used_size = 0;  // Bytes through the last subresource, excluding final allocation padding.
};
TextureLayout texture_layout(CPU& c, uint64_t builder);

// The shader pack opened now (before the game boots), so the renderer can build last run's pipelines early.
void preload_shaders();

// One line in the NVN trace (<data>/nvn_trace.txt).
void trace_line(const char* line);

}  // namespace nx::nvn
