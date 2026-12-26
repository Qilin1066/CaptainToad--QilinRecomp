// svcSetThreadCoreMask's rules, as Horizon has them. Only the arguments and the thread's cores: tested by itself.
#pragma once

#include <bit>
#include <cstdint>

namespace nx {

struct Cores {
    int32_t ideal = 0;       // as GetThreadCoreMask gives it back; -1: any of its mask's
    int32_t running = 0;     // what GetCurrentProcessorNumber says
    uint64_t affinity = 1;
};

// `ideal`: a core, -1 (any), -2 (the process's own, and the thread is bound to it whatever the mask) or -3 (the ideal core
// stays, the mask changes). A refused call changes nothing.
constexpr uint32_t change_cores(Cores& cores, int32_t ideal, uint64_t mask) {
    constexpr uint32_t kInvalidCoreId = 1 | (113 << 9), kInvalidCombination = 1 | (116 << 9);
    constexpr int32_t kCount = 4, kProcessCore = 0;  // (main.npdm's default core)
    if (ideal == -2) {
        ideal = kProcessCore;
        mask = 1ull << kProcessCore;
    } else {
        if (mask >> kCount) return kInvalidCoreId;
        if (!mask) return kInvalidCombination;
        if (ideal >= kCount || ideal < -3) return kInvalidCoreId;
        if (ideal >= 0 && !((mask >> ideal) & 1)) return kInvalidCombination;
        if (ideal == -3) {
            ideal = cores.ideal;
            if (ideal >= 0 && !((mask >> ideal) & 1)) return kInvalidCombination;
        }
    }
    cores.ideal = ideal;
    cores.affinity = mask;
    // It stays where it runs when it may, and otherwise goes to its ideal core, or to the first it may use.
    if (ideal >= 0) cores.running = ideal;
    else if (!((mask >> cores.running) & 1)) cores.running = std::countr_zero(mask);
    return 0;
}

}  // namespace nx
