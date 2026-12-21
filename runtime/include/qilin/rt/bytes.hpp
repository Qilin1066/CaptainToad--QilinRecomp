#pragma once

#include <cstdint>
#include <functional>
#include <span>

namespace qilin::rt {

inline bool overlap(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    const std::less<const uint8_t*> before;
    return !a.empty() && !b.empty() && before(a.data(), b.data() + b.size()) && before(b.data(), a.data() + a.size());
}

}  // namespace qilin::rt
