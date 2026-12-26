// Guest address space on the host: fixed reserved ranges, commit on demand, and a Horizon-style memory map
// for svcQueryMemory.
#include <bit>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nx/runtime.h>

#include "layout.hpp"
#include "platform.hpp"

namespace nx {

namespace {

std::mutex g_vm_lock;
std::map<uint64_t, VmInfo> g_vm;  // start -> block (non-overlapping; gaps are free)
uint64_t g_kernel_next = 0;       // memory_try_init: kKernelBase
std::string g_summary;            // memory_summary

void say(char* problem, size_t problem_size, const std::string& text) {
    std::snprintf(problem, problem_size, "%s", text.c_str());
}

// All of a layout's ranges reserved, or none (those taken given back): false with the range that failed.
bool reserve_layout(const Layout& l, std::string& failed) {
    const std::vector<GuestRange> ranges = layout_ranges(l);
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (plat::reserve(ranges[i].base, ranges[i].size)) continue;
        char line[160];
        std::snprintf(line, sizeof line, "%s %#llx..%#llx could not be reserved", ranges[i].name,
                      static_cast<unsigned long long>(ranges[i].base),
                      static_cast<unsigned long long>(ranges[i].base + ranges[i].size));
        failed = line;
        while (i--) plat::release(ranges[i].base, ranges[i].size);
        return false;
    }
    return true;
}

}  // namespace

void memory_init() {
    char problem[2048];
    if (!memory_try_init(problem, sizeof problem)) fatal("%s", problem);
}

// The modules first, at NX_BASE (generated code is built for it); then the first of the platform's layouts that fits
// what is mapped (layout.hpp), and should one still fail to reserve (something mapped meanwhile), the next.
bool memory_try_init(char* problem, size_t size) {
    constexpr uint64_t kGuestTop = kAddressSpaceBase + kAddressSpaceSize;  // Horizon's 39 bits
    const uint64_t top = plat::address_top();
    const unsigned bits = address_bits(top);
    char space[96] = "";
    if (bits) std::snprintf(space, sizeof space, " in this system's %u-bit address space", bits);
    const std::vector<plat::Mapped> used = plat::mapped(0, kGuestTop);
    std::string why = range_conflict("modules", kModuleBase, kModuleSize, top, used);
    if (why.empty() && !plat::reserve(kModuleBase, kModuleSize))
        why = "modules: the range is in use";
    if (!why.empty()) {
        if (top && top < kGuestTop) why += " (the game needs an address space of 39 bits or more)";
        const std::string advice = plat::address_space_advice(true);
        say(problem, size,
            "cannot reserve the game's memory" + std::string(space) + ": " + why + (advice.empty() ? "" : ". " + advice));
        return false;
    }
    std::string why_not;  // each layout tried, and what kept it out
    constexpr size_t kCount = std::size(kLayouts);
    for (size_t i = 0; i < kCount; ++i) {
        why = layout_conflict(kLayouts[i], top, used);
        if (why.empty() && reserve_layout(kLayouts[i], why)) {
            g_layout = kLayouts[i];
            g_summary = std::string(g_layout.name) + " layout";
            if (bits) g_summary += ", " + std::to_string(bits) + "-bit address space";
            if (i) g_summary += " (" + why_not + ")";
            if (std::string note = plat::address_space_advice(false); !note.empty()) g_summary += ". " + note;
            break;
        }
        why_not += (why_not.empty() ? "" : "; ") + std::string(kLayouts[i].name) + " layout: " + why;
        if (i + 1 == kCount) {
            plat::release(kModuleBase, kModuleSize);
            const std::string advice = plat::address_space_advice(true);
            say(problem, size,
                "cannot reserve the game's memory" + std::string(space) + ": " + why_not +
                    (advice.empty() ? "" : ". " + advice));
            return false;
        }
    }
    g_kernel_next = kKernelBase;
    // Only the alias and stack regions are free for the guest to pick addresses in (nn::os maps shared memory,
    // transfer memory and thread stacks at random free addresses); everything else is reported inaccessible.
    vm_set(kAddressSpaceBase, kAddressSpaceSize, kMemInaccessible, 0);
    vm_set(kAliasBase, kAliasSize, kMemFree, 0);
    vm_set(kStackBase, kStackSize, kMemFree, 0);
    return true;
}

std::string memory_summary() { return g_summary; }

// A failure is logged with what the player can do: the system refused the memory (on Windows, its commit limit: the
// memory and the page file together). The caller answers the guest with Horizon's out-of-memory result, or stops,
// rather than touching pages that are not there. Nothing to commit is no failure (VirtualAlloc refuses a size of 0,
// mprotect accepts it), so an empty map succeeds on every platform, as it did before failures were acted on.
namespace {
std::atomic<bool> g_memory_refused{false};
}
const char* out_of_memory_advice() {
    return g_memory_refused.load() ? "\n\nThe computer's memory had run out before that: close other programs and start the game again." : "";
}

