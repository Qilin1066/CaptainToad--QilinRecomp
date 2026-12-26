// The guest's ranges reserved where memory_init puts them (nx/runtime.h, layout.hpp): each exactly at its address,
// usable once committed, and a second reservation over one refused without replacing what is there. macOS 26 does not
// honour an mmap address hint where macOS 15 did (platform.cpp reserves with vm_allocate's fixed flag there).
// First, with no system call, the choice of layout for every common address-space size (arm64 Linux's 39, 42 and 48
// bits, x86-64's 47) and what the system has put where: the machines that have them need not be at hand.
// On macOS each run is 10 fresh processes, each started again up to 5 times as the game is (main.cpp) when the
// system's own memory is in a range: macOS 26's malloc reserves 12 GiB at a random place before main.
// On Windows the test is linked as the game is (toad_fixed_base, CMakeLists.txt): without ASLR, as high-entropy ASLR
// puts the process's own thread stacks and heaps at random below 1 TiB, now and then inside these ranges; that it is
// so is checked first, from the program's own header.
// Under AddressSanitizer, whose shadow memory covers Linux's NX_BASE, only the choice of layout is tested.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>
#if defined(__APPLE__)
#include <spawn.h>
#include <sys/wait.h>
#endif
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <nx/runtime.h>

#include "layout.hpp"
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

#if !defined(TOAD_ASAN)
struct Range {
    uint64_t base, size;
    const char* name;
};

// The process's mappings in the guest's 39 bits before anything is reserved: where the system put its own.
void print_mappings() { std::fputs(nx::plat::mappings(0x100000000, 0x8000000000).c_str(), stdout); }
#endif

}  // namespace

