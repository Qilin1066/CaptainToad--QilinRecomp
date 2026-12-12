// The guest's fixed ranges reserved where memory_init puts them (nx/runtime.h): each exactly at its address, usable
// once committed, and a second reservation over one refused without replacing what is there. macOS 26 does not
// honour an mmap address hint where macOS 15 did (platform.cpp reserves with vm_allocate's fixed flag there).
// Exit 77 (skipped) under AddressSanitizer, whose shadow memory covers Linux's NX_BASE.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <nx/runtime.h>

#include "platform.hpp"

#if defined(__SANITIZE_ADDRESS__)
#define TOAD_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TOAD_ASAN 1
#endif
#endif

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL:", what);
    if (!ok) failures++;
}

struct Range {
    uint64_t base, size;
    const char* name;
};

}  // namespace

namespace nx {
void stub_report() {}  // (platform.cpp's exit_process: the runtime's, not linked here)
}  // namespace nx

int main() {
#if defined(TOAD_ASAN)
    std::puts("reserve_test: AddressSanitizer's shadow is where the guest goes: skipped");
    return 77;
#else
    const Range ranges[] = {{nx::kModuleBase, 0x20000000, "modules"}, {nx::kHeapBase, nx::kHeapMax, "heap"},
                            {nx::kAliasBase, nx::kAliasSize, "alias"},  {nx::kStackBase, nx::kStackSize, "stack"},
                            {nx::kKernelBase, nx::kKernelSize, "kernel"}, {nx::kThunkBase, nx::kThunkSize, "thunks"}};
    for (const Range& r : ranges) {
        char what[96];
        std::snprintf(what, sizeof what, "%s reserved at %#llx", r.name, static_cast<unsigned long long>(r.base));
        const bool ok = nx::plat::reserve(r.base, r.size);
        check(ok, what);
        if (!ok) continue;
        std::snprintf(what, sizeof what, "%s: a committed page is read/write", r.name);
        bool used = nx::plat::commit(r.base, 0x10000);
        if (used) {
            auto* p = reinterpret_cast<volatile uint8_t*>(r.base);
            p[0] = 0x5A;
            p[0xFFFF] = 0xA5;
            used = p[0] == 0x5A && p[0xFFFF] == 0xA5;
        }
        check(used, what);
    }
    check(!nx::plat::reserve(nx::kModuleBase, 0x10000), "a second reservation over the modules is refused");
    check(*reinterpret_cast<volatile uint8_t*>(nx::kModuleBase) == 0x5A, "and what was there is still there");
    nx::plat::decommit(nx::kModuleBase, 0x10000);
    check(nx::plat::commit(nx::kModuleBase, 0x10000) && *reinterpret_cast<volatile uint8_t*>(nx::kModuleBase) == 0,
          "decommitted, then committed again: zero");
    if (failures) std::printf("reserve_test: %d failure(s)\n", failures);
    return failures ? 1 : 0;
#endif
}
