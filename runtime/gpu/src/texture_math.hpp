#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <span>

namespace nx::gpu::detail {

constexpr uint64_t div_up(uint64_t a, uint64_t b) { return a / b + (a % b != 0); }

inline bool multiply(uint64_t a, uint64_t b, uint64_t& out) {
    if (b && a > UINT64_MAX / b) return false;
    out = a * b;
    return true;
}

inline bool add(uint64_t a, uint64_t b, uint64_t& out) {
    if (a > UINT64_MAX - b) return false;
    out = a + b;
    return true;
}

inline uint64_t size_product(std::initializer_list<uint64_t> factors) {
    uint64_t out = 1;
    for (const uint64_t factor : factors)
        if (!multiply(out, factor, out)) return 0;
    return out;
}

inline bool overlap(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    const std::less<const uint8_t*> before;
    return !a.empty() && !b.empty() && before(a.data(), b.data() + b.size()) && before(b.data(), a.data() + a.size());
}

}  // namespace nx::gpu::detail
