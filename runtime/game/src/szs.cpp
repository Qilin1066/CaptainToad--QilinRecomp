// Unpacking the game's files (szs.h).
#include "nx/game/szs.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace nx::game::szs {

namespace {

constexpr uint32_t kLongest = 0xFF + 0x12;
// One byte of flags unpacks so much at most, and takes so much. Twice the first is asked for: then as much data follows
// as is read ahead.
constexpr uint32_t kGroupOut = 2 * 8 * kLongest;
constexpr uint32_t kGroupIn = 1 + 8 * 3 + 8;

// `n` bytes from `distance` before `to`, which may overlap them. Nothing is written past to + n.
void copy(uint8_t* to, size_t distance, size_t n) {
    const uint8_t* from = to - distance;
    if (distance >= n) std::memcpy(to, from, n);
    else if (distance == 1) std::memset(to, *from, n);
    else
        for (size_t k = 0; k < n; ++k) to[k] = from[k];
}

// The same with up to 15 bytes written after it.
void copy_ahead(uint8_t* to, size_t distance, size_t n) {
    const uint8_t* from = to - distance;
    if (distance >= 16) {
        std::memcpy(to, from, 16);
        for (size_t k = 16; k < n; k += 16) std::memcpy(to + k, from + k, 16);
    } else if (distance >= 8) {
        for (size_t k = 0; k < n; k += 8) std::memcpy(to + k, from + k, 8);
    } else if (distance == 1) {
        std::memset(to, *from, n);
    } else {
        for (size_t k = 0; k < n; ++k) to[k] = from[k];
    }
}

// All that one byte of flags stands for: with kGroupIn bytes to read and kGroupOut to write.
void group(uint8_t*& to_, const uint8_t*& from_) {
    uint8_t* to = to_;
    const uint8_t* from = from_;
    uint32_t flags = uint32_t(*from++) << 24;
    for (int bits = 8;;) {
        // The bytes as they are up to the next copy, all at once.
        const int run = std::min(std::countl_one(flags), bits);
        std::memcpy(to, from, 8);
        to += run, from += run;
        if ((bits -= run + 1) < 0) break;
        flags <<= run + 1;
        const uint32_t high = from[0], low = from[1];
        from += 2;
        const uint32_t n = high >> 4 ? (high >> 4) + 2 : *from++ + 0x12u;
        copy_ahead(to, ((high & 0xF) << 8 | low) + 1, n);
        to += n;
        if (!bits) break;
    }
    to_ = to, from_ = from;
}

}  // namespace

uint32_t unpacked_size(const uint8_t* from) {
    return uint32_t(from[4]) << 24 | uint32_t(from[5]) << 16 | uint32_t(from[6]) << 8 | from[7];
}

uint32_t decode(uint8_t* to, const uint8_t* from) {
    const uint32_t size = unpacked_size(from);
    uint8_t* const end = to + size;
    from += 16;
    while (size_t(end - to) >= kGroupOut) group(to, from);
    uint32_t flags = 0, mask = 0;
    while (to != end) {
        if (!mask) flags = *from++, mask = 0x80;
        if (flags & mask) {
            *to++ = *from++;
        } else {
            const uint32_t high = from[0], low = from[1];
            from += 2;
            uint32_t n = high >> 4 ? (high >> 4) + 2 : *from++ + 0x12u;
            n = uint32_t(std::min<size_t>(n, size_t(end - to)));
            copy(to, ((high & 0xF) << 8 | low) + 1, n);
            to += n;
        }
        mask >>= 1;
    }
    return size;
}

int32_t stream(Context& c, const uint8_t* from, uint32_t size) {
    uint8_t* to = c.to;
    int32_t left = c.left, step = c.step;
    uint32_t mask = c.mask, flags = c.flags, high = c.high, distance = c.distance;
    while (left > 0 && size) {
        if (step) {
            uint32_t n = 0;
            if (step == 1) {
                distance = ((high & 0xF) << 8 | *from) + 1;
                n = high >> 4 ? (high >> 4) + 2 : 0;
            } else {
                n = *from + 0x12u;
            }
            ++from, --size;
            if (!n) {
                step = 2;
                continue;
            }
            if (n > uint32_t(left)) {
                if (!c.limit) return -2;
                n = uint32_t(left);
            }
            copy(to, distance, n);
            to += n, left -= int32_t(n), step = 0;
            continue;
        }
        if (!mask) {
            while (uint32_t(left) >= kGroupOut && size >= kGroupIn) {
                const uint8_t* const before = from;
                uint8_t* const begun = to;
                group(to, from);
                size -= uint32_t(from - before), left -= int32_t(to - begun);
            }
            if (!size) break;
            flags = *from++, mask = 0x80;
            if (!--size) break;
        }
        const uint32_t byte = *from++;
        --size;
        if (flags & mask) *to++ = uint8_t(byte), --left;
        else high = byte, step = 1;
        mask >>= 1;
    }
    c.to = to, c.left = left, c.step = step;
    c.mask = uint8_t(mask), c.flags = uint8_t(flags), c.high = uint8_t(high), c.distance = uint16_t(distance);
    return left == 0 && size > 0x20 && !c.limit ? -1 : left;
}

}  // namespace nx::game::szs
