// SHA-256 (FIPS 180-4), for shader keys: the installer names each code block by it, the runtime finds it by it.
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace nx::gpu {

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data);

}  // namespace nx::gpu
