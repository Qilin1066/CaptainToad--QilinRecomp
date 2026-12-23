// Process-level SVCs and state that do not touch the scheduler: svcGetInfo, thread core masks, transfer memory
// mappings, and the initial static TLS every thread starts with. kernel.cpp dispatches to these.
#include <algorithm>
#include <array>
#include <mutex>
#include <random>
#include <cstring>
#include <string>
#include <vector>

#include "process.hpp"
#include <nx/runtime.h>

#include "kernel.h"
#include <nx/replay/replay.hpp>

namespace nx {

// ---- svcGetInfo -------------------------------------------------------------------------------------------------

// RandomEntropy (GetInfo 11, sub 0..3): what nn::os seeds its random numbers from. Horizon makes it per process at
// random; a fixed value gave every run the same "random" choices. A replay keeps the fixed one (the same run each time).
static uint64_t random_entropy(uint64_t sub) {
    if (replay::active()) return 0x1234567890ABCDEFull ^ sub;
    static const std::array<uint64_t, 4> words = [] {
        std::random_device rd;
        std::array<uint64_t, 4> w{};
        for (uint64_t& v : w) v = (uint64_t(rd()) << 32) ^ rd();
        return w;
    }();
    return words[size_t(sub & 3)];
}

uint64_t get_info(uint32_t type, uint32_t handle, uint64_t sub, uint32_t& rc) {
    (void)handle;
    rc = 0;
    switch (type) {
        case 0: return 0xF;                         // AllowedCpuIdBitmask
        case 1: return 0xFFFFFFFFFFFFFFFFull >> 0;  // AllowedThreadPriorityMask
        case 2: return kAliasBase;
        case 3: return kAliasSize;
        case 4: return kHeapBase;
        case 5: return kHeapMax;
        case 6: return 0xCD500000;  // TotalMemoryAvailable (~3.2 GiB, like an application)
        case 7: return heap_size() + 0x4000000;
        case 8: return 0;  // IsCurrentProcessBeingDebugged
        case 9: return 0;  // ResourceLimit handle
        case 10: return 0;  // IdleTickCount
        case 11: return random_entropy(sub);  // RandomEntropy
        case 12: return kAddressSpaceBase;
        case 13: return kAddressSpaceSize;
        case 14: return kStackBase;
        case 15: return kStackSize;
        case 16: return process().system_resource_size;  // SystemResourceSizeTotal
        case 17: return 0;
        case 18: return process().program_id;  // ProgramId
        case 20: {  // UserExceptionContextAddress: a page of ours (SDK 16 keeps its dying-message region at +0x1C0)
            static uint64_t ctx = kernel_alloc(0x1000);
            return ctx;
        }
        case 21: return 0xCD500000;
        case 22: return heap_size() + 0x4000000;
        case 23: return 1;  // IsApplication
        case 0xF0000002: return 0;  // ThreadTickCount
        default:
            log("svcGetInfo: unknown type %u sub %llu", type, (unsigned long long)sub);
            if (stub_report_enabled()) stub_hit("svc", "GetInfo type " + std::to_string(type));
            rc = 0xF001;
            return 0;
    }
}

// ---- svcSetThreadCoreMask ---------------------------------------------------------------------------------------

// (handle, ideal core, affinity mask): the core a thread then reports with svcGetCurrentProcessorNumber. Engines
// keep one job queue per core and pick theirs that way (workers never see their jobs while every thread reports
// core 0). An ideal core other than 0..3 and the special -1 (any), -2 (the process's) and -3 (unchanged) is refused
// as Horizon refuses it (InvalidCoreId), before it is used as a shift count (by 64 or more, or negative: undefined).
uint32_t set_thread_core_mask(uint32_t handle, int32_t ideal, uint64_t mask) {
    constexpr uint32_t kInvalidCoreId = 1 | (113 << 9);
    constexpr int32_t kCores = 4;
    if (ideal < -3 || ideal >= kCores) return kInvalidCoreId;
    auto t = std::dynamic_pointer_cast<KThread>(handle_get(handle));
    if (!t) return 0xE401;  // InvalidHandle
    if (ideal == -3) return 0;  // -3: keep the ideal core
    if (ideal == -2) ideal = 0;       // the process's default core (main.npdm)
    if (ideal < 0 || !((mask >> ideal) & 1))
        for (int k = 0; k < kCores; k++)
            if ((mask >> k) & 1) {
                ideal = k;
                break;
            }
    if (ideal >= 0) t->core.store(ideal, std::memory_order_relaxed);
    if (mask & 0xF) t->affinity.store(mask & 0xF, std::memory_order_relaxed);
    return 0;
}

// ---- transfer memory --------------------------------------------------------------------------------------------

// MapTransferMemory(handle, addr, size, perm): the owner cannot touch the memory while it is mapped, so a copy
// behaves the same (an in-process audio renderer maps its work buffer this way).
// As Horizon checks: page-aligned, the transfer memory's whole size, and mapped once at a time.
uint32_t map_transfer_memory(uint32_t handle, uint64_t addr, uint64_t size) {
    auto tm = std::dynamic_pointer_cast<KTransferMemory>(handle_get(handle));
    if (!tm) return 0xE401;
    if (addr & 0xFFF) return 0xCC01;                 // InvalidAddress
    if (size != tm->size || !size) return 0xCA01;    // InvalidSize
    if (tm->mapped) return 0xFA01;                   // InvalidState
    if (!commit(addr, size)) return 0x10801;  // (logged) out of memory, as the heap's
    std::memcpy(reinterpret_cast<void*>(addr), reinterpret_cast<void*>(tm->addr), size);
    vm_set(addr, size, kMemAlias, 3);
    tm->mapped = addr;
    return 0;
}

// UnmapTransferMemory(handle, addr, size): the contents go back to the owner.
// Only the mapping MapTransferMemory made: a bad handle or another range was decommitted all the same before.
uint32_t unmap_transfer_memory(uint32_t handle, uint64_t addr, uint64_t size) {
    auto tm = std::dynamic_pointer_cast<KTransferMemory>(handle_get(handle));
    if (!tm) return 0xE401;                       // InvalidHandle
    if (size != tm->size) return 0xCA01;          // InvalidSize
    if (!tm->mapped || addr != tm->mapped) return 0xD401;  // InvalidCurrentMemory
    std::memcpy(reinterpret_cast<void*>(tm->addr), reinterpret_cast<void*>(addr), size);
    decommit(addr, size);
    vm_set(addr, size, kMemFree, 0);
    tm->mapped = 0;
    return 0;
}

// ---- static TLS -------------------------------------------------------------------------------------------------

namespace {
std::vector<uint8_t> g_tls_template;
}

void set_tls_template(uint64_t start, uint64_t end) {
    g_tls_template.assign(reinterpret_cast<const uint8_t*>(start), reinterpret_cast<const uint8_t*>(end));
}

void init_tls_block(uint64_t block) {
    if (!g_tls_template.empty()) std::memcpy(reinterpret_cast<void*>(block + 0x10), g_tls_template.data(), g_tls_template.size());
}

}  // namespace nx
