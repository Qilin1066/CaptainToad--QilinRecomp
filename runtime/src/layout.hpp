#pragma once
// Where the guest's ranges go (nx/runtime.h's kLayouts): the first of the platform's layouts whose every range lies
// below the top of the host's address space and overlaps nothing the process has mapped already. Only this, with no
// system call, so reserve_test tries it for every address-space size (39, 42, 47, 48 bits) on any machine.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <nx/runtime.h>

#include "platform.hpp"

namespace nx {

struct GuestRange {
    const char* name;
    uint64_t base, size;
};

// A layout's ranges (the modules' is fixed at NX_BASE: not one of them).
inline std::vector<GuestRange> layout_ranges(const Layout& l) {
    return {{"heap", l.heap, kHeapMax},
            {"alias", l.alias, l.alias_size},
            {"stack", l.stack, kStackSize},
            {"kernel", l.kernel, kKernelSize},
            {"thunks", l.thunk, kThunkSize}};
}

// What keeps [base, base + size) from being reserved: past `top` (0: not known, no limit) or overlapping one of `used`
// (the first, named); empty when nothing does.
inline std::string range_conflict(const char* name, uint64_t base, uint64_t size, uint64_t top,
                                  const std::vector<plat::Mapped>& used) {
    char line[640];
    if (top && base + size > top) {
        std::snprintf(line, sizeof line, "%s %#llx..%#llx is past the top of the address space (%#llx)", name,
                      static_cast<unsigned long long>(base), static_cast<unsigned long long>(base + size),
                      static_cast<unsigned long long>(top));
        return line;
    }
    for (const plat::Mapped& m : used)
        if (m.start < base + size && base < m.end) {
            std::snprintf(line, sizeof line, "%s %#llx..%#llx is in use: %#llx..%#llx %s", name,
                          static_cast<unsigned long long>(base), static_cast<unsigned long long>(base + size),
                          static_cast<unsigned long long>(m.start), static_cast<unsigned long long>(m.end),
                          m.what.c_str());
            return line;
        }
    return {};
}

// The first of the layout's ranges that can't be reserved, and why; empty when all of them can.
inline std::string layout_conflict(const Layout& l, uint64_t top, const std::vector<plat::Mapped>& used) {
    for (const GuestRange& r : layout_ranges(l))
        if (std::string why = range_conflict(r.name, r.base, r.size, top, used); !why.empty()) return why;
    return {};
}

// The index of the first of layouts[from..count) that fits, or -1.
inline int choose_layout(const Layout* layouts, size_t count, uint64_t top, const std::vector<plat::Mapped>& used,
                         size_t from = 0) {
    for (size_t i = from; i < count; ++i)
        if (layout_conflict(layouts[i], top, used).empty()) return static_cast<int>(i);
    return -1;
}

// The width of an address space whose top is `top` (39 for 0x80_0000_0000); 0 when not known.
inline unsigned address_bits(uint64_t top) {
    unsigned bits = 0;
    while (bits < 64 && (uint64_t{1} << bits) < top) ++bits;
    return top ? bits : 0;
}

// The top of the address space from what is mapped: the stack sits at it on Linux (and Android), so the highest end
// rounded up to a power of two is the kernel's TASK_SIZE (2^39, 2^42, 2^47, 2^48). Kernel addresses some systems
// list (x86-64's [vsyscall] at 0xFFFF_FFFF_FF60_0000) are not the program's: anything from 2^56 up is left out.
// 0 when nothing is listed.
inline uint64_t address_top_of(const std::vector<plat::Mapped>& all) {
    uint64_t highest = 0;
    for (const plat::Mapped& m : all)
        if (m.end <= (uint64_t{1} << 56) && m.end > highest) highest = m.end;
    if (!highest) return 0;
    uint64_t top = 1;
    while (top < highest) top <<= 1;
    return top;
}

// /proc/self/maps's lines ("<start>-<end> <perms> <offset> <dev> <inode>   [<path>]"): each mapping with its path,
// or "(anonymous, <perms>)".
inline std::vector<plat::Mapped> parse_proc_maps(const std::string& text) {
    std::vector<plat::Mapped> out;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        unsigned long long start = 0, stop = 0;
        char perms[8] = {};
        int path_at = 0;
        if (std::sscanf(line.c_str(), "%llx-%llx %7s %*s %*s %*s %n", &start, &stop, perms, &path_at) < 3) continue;
        std::string what = path_at > 0 && static_cast<size_t>(path_at) <= line.size() ? line.substr(path_at) : "";
        while (!what.empty() && (what.back() == ' ' || what.back() == '\r')) what.pop_back();
        if (what.empty()) what = std::string("(anonymous, ") + perms + ")";
        out.push_back({start, stop, std::move(what)});
    }
    return out;
}

}  // namespace nx
