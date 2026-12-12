// The guest's fixed ranges reserved where memory_init puts them (nx/runtime.h): each exactly at its address, usable
// once committed, and a second reservation over one refused without replacing what is there. macOS 26 does not
// honour an mmap address hint where macOS 15 did (platform.cpp reserves with vm_allocate's fixed flag there).
// On macOS each run is 10 fresh processes, each started again up to 5 times as the game is (main.cpp) when the
// system's own memory is in a range: macOS 26's malloc reserves 12 GiB at a random place before main.
// Exit 77 (skipped) under AddressSanitizer, whose shadow memory covers Linux's NX_BASE.
#include <cstdint>
#include <cstdio>
#include <cstring>
#if defined(__APPLE__)
#include <spawn.h>
#include <sys/wait.h>
#endif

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

#if !defined(TOAD_ASAN)
int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL:", what);
    if (!ok) failures++;
}

struct Range {
    uint64_t base, size;
    const char* name;
};

// The process's mappings in the guest's 39 bits before anything is reserved: where the system put its own.
void print_mappings() { std::fputs(nx::plat::mappings(0x100000000, 0x8000000000).c_str(), stdout); }
#endif

}  // namespace

namespace nx {
void stub_report() {}  // (platform.cpp's exit_process: the runtime's, not linked here)
}  // namespace nx

namespace {

#if !defined(TOAD_ASAN)
// One process: 0 passed, 1 failed, kInUse when a range was in use (the system's memory: the game starts again).
constexpr int kInUse = 3;

int run_once() {
    const Range ranges[] = {{nx::kModuleBase, 0x20000000, "modules"}, {nx::kHeapBase, nx::kHeapMax, "heap"},
                            {nx::kAliasBase, nx::kAliasSize, "alias"},  {nx::kStackBase, nx::kStackSize, "stack"},
                            {nx::kKernelBase, nx::kKernelSize, "kernel"}, {nx::kThunkBase, nx::kThunkSize, "thunks"}};
    print_mappings();
    // The layout itself first: every range printed, and none overlapping another (a fixed reservation over an earlier
    // one is refused, as one over the system's would be).
    for (const Range& r : ranges)
        std::printf("   %-7s [%#llx, %#llx)\n", r.name, static_cast<unsigned long long>(r.base),
                    static_cast<unsigned long long>(r.base + r.size));
    bool apart = true;
    for (const Range& r : ranges)
        for (const Range& o : ranges)
            if (&r < &o && r.base < o.base + o.size && o.base < r.base + r.size) {
                std::printf("   %s and %s overlap\n", r.name, o.name);
                apart = false;
            }
    check(apart, "no two ranges overlap");
    bool in_use = false;
    for (const Range& r : ranges) {
        char what[96];
        std::snprintf(what, sizeof what, "%s reserved at %#llx", r.name, static_cast<unsigned long long>(r.base));
        const bool ok = nx::plat::reserve(r.base, r.size);
        if (!ok) {
            std::printf("   %s: in use\n", what);
            in_use = true;
            continue;
        }
        check(ok, what);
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
    if (in_use) return failures ? 1 : kInUse;
    check(!nx::plat::reserve(nx::kModuleBase, 0x10000), "a second reservation over the modules is refused");
    check(*reinterpret_cast<volatile uint8_t*>(nx::kModuleBase) == 0x5A, "and what was there is still there");
    nx::plat::decommit(nx::kModuleBase, 0x10000);
    check(nx::plat::commit(nx::kModuleBase, 0x10000) && *reinterpret_cast<volatile uint8_t*>(nx::kModuleBase) == 0,
          "decommitted, then committed again: zero");
    if (failures) std::printf("reserve_test: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
#if defined(TOAD_ASAN)
    (void)argc, (void)argv;
    std::puts("reserve_test: AddressSanitizer's shadow is where the guest goes: skipped");
    return 77;
#elif defined(__APPLE__)
    if (argc > 1 && std::strcmp(argv[1], "--once") == 0) return run_once();
    constexpr int kRuns = 10, kStarts = 5;
    int starts = 0, bad = 0;
    for (int run = 0; run < kRuns; ++run) {
        int code = kInUse;
        for (int start = 0; start < kStarts && code == kInUse; ++start, ++starts) {
            char once[] = "--once";
            char* child_argv[] = {argv[0], once, nullptr};
            pid_t pid = 0;
            int status = 0;
            if (posix_spawn(&pid, argv[0], nullptr, nullptr, child_argv, nullptr) != 0 || waitpid(pid, &status, 0) != pid) {
                std::puts("FAIL: cannot start the test again");
                return 1;
            }
            code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        }
        if (code != 0) {
            std::printf("FAIL: run %d of %d (%s)\n", run + 1, kRuns, code == kInUse ? "in use at every start" : "failed");
            ++bad;
        }
    }
    std::printf("reserve_test: %d runs, %d starts (%d again), %d failed\n", kRuns, starts, starts - kRuns, bad);
    return bad ? 1 : 0;
#else
    (void)argc, (void)argv;
    return run_once() == 0 ? 0 : 1;
#endif
}