namespace {

// ---- the choice of layout, for each address-space size ----

using nx::plat::Mapped;

// The Linux, Windows and Android layouts, in the order Linux and Windows try them (Android: low alias first).
constexpr nx::Layout kGeneric[] = {nx::kLayoutStandard, nx::kLayoutLowAlias, nx::kLayoutBelow, nx::kLayoutBetween};
// Those four are Linux's, Windows' and Android's, whose modules are at 0x40_0000_0000 (cpu.h's NX_BASE); Apple
// builds put the modules lower and use their own layout, so the four are checked against the base they run with.
constexpr uint64_t kGenericModuleBase = 0x4000000000ull;
#if !defined(__APPLE__)
static_assert(nx::kModuleBase == kGenericModuleBase, "the generic layouts are checked against the modules' base");
#endif

const char* chosen(const std::vector<Mapped>& used) {
    const int i = nx::choose_layout(kGeneric, std::size(kGeneric), nx::address_top_of(used), used);
    return i < 0 ? "(none)" : kGeneric[i].name;
}

void check_choice(const char* what, const std::vector<Mapped>& used, unsigned bits, const char* layout) {
    const uint64_t top = nx::address_top_of(used);
    char line[256];
    std::snprintf(line, sizeof line, "%s: %u-bit address space (%u), %s layout (%s)", what, bits,
                  nx::address_bits(top), layout, chosen(used));
    check(nx::address_bits(top) == bits && std::strcmp(chosen(used), layout) == 0, line);
}

void platform_tests() {
    nx::plat::fine_timer();
    nx::plat::fine_timer();
    nx::plat::game_thread();
    {
        const uint64_t from = nx::plat::monotonic_ns();
        for (int k = 0; k < 10; ++k) nx::plat::sleep_ns(1'000'000);
        nx::plat::sleep_ns(0), nx::plat::sleep_ns(-5);
        check(nx::plat::monotonic_ns() - from >= 9'900'000, "platform: a sleep isn't shorter than asked for");
    }
    {
        // A file by a name in other alphabets, read at an offset, past its end, and with its own position kept.
        const std::string name = "reserve_test_\xc3\xa9\xe5\xad\x97\xf0\x9f\x90\xa2.bin";
        FILE* f = nx::plat::fopen_utf8(name, "wb+");
        check(f != nullptr, "platform: a file with a name in other alphabets");
        if (f) {
            std::fwrite("0123456789", 1, 10, f), std::fflush(f), std::fseek(f, 3, SEEK_SET);
            char got[16] = {};
            std::error_code error;
            const uint64_t n = nx::plat::read_at(f, 6, got, sizeof got, &error);
            check(n == 4 && !error && std::strcmp(got, "6789") == 0, "platform: read at an offset, to the file's end");
            check(std::fgetc(f) == '3', "platform: ... and the file's own position stays");
            check(nx::plat::read_at(f, 100, got, 4, &error) == 0 && !error, "platform: past the end is nothing, not an error");
            check(nx::plat::read_at(f, -1, got, 4, &error) == 0 && error, "platform: a negative offset is one");
            check(nx::plat::file_size(f) == 10 && nx::plat::file_size(nullptr) == -1, "platform: a file's size");
            std::fclose(f);
            std::error_code ec;
            check(std::filesystem::remove(std::filesystem::path(std::u8string(name.begin(), name.end())), ec), "platform: by its real name");
        }
    }
#if defined(_WIN32)
    const char name[] = "worker \xc3\xa9 \xf0\x9f\x90\xa2";
    nx::plat::set_thread_name(name);
    wchar_t* actual = nullptr;
    const HRESULT result = GetThreadDescription(GetCurrentThread(), &actual);
    check(SUCCEEDED(result) && actual && std::wstring(actual) == L"worker \u00e9 \U0001f422",
          "platform: Windows diagnostics preserve Unicode thread names");
    if (actual) LocalFree(actual);
    check(!nx::plat::reserve(0, 0x10000), "platform: a null fixed reservation is refused");
#endif
}

void vm_map_tests() {
    constexpr uint64_t base = nx::kAddressSpaceBase + 0x10000;
    nx::vm_set(base, 0x3000, nx::kMemHeap, 3);
    nx::vm_set(base + 0x1000, 0, nx::kMemStack, 3);
    nx::vm_set(base + 0x1000, UINT64_MAX, nx::kMemStack, 3);
    const auto intact = nx::vm_query(base + 0x1000);
    check(intact.addr == base && intact.size == 0x3000 && intact.state == nx::kMemHeap,
          "memory map: empty and overflowing updates leave the enclosing region intact");
    nx::vm_set(base + 0x1000, 0x1000, nx::kMemFree, 0);
    const auto left = nx::vm_query(base);
    const auto gap = nx::vm_query(base + 0x1000);
    const auto right = nx::vm_query(base + 0x2000);
    check(left.size == 0x1000 && gap.size == 0x1000 && gap.state == nx::kMemFree &&
              right.size == 0x1000 && right.state == nx::kMemHeap,
          "memory map: clearing the middle preserves neighboring pages");
    nx::vm_set(base + 0x1000, 0x1000, nx::kMemHeap, 3);
    const auto whole = nx::vm_query(base + 0x1000);
    check(whole.addr == base && whole.size == 0x3000, "memory map: pages of one kind side by side are one block");
    nx::vm_set(base + 0x1000, 0x1000, nx::kMemHeap, 1);
    const auto apart = nx::vm_query(base + 0x1000);
    check(apart.addr == base + 0x1000 && apart.size == 0x1000 && apart.perm == 1 && nx::vm_query(base).size == 0x1000 &&
              nx::vm_query(base + 0x2000).addr == base + 0x2000,
          "memory map: other rights are another block");
    nx::vm_set(base, 0x3000, nx::kMemFree, 0);
}

// Changes at random against a plain map of single pages: every page's kind, and blocks that hold just the pages of that
// kind side by side (free ones too, as svcQueryMemory reports them).
void random_vm_tests() {
    constexpr uint64_t base = nx::kAddressSpaceBase + 0x40000000, page = 0x1000;
    constexpr size_t kPages = 96;
    struct Kind {
        uint32_t state = nx::kMemFree, perm = 0;
        bool operator==(const Kind&) const = default;
    };
    std::vector<Kind> plain(kPages);
    // Fences, so that the free pages at the ends are bounded.
    nx::vm_set(base - page, page, nx::kMemInaccessible, 0);
    nx::vm_set(base + kPages * page, page, nx::kMemInaccessible, 0);
    uint32_t seed = 20261225;
    const auto next = [&](uint32_t below) {
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        return seed % below;
    };
    constexpr Kind kinds[] = {{nx::kMemFree, 0}, {nx::kMemHeap, 3}, {nx::kMemHeap, 1}, {nx::kMemStack, 3}};
    int wrong = 0;
    for (int step = 0; step < 4000; ++step) {
        const size_t first = next(kPages), count = 1 + next(uint32_t(std::min<size_t>(kPages - first, 24)));
        const Kind kind = kinds[next(4)];
        nx::vm_set(base + first * page, count * page, kind.state, kind.perm);
        for (size_t k = 0; k < count; ++k) plain[first + k] = kind;
        for (size_t k = 0; k < kPages;) {
            size_t end = k + 1;
            while (end < kPages && plain[end] == plain[k]) ++end;
            const auto block = nx::vm_query(base + (k + next(uint32_t(end - k))) * page + next(uint32_t(page)));
            wrong += block.addr != base + k * page || block.size != (end - k) * page || block.state != plain[k].state ||
                     block.perm != plain[k].perm;
            k = end;
        }
    }
    check(wrong == 0, "memory map: 4000 changes at random, every block as a plain map of pages has it");
    nx::vm_set(base - page, (kPages + 2) * page, nx::kMemFree, 0);
}

void layout_tests() {
    // Every layout apart in itself, inside Horizon's 39 bits and clear of the modules.
    for (const nx::Layout& l : kGeneric) {
        std::vector<Mapped> others{{kGenericModuleBase, kGenericModuleBase + nx::kModuleSize, "modules"}};
        bool apart = true;
        for (const nx::GuestRange& r : nx::layout_ranges(l)) {
            apart = apart && nx::range_conflict(r.name, r.base, r.size, nx::kAddressSpaceBase + nx::kAddressSpaceSize,
                                                others).empty() &&
                    r.base >= nx::kAddressSpaceBase;
            others.push_back({r.base, r.base + r.size, r.name});
        }
        char line[128];
        std::snprintf(line, sizeof line, "%s layout: its ranges apart, inside 39 bits, clear of the modules", l.name);
        check(apart, line);
    }
    check(nx::address_bits(uint64_t{1} << 39) == 39 && nx::address_bits(uint64_t{1} << 48) == 48 &&
              nx::address_bits(0) == 0,
          "address_bits: 2^39 is 39 bits, 2^48 48, unknown 0");

    // /proc/self/maps as Linux writes it: paths, anonymous memory, and x86-64's [vsyscall] (a kernel address: no top).
    const std::vector<Mapped> maps = nx::parse_proc_maps(
        "555555554000-55555555a000 r--p 00000000 103:02 1234                      /usr/games/captain toad\n"
        "7f1234560000-7f1234570000 rw-p 00000000 00:00 0 \n"
        "7ffd12340000-7ffd12361000 rw-p 00000000 00:00 0                          [stack]\n"
        "ffffffffff600000-ffffffffff601000 --xp 00000000 00:00 0                  [vsyscall]\n");
    check(maps.size() == 4 && maps[0].start == 0x555555554000ull && maps[0].end == 0x55555555a000ull &&
              maps[0].what == "/usr/games/captain toad" && maps[1].what == "(anonymous, rw-p)" &&
              maps[2].what == "[stack]",
          "/proc/self/maps read: addresses, a path with a space, anonymous memory");
    check(nx::address_top_of(maps) == uint64_t{1} << 47, "x86-64: the top is 2^47 ([vsyscall] left out)");

    // x86-64 Linux (47 bits): the program at 2/3 of it, libraries and stack at the top.
    check_choice("x86-64 Linux", maps, 47, "standard");
    // arm64 Linux, 4 KiB pages and 4 levels (48 bits): the same, far above the guest's 39 bits.
    check_choice("arm64 Linux, 48 bits",
                 {{0xaaaac0000000ull, 0xaaaac0010000ull, "/usr/games/captaintoad"},
                  {0xffff80000000ull, 0xffff80200000ull, "/usr/lib/aarch64-linux-gnu/libc.so.6"},
                  {0xffffffde0000ull, 0xfffffffff000ull, "[stack]"}},
                 48, "standard");
    // arm64 Linux, 64 KiB pages and 2 levels (42 bits).
    check_choice("arm64 Linux, 42 bits",
                 {{0x2aaaaaa0000ull, 0x2aaaaab0000ull, "/usr/games/captaintoad"},
                  {0x3ff80000000ull, 0x3ff80200000ull, "/usr/lib/aarch64-linux-gnu/libc.so.6"},
                  {0x3ffffff0000ull, 0x40000000000ull, "[stack]"}},
                 42, "standard");
    // arm64 Linux, 4 KiB pages and 3 levels (39 bits): the program at 0x55_5555_5000 plus up to 64 GiB at random,
    // the libraries and stack below 0x80_0000_0000.
    const Mapped libc{0x7fb0000000ull, 0x7fb0200000ull, "/usr/lib/aarch64-linux-gnu/libc.so.6"};
    const Mapped stack{0x7ffffde000ull, 0x7ffffff000ull, "[stack]"};
    check_choice("39 bits, the program near 2/3", {{0x5555555000ull, 0x5555565000ull, "/usr/games/captaintoad"}, libc,
                                                   stack},
                 39, "standard");
    const std::vector<Mapped> high{{0x5f0972b000ull, 0x5f0973b000ull, "/usr/games/captaintoad"},
                                   {0x5f0974b000ull, 0x5f0b74b000ull, "[heap]"}, libc, stack};
    check_choice("39 bits, the program randomized into 0x58..0x68", high, 39, "low alias");
    const std::string why = nx::layout_conflict(nx::kLayoutStandard, uint64_t{1} << 39, high);
    std::printf("   (standard: %s)\n", why.c_str());
    check(why.find("alias") == 0 && why.find("/usr/games/captaintoad") != std::string::npos,
          "and what kept the standard layout out is named: the alias, the program");
    // The legacy layout (`ulimit -s unlimited`): libraries upward from 0x20_0000_0000 plus up to 64 GiB.
    std::vector<Mapped> legacy = high;
    legacy.push_back({0x2a12340000ull, 0x2a12560000ull, "/usr/lib/aarch64-linux-gnu/libc.so.6"});
    check_choice("39 bits, legacy layout", legacy, 39, "below the modules");
    legacy.push_back({0x1000000000ull, 0x1000100000ull, "(anonymous, rw-p)"});
    check_choice("39 bits, legacy layout, low memory taken too", legacy, 39, "between");
    legacy.push_back({0x4800000000ull, 0x4800100000ull, "(anonymous, rw-p)"});
    check_choice("39 bits, every layout taken", legacy, 39, "(none)");
    // A 36-bit space (16 KiB pages, 2 levels): not even the modules fit, and that is what is said.
    const std::vector<Mapped> tiny{{0xffffde000ull, 0xffffff000ull, "[stack]"}};
    check_choice("36 bits", tiny, 36, "(none)");
    const std::string past = nx::range_conflict("modules", kGenericModuleBase, nx::kModuleSize,
                                                nx::address_top_of(tiny), tiny);
    std::printf("   (%s)\n", past.c_str());
    check(past.find("past the top") != std::string::npos, "36 bits: the modules are past the top, and it says so");
    // Not known (Apple systems): nothing past the top.
    check(nx::choose_layout(kGeneric, std::size(kGeneric), 0, {}) == 0, "an unknown top: the first layout");
}

}  // namespace

