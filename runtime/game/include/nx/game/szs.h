// The game's packed files (SZS: "Yaz0" and its data), unpacked by the runtime in place of sead's two decoders
// (docs/engine-map.md, section 2): everything a course loads goes through them.
//
// The data: a byte of eight flags, the highest first, then what each stands for: 1 a byte as it is, 0 a copy of
// what was unpacked before: two bytes (the length less 2 in the top four bits, the distance less 1 in the rest), and
// with a length of 0 there a third byte (the length less 18).
#pragma once

#include <cstddef>
#include <cstdint>

namespace nx::game::szs {

// decodeSZSNxAsm64_(void* to, const void* from): a whole file, its header first. Returns the size unpacked. (What a
// damaged file says beyond its size is left out; the game's own writes on.)
uint32_t decode(uint8_t* to, const uint8_t* from);
uint32_t unpacked_size(const uint8_t* from);

// sead::SZSDecompressor::DecompContext: where streamDecomp is, between the pieces it is given.
struct Context {
    uint8_t* to;
    int32_t left;       // bytes still to unpack
    int32_t limit;      // > 0: unpack that many only
    uint8_t mask;       // the next flag's bit (0: a new byte of flags)
    uint8_t flags;
    uint8_t high;       // a copy's first byte
    int32_t step;       // of a copy: 0 none begun, 1 its first byte read, 2 the length's byte still to come
    uint16_t distance;  // of a copy at step 2
    uint8_t header;     // bytes of the header still to come
};
static_assert(sizeof(Context) == 0x20 && offsetof(Context, mask) == 0x10 && offsetof(Context, step) == 0x14 &&
              offsetof(Context, distance) == 0x18 && offsetof(Context, header) == 0x1a);

// streamDecomp once the header is read: what is left to unpack (0: done), -1 (more data after the end than padding)
// or -2 (a copy past the end).
int32_t stream(Context& c, const uint8_t* from, uint32_t size);

}  // namespace nx::game::szs
