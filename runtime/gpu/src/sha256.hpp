// SHA-256 (FIPS 180-4), for shader keys: the installer names each code block by it, the runtime finds it by it.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace nx::gpu {

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data);

// The same over data that comes in pieces.
class Sha256 {
public:
    explicit Sha256(bool plain = false);  // plain: without the processor's instructions (the tests)
    void update(std::span<const uint8_t> data);
    std::array<uint8_t, 32> finish();  // once

private:
    void (*compress_)(uint32_t h[8], const uint8_t* chunk, size_t count);
    std::array<uint32_t, 8> h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<uint8_t, 128> rest_{};  // under one chunk, room for the padding
    uint64_t size_ = 0;
};

}  // namespace nx::gpu