namespace nx {
void stub_report() {}  // (platform.cpp's exit_process: the runtime's, not linked here)
void flush_log() {}
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* fmt, ...) {  // (platform.cpp's start_thread on failure: the runtime's, not linked here)
    std::fprintf(stderr, "FATAL: %s\n", fmt);
    std::exit(1);
}
}  // namespace nx

namespace {

#if !defined(TOAD_ASAN)
// One process: 0 passed, 1 failed, kInUse when a range was in use (the system's memory: the game starts again).
constexpr int kInUse = 3;

int run_once() {
    // The layout memory_init would pick here: the first of this platform's that fits what is mapped.
    const uint64_t top = nx::plat::address_top();
    const std::vector<Mapped> mapped = nx::plat::mapped(0, nx::kAddressSpaceBase + nx::kAddressSpaceSize);
    const int pick = nx::choose_layout(nx::kLayouts, std::size(nx::kLayouts), top, mapped);
    std::printf("   %u-bit address space, %s layout\n", nx::address_bits(top), pick < 0 ? "no" : nx::kLayouts[pick].name);
    if (pick < 0) {
        for (const nx::Layout& l : nx::kLayouts)
            std::printf("   %s: %s\n", l.name, nx::layout_conflict(l, top, mapped).c_str());
        print_mappings();
        return failures ? 1 : kInUse;
    }
    const nx::Layout& l = nx::kLayouts[pick];
    const Range ranges[] = {{nx::kModuleBase, nx::kModuleSize, "modules"}, {l.heap, nx::kHeapMax, "heap"},
                            {l.alias, l.alias_size, "alias"},             {l.stack, nx::kStackSize, "stack"},
                            {l.kernel, nx::kKernelSize, "kernel"},        {l.thunk, nx::kThunkSize, "thunks"}};
#if defined(_WIN32)
    // The program's own image: no ASLR (IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE clear), so its bottom-up memory stays low.
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    check((nt->OptionalHeader.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) == 0,
          "linked without ASLR, as the game is (toad_fixed_base)");
#endif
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
    // The game's pages are 4 KB; the system's may be 16 KB (Apple's processors).
    {
        const uint64_t at = nx::kModuleBase + 0x100000;
        const auto byte = [](uint64_t where) -> volatile uint8_t& { return *reinterpret_cast<volatile uint8_t*>(where); };
        const bool first = nx::plat::commit(at + 0x1000, 0x1000), second = nx::plat::commit(at + 0x2000, 0x8000);
        check(first && second, "4 KB pages are committed at any 4 KB address");
        if (first && second) {
            byte(at + 0x1000) = 1;
            byte(at + 0x2000) = 2;
            byte(at + 0x5000) = 3;
            byte(at + 0x9FFF) = 4;
            nx::plat::decommit(at + 0x2000, 0x8000);
            check(byte(at + 0x1000) == 1, "a decommit keeps the neighbour's 4 KB page");
            check(nx::plat::commit(at + 0x2000, 0x8000) && byte(at + 0x2000) == 0 && byte(at + 0x5000) == 0 &&
                      byte(at + 0x9FFF) == 0,
                  "4 KB pages decommitted, then committed again: zero");
        }
    }
    if (failures) std::printf("reserve_test: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
#if defined(__APPLE__) && !defined(TOAD_ASAN)
    if (argc > 1 && std::strcmp(argv[1], "--once") == 0) return run_once();
#endif
    platform_tests();
    vm_map_tests();
    random_vm_tests();
    layout_tests();
    if (failures) {
        std::printf("reserve_test: %d failure(s) in the choice of layout\n", failures);
        return 1;
    }
#if defined(TOAD_ASAN)
    (void)argc, (void)argv;
    std::puts("reserve_test: AddressSanitizer's shadow is where the guest goes: reserving skipped");
    return 0;
#elif defined(__APPLE__)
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
