#pragma once

#include <cstdint>

namespace nx {

// Check that a guest buffer can be represented before converting it to a host pointer.
inline bool guest_buffer_fits(uint64_t address, uint64_t bytes) {
    return bytes == 0 || (address != 0 && address <= UINTPTR_MAX && bytes <= UINTPTR_MAX - address);
}

}  // namespace nx