bool commit(uint64_t addr, uint64_t size) {
    if (size == 0 || plat::commit(addr, size)) return true;
    g_memory_refused = true;
#if defined(_WIN32)
    constexpr const char* kWhat = "memory and page file";
#else
    constexpr const char* kWhat = "memory";
#endif
    const bool mib = size >= (1u << 20);
    log("memory: the system refused %.1f %s for the game at %#llx (the computer's %s used up?): close other "
        "programs and start the game again",
        double(size) / double(mib ? 1u << 20 : 1u << 10), mib ? "MiB" : "KiB", static_cast<unsigned long long>(addr),
        kWhat);
    return false;
}

namespace {
std::atomic<void (*)(uint64_t, uint64_t)> g_leaving{nullptr};
}
void on_decommit(void (*leaving)(uint64_t addr, uint64_t size)) { g_leaving.store(leaving); }

void decommit(uint64_t addr, uint64_t size) {
    if (const auto leaving = g_leaving.load()) leaving(addr, size);
    plat::decommit(addr, size);
}

uint64_t kernel_alloc(uint64_t size, uint64_t align) {
    std::lock_guard lk(g_vm_lock);
    if (!std::has_single_bit(align) || align > kKernelSize)
        fatal("invalid alignment of %llu bytes for the runtime memory region", static_cast<unsigned long long>(align));
    const uint64_t a = (g_kernel_next + align - 1) & ~(align - 1);
    const uint64_t end = kKernelBase + kKernelSize;
    const uint64_t rounded = size <= kKernelSize ? (size + 0xFFF) & ~0xFFFull : size;
    if (a > end || rounded > end - a)
        fatal("the runtime's own memory region is full (%llu of %llu MiB used, %llu KiB more asked for)",
              static_cast<unsigned long long>((g_kernel_next - kKernelBase) >> 20),
              static_cast<unsigned long long>(kKernelSize >> 20), static_cast<unsigned long long>(size >> 10));
    if (!commit(a, rounded))
        fatal("out of memory: the runtime could not get %llu KiB (the line above)",
              static_cast<unsigned long long>(rounded >> 10));
    g_kernel_next = a + rounded;
    return a;
}

uint64_t kernel_region_used() {
    std::lock_guard lk(g_vm_lock);
    return g_kernel_next - kKernelBase;
}

void vm_set(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    if (!size || size > UINT64_MAX - addr) return;
    std::lock_guard lk(g_vm_lock);
    const uint64_t end = addr + size;
    // Cut overlapping blocks.
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (p->second.addr + p->second.size > addr) it = p;
    }
    while (it != g_vm.end() && it->second.addr < end) {
        VmInfo b = it->second;
        it = g_vm.erase(it);
        if (b.addr < addr) g_vm[b.addr] = {b.addr, addr - b.addr, b.state, b.perm};
        if (b.addr + b.size > end) g_vm[end] = {end, b.addr + b.size - end, b.state, b.perm};
    }
    if (state == kMemFree) return;
    // One block with a neighbour of the same kind, as Horizon keeps them: a walk of the memory sees what the console's
    // would, and memory mapped piece by piece doesn't grow the table without end.
    VmInfo block{addr, size, state, perm};
    const auto same = [&](const VmInfo& b) { return b.state == state && b.perm == perm; };
    auto next = g_vm.lower_bound(addr);
    if (next != g_vm.end() && next->first == end && same(next->second)) {
        block.size += next->second.size;
        next = g_vm.erase(next);
    }
    if (next != g_vm.begin())
        if (const auto before = std::prev(next); before->first + before->second.size == addr && same(before->second)) {
            before->second.size += block.size;
            return;
        }
    g_vm.emplace_hint(next, addr, block);
}

VmInfo vm_query(uint64_t addr) {
    // Outside the address space, as Horizon answers: from its end to the top, inaccessible (a walk of the memory
    // by addr + size ends there instead of being given a free region of size 0 at the top, for ever).
    constexpr uint64_t top = kAddressSpaceBase + kAddressSpaceSize;
    if (addr < kAddressSpaceBase) return {0, kAddressSpaceBase, kMemInaccessible, 0};  // (holds addr: a walk goes on)
    if (addr >= top) return {top, 0 - top, kMemInaccessible, 0};
    std::lock_guard lk(g_vm_lock);
    auto it = g_vm.upper_bound(addr);
    uint64_t gap_end = it == g_vm.end() ? kAddressSpaceBase + kAddressSpaceSize : it->first;
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (addr < p->second.addr + p->second.size) return p->second;
        uint64_t gap_start = p->second.addr + p->second.size;
        return {gap_start, gap_end - gap_start, kMemFree, 0};
    }
    return {kAddressSpaceBase, gap_end - kAddressSpaceBase, kMemFree, 0};
}

}  // namespace nx
