// Micro-benchmarks and the differential test of the lifter's optimisations, on lifted functions of the game.
//
// tools/bench/lift_bench.py writes gen_<module>.cpp (each chosen function lifted plain and optimised) and the module
// image into an out dir outside the repository. Build this file with those (GCC or Clang; the generated files with
// the build's flags for generated code: -O2 -fno-strict-aliasing -ffp-contract=off) and run:
//
//   bench <out dir> diff [runs]     each function, plain and optimised, from the same random state `runs` times:
//                                   registers, NZCV (unless the variant drops it at returns), the module's data, the
//                                   arena and the stack must come out the same. Exit 1 on a difference.
//   bench <out dir> time [ms] [i] [n]  the functions with a recipe (n of them from the i-th): nanoseconds a call,
//                                   plain against optimised (tools/bench/sample.py --time runs each in a process)
//   bench <out dir> sample [ms] [i] the random sample from the differential test's state, from its i-th function
//                                   (tools/bench/sample.py runs this and sums up)
//
// Guest memory: the image at its base, an arena of data at 0x50_0000_0000 (0x7A_0000_0000 on macOS) and a stack
// 4 GiB above it. A function that faults (random inputs make some follow bad pointers) is caught; both variants
// must then fault.
//
// Recipes (lift_bench.py --funcs), the inputs of the timed functions:
//   ptrs     x0-x7 point to separate blocks of floats in [-1, 1]; s0-s7 in [0, 1]
//   f32      s0, s1 in [-1, 1]
//   memset   x0 a buffer, w1 0x5A, x2 4096          memmove  x0, x1 buffers, x2 4096
//   str      x0, x1 two equal strings of 255 bytes, x2 255
//   hash     x0 a zeroed context, x1 1024 bytes of data, x2 1024
//   random   the differential test's random state (not timed)
#include "bench.h"
#include "nx/runtime.h"
#include "qilin/rt/options.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <malloc.h>
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#include <unistd.h>
#endif

namespace {

// The arena, stack and timed CPU sit above the modules. macOS on Apple silicon refuses fixed mappings in
// 0x10_0000_0000..0x6F_FFFF_FFFF (nx/cpu.h), and macOS 26's malloc reserves ranges at random places below that,
// so there they go above the guest's own regions (nx/runtime.h), still inside its 39 bits.
#if defined(__APPLE__)
constexpr uint64_t kHigh = 0x7A00000000ull;
#else
constexpr uint64_t kHigh = 0x5000000000ull;
#endif
constexpr uint64_t kArena = kHigh;
constexpr uint64_t kArenaSize = 1ull << 20;
constexpr uint64_t kStack = kHigh + 0x100000000ull;
constexpr uint64_t kStackSize = 256ull << 10;
// Where the timed calls' nx::CPU lives: the same address in every process and build, so its distance to the guest
// stack and arena (and with it any 4K aliasing between them) does not change from one measurement to the next.
constexpr uint64_t kTimedCpu = kHigh + 0x200000000ull;

std::vector<const bench::Module*>& modules() {
    static std::vector<const bench::Module*> m;
    return m;
}

struct Image {
    const bench::Module* mod;
    uint64_t base, size, data, text;  // data: offset of the writable part; text: end of the code
    std::vector<uint8_t> init;        // the writable part as loaded
    std::vector<nx::Fn> table[2];     // the runtime's function table (by offset / 4), per variant
};
std::vector<Image> g_images;
int g_variant = 0;  // 0 plain, 1 optimised: what nx::call runs

// The variant's tables, where nx::call and nx::call_inline look as they do in the runtime.
void select_variant(int v) {
    g_variant = v;
    for (size_t k = 0; k < g_images.size() && k < std::size(nx::dispatch_modules); k++)
        nx::dispatch_modules[k] = {g_images[k].base, g_images[k].text, g_images[k].table[v].data()};
}

bool map_fixed(uint64_t addr, uint64_t size) {
#if defined(_WIN32)
    return VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) ==
           reinterpret_cast<void*>(addr);
#elif defined(__APPLE__)
    // At that address or not at all, never over a mapping already there (mmap's address is only a hint on macOS).
    vm_address_t a = addr;
    const kern_return_t kr = vm_allocate(mach_task_self(), &a, size, VM_FLAGS_FIXED);
    if (kr != KERN_SUCCESS)
        std::fprintf(stderr, "cannot map %#llx (+%#llx): %s\n", static_cast<unsigned long long>(addr),
                     static_cast<unsigned long long>(size), mach_error_string(kr));
    return kr == KERN_SUCCESS;
#else
#if defined(MAP_FIXED_NOREPLACE)
    constexpr int kNoReplace = MAP_FIXED_NOREPLACE;
#else
    constexpr int kNoReplace = 0;  // a hint then: the address is checked below
#endif
    void* p = mmap(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | kNoReplace,
                   -1, 0);
    if (p != MAP_FAILED && p != reinterpret_cast<void*>(addr)) munmap(p, size);
    if (p != reinterpret_cast<void*>(addr))
        std::fprintf(stderr, "cannot map %#llx (+%#llx): %s\n", static_cast<unsigned long long>(addr),
                     static_cast<unsigned long long>(size), p == MAP_FAILED ? std::strerror(errno) : "in use");
    return p == reinterpret_cast<void*>(addr);
#endif
}

// ---- faults -----------------------------------------------------------------------------------------------------

// The run's landing point. Windows resumes the faulting thread in recover() (a plain function, so the cheap
// __builtin_setjmp form does); POSIX jumps from the signal handler, which sigsetjmp/siglongjmp are made for.
#if defined(_WIN32)
void* g_jb[5];
#define BENCH_SETJMP() __builtin_setjmp(g_jb)
#define BENCH_LONGJMP() __builtin_longjmp(g_jb, 1)
#else
sigjmp_buf g_jb;
#define BENCH_SETJMP() sigsetjmp(g_jb, 1)
#define BENCH_LONGJMP() siglongjmp(g_jb, 1)
#endif
volatile bool g_in_run = false;
volatile bool g_stack_overflow = false;  // the last fault overflowed the host stack (deep guest recursion)

// After a stack overflow Windows has to be asked to put the stack's guard page back, or the next one is fatal.
void after_fault() {
#if defined(_WIN32)
    if (g_stack_overflow) _resetstkoflw();
#endif
    g_stack_overflow = false;
}

[[noreturn]] __attribute__((noinline)) void recover() { BENCH_LONGJMP(); }

#if defined(_WIN32)
LONG WINAPI on_fault(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (!g_in_run) {
        if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW)
            std::fprintf(stderr, "fault %08lx outside a run at image+%#llx (address %p, thread %lu, sp %p)\n", code,
                         (unsigned long long)(uintptr_t(e->ExceptionRecord->ExceptionAddress) - uintptr_t(GetModuleHandleW(nullptr))),
                         reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]), GetCurrentThreadId(),
                         reinterpret_cast<void*>(e->ContextRecord->Rsp));
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_INT_OVERFLOW && code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    g_stack_overflow = code == EXCEPTION_STACK_OVERFLOW;
#if defined(_M_X64) || defined(__x86_64__)
    e->ContextRecord->Rip = reinterpret_cast<DWORD64>(&recover);
    e->ContextRecord->Rsp = (e->ContextRecord->Rsp & ~DWORD64(15)) - 8;
#else
    e->ContextRecord->Pc = reinterpret_cast<DWORD64>(&recover);
    e->ContextRecord->Sp &= ~DWORD64(15);
#endif
    return EXCEPTION_CONTINUE_EXECUTION;
}
void install_fault_handler() { AddVectoredExceptionHandler(1, on_fault); }

HANDLE g_main_thread;
void remember_main_thread() {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
}
// Ends a run that takes too long (random inputs can make a loop very long): the main thread resumes in recover().
void interrupt_main_thread() {
    if (SuspendThread(g_main_thread) == DWORD(-1)) return;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (g_in_run && GetThreadContext(g_main_thread, &ctx)) {
#if defined(_M_X64) || defined(__x86_64__)
        ctx.Rip = reinterpret_cast<DWORD64>(&recover);
        ctx.Rsp = (ctx.Rsp & ~DWORD64(15)) - 8;
#else
        ctx.Pc = reinterpret_cast<DWORD64>(&recover);
        ctx.Sp &= ~DWORD64(15);
#endif
        SetThreadContext(g_main_thread, &ctx);
    }
    ResumeThread(g_main_thread);
}
#else
void on_fault(int sig) {
    if (!g_in_run) {
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }
    recover();
}
void install_fault_handler() {
    // A stack of its own: random inputs make some functions call themselves without end, and a handler can't run on
    // the stack that overflowed.
    static char handler_stack[64 << 10];
    stack_t ss{};
    ss.ss_sp = handler_stack;
    ss.ss_size = sizeof handler_stack;
    sigaltstack(&ss, nullptr);
    struct sigaction sa {};
    sa.sa_handler = on_fault;
    sa.sa_flags = SA_NODEFER | SA_ONSTACK;
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGUSR1}) sigaction(s, &sa, nullptr);
}

pthread_t g_main_thread;
void remember_main_thread() { g_main_thread = pthread_self(); }
void interrupt_main_thread() { pthread_kill(g_main_thread, SIGUSR1); }
#endif

std::atomic<uint64_t> g_run_id{0};
std::atomic<int64_t> g_run_start{0};
int g_timeouts = 0;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

__attribute__((noinline)) bool run(nx::Fn fn, nx::CPU& c) {
    g_run_start = now_ms();
    g_run_id++;
    g_in_run = true;
    if (BENCH_SETJMP()) {
        g_in_run = false;
        after_fault();
        return false;
    }
    fn(c);
    g_in_run = false;
    return true;
}

// ---- random state -----------------------------------------------------------------------------------------------

uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

struct Rng {
    uint64_t s;
    uint64_t next() { return s = mix(s); }
    float unit() { return float(next() >> 40) / float(1 << 24); }  // [0, 1)
    float signed_unit() { return unit() * 2 - 1; }
};

void fill_arena(Rng& r) {
    auto* p = reinterpret_cast<uint8_t*>(kArena);
    for (uint64_t off = 0; off < kArenaSize; off += 16) {
        uint8_t* q = p + off;
        switch (r.next() % 5) {
        case 0:
        case 1:  // floats
            for (int k = 0; k < 4; k++) {
                float f = r.signed_unit() * 4;
                std::memcpy(q + 4 * k, &f, 4);
            }
            break;
        case 2:  // pointers into the arena
            for (int k = 0; k < 2; k++) {
                uint64_t v = kArena + ((r.next() % (kArenaSize / 2)) & ~uint64_t(15));
                std::memcpy(q + 8 * k, &v, 8);
            }
            break;
        case 3:  // small integers
            for (int k = 0; k < 4; k++) {
                uint32_t v = uint32_t(r.next() % 64);
                std::memcpy(q + 4 * k, &v, 4);
            }
            break;
        default:
            for (int k = 0; k < 2; k++) {
                uint64_t v = r.next();
                std::memcpy(q + 8 * k, &v, 8);
            }
        }
    }
}

uint64_t arena_ptr(Rng& r) { return kArena + ((r.next() % (kArenaSize / 2)) & ~uint64_t(15)); }

void random_state(nx::CPU& c, Rng& r) {
    c = nx::CPU{};
    for (int k = 0; k < 31; k++) {
        const uint64_t pick = r.next() % 10;
        c.x[k] = pick < 6 ? arena_ptr(r) : pick < 9 ? r.next() % 64 : r.next();
    }
    c.x[31] = kStack + kStackSize - 0x4000;
    c.x[29] = c.x[31] + 0x100;
    c.x[30] = 0x0BAD0BAD0ull;
    for (auto& v : c.v) {
        const uint64_t pick = r.next() % 4;
        for (int k = 0; k < 4; k++) {
            if (pick < 2) v.f32[k] = r.signed_unit() * 8;
            else v.u32[k] = uint32_t(r.next());
        }
        if (pick == 2) v.f64[0] = r.signed_unit() * 8, v.f64[1] = r.signed_unit();
    }
    nx::set_nzcv(c, uint32_t(r.next() & 15));
    fill_arena(r);
    std::memset(reinterpret_cast<void*>(kStack), 0xA5, kStackSize);
}

void recipe_state(nx::CPU& c, const char* recipe, Rng& r) {
    random_state(c, r);
    auto* arena = reinterpret_cast<uint8_t*>(kArena);
    const std::string k = recipe;
    for (uint64_t off = 0; off < kArenaSize; off += 4) {  // floats everywhere
        float f = r.signed_unit();
        std::memcpy(arena + off, &f, 4);
    }
    for (int n = 0; n < 8; n++) {
        c.x[n] = kArena + 0x1000 + uint64_t(n) * 0x1000;
        c.v[n] = nx::vzero();
        c.v[n].f32[0] = r.unit();
    }
    if (k == "f32") {
        c.v[0].f32[0] = r.signed_unit(), c.v[1].f32[0] = r.signed_unit();
    } else if (k == "memset") {
        c.x[1] = 0x5A, c.x[2] = 4096;
    } else if (k == "memmove") {
        c.x[1] = kArena + 0x20003, c.x[2] = 4096;
    } else if (k == "str") {
        for (int s = 0; s < 2; s++) {
            for (int n = 0; n < 255; n++) arena[0x1000 + s * 0x1000 + n] = uint8_t('a' + n % 26);
            arena[0x1000 + s * 0x1000 + 255] = 0;
        }
        c.x[2] = 255;
    } else if (k == "hash") {
        std::memset(arena + 0x1000, 0, 64);
        c.x[1] = kArena + 0x4000, c.x[2] = 1024;
    }
}

// ---- running both variants --------------------------------------------------------------------------------------

struct Snapshot {
    nx::CPU cpu;
    std::vector<uint8_t> arena, stack;
    std::vector<std::vector<uint8_t>> data;
    void take(const nx::CPU& c) {
        cpu = c;
        arena.assign(reinterpret_cast<uint8_t*>(kArena), reinterpret_cast<uint8_t*>(kArena) + kArenaSize);
        stack.assign(reinterpret_cast<uint8_t*>(kStack), reinterpret_cast<uint8_t*>(kStack) + kStackSize);
        data.resize(g_images.size());
        for (size_t k = 0; k < g_images.size(); k++) {
            auto* p = reinterpret_cast<uint8_t*>(g_images[k].base + g_images[k].data);
            data[k].assign(p, p + g_images[k].init.size());
        }
    }
    void restore(nx::CPU& c) const {
        c = cpu;
        std::memcpy(reinterpret_cast<void*>(kArena), arena.data(), kArenaSize);
        std::memcpy(reinterpret_cast<void*>(kStack), stack.data(), kStackSize);
        for (size_t k = 0; k < g_images.size(); k++)
            std::memcpy(reinterpret_cast<void*>(g_images[k].base + g_images[k].data), data[k].data(), data[k].size());
    }
};

std::atomic<uint64_t> g_progress{0};
std::atomic<const char*> g_current{""};

// A run longer than 3 s is ended as if it had faulted (both variants of a function then must be).
void watchdog() {
    uint64_t stopped = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const uint64_t id = g_run_id.load();
        if (g_in_run && id != stopped && now_ms() - g_run_start.load() > 3000) {
            stopped = id;
            g_timeouts++;
            interrupt_main_thread();
        }
    }
}

// Equal, or 32-bit words that are both NaN and differ only in the sign: the host compiler may move a negation
// across an operation that makes a default NaN (fnmul as (-a) * b), which changes only that sign.
bool same_words(const uint8_t* a, const uint8_t* b, size_t n, size_t* where) {
    if (!std::memcmp(a, b, n)) return true;
    for (size_t k = 0; k < n; k += 4) {
        uint32_t x = 0, y = 0;
        std::memcpy(&x, a + k, std::min<size_t>(4, n - k));
        std::memcpy(&y, b + k, std::min<size_t>(4, n - k));
        if (x == y) continue;
        const bool nans = (x & 0x7F800000u) == 0x7F800000u && (x & 0x7FFFFFu) && (x ^ y) == 0x80000000u;
        if (!nans) {
            while (a[k] == b[k]) k++;
            *where = k;
            return false;
        }
    }
    return true;
}

bool same_cpu(const nx::CPU& a, const nx::CPU& b, uint64_t results, bool flags, std::string& why) {
    char buf[256];
    for (int k = 0; k < 32; k++)
        if ((results >> k & 1) && a.x[k] != b.x[k]) {
            std::snprintf(buf, sizeof buf, "x%d %016" PRIx64 " vs %016" PRIx64, k, a.x[k], b.x[k]);
            why = buf;
            return false;
        }
    for (int k = 0; k < 32; k++) {
        size_t at = 0;
        if (!(results >> (32 + k) & 1)) continue;
        // (Only the low halves of v8-v15 are a callee's to keep; a function that has them restored may leave the rest.)
        const size_t bytes = results != ~0ull && k >= 8 && k < 16 ? 8 : 16;
        if (!same_words(a.v[k].u8, b.v[k].u8, bytes, &at)) {
            std::snprintf(buf, sizeof buf, "v%d %016" PRIx64 ":%016" PRIx64 " vs %016" PRIx64 ":%016" PRIx64, k,
                          a.v[k].u64[1], a.v[k].u64[0], b.v[k].u64[1], b.v[k].u64[0]);
            why = buf;
            return false;
        }
    }
    if (flags && nx::get_nzcv(a) != nx::get_nzcv(b)) {
        std::snprintf(buf, sizeof buf, "nzcv %" PRIx64 " vs %" PRIx64, nx::get_nzcv(a) >> 28, nx::get_nzcv(b) >> 28);
        why = buf;
        return false;
    }
    if (a.fpcr != b.fpcr || a.fpsr != b.fpsr || a.tpidr != b.tpidr) {
        why = "system registers";
        return false;
    }
    return true;
}

// The stack is compared from the entry SP up: what lies below it when the function has returned is free space (with
// --trust-abi a callee saves the stale nx::CPU copy of a callee-saved register there, which nothing reads back).
bool same_memory(const Snapshot& a, const Snapshot& b, uint64_t entry_sp, std::string& why) {
    auto cmp = [&](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y, const char* what, size_t from = 0) {
        size_t k = 0;
        if (same_words(x.data() + from, y.data() + from, x.size() - from, &k)) return true;
        k += from;
        char buf[128];
        std::snprintf(buf, sizeof buf, "%s byte %#zx: %02x vs %02x", what, k, x[k], y[k]);
        why = buf;
        return false;
    };
    if (!cmp(a.arena, b.arena, "arena") || !cmp(a.stack, b.stack, "stack", size_t(entry_sp - kStack))) return false;
    for (size_t k = 0; k < a.data.size(); k++)
        if (!cmp(a.data[k], b.data[k], "module data")) return false;
    return true;
}

int diff(int runs) {
    int failures = 0, tested = 0, faults = 0, fault_runs = 0;
    nx::CPU c{};
    Snapshot init, plain, opt;
    // Kept, with room for every text: random inputs let a function write into this program's heap, and the report of a
    // difference must not need a new block of it.
    std::string why;
    why.reserve(512);
    for (const Image& im : g_images) {
        for (size_t n = 0; n < im.mod->count; n++) {
            const bench::Fn& fn = im.mod->fns[n];
            g_current = fn.name;
            if (std::getenv("BENCH_VERBOSE")) std::fprintf(stderr, "%s+%#" PRIx64 " %s\n", im.mod->name, fn.off, fn.name);
            int fn_faults = 0;
            for (int it = 0; it < runs; it++) {
                Rng r{mix(fn.off * 1000003 + uint64_t(it))};
                for (const Image& other : g_images)
                    std::memcpy(reinterpret_cast<void*>(other.base + other.data), other.init.data(), other.init.size());
                random_state(c, r);
                c.x[30] = im.base + fn.off;  // a return address the stub can tell apart
                init.take(c);
                select_variant(0);
                const bool ok_p = run(fn.plain, c);
                plain.take(c);
                init.restore(c);
                select_variant(1);
                const bool ok_o = run(fn.opt, c);
                opt.take(c);
                g_progress++;
                why.clear();
                if (ok_p != ok_o) {
                    why = ok_p ? "only the optimised variant faulted" : "only the plain variant faulted";
                } else if (!ok_p) {
                    fn_faults++;
                    continue;
                } else if (!same_cpu(plain.cpu, opt.cpu, fn.results, im.mod->flags_exact, why) || !same_memory(plain, opt, init.cpu.x[31], why)) {
                } else {
                    continue;
                }
                std::printf("DIFF %s+%#" PRIx64 " %s run %d: %s\n", im.mod->name, fn.off, fn.name, it, why.c_str());
                failures++;
                break;
            }
            tested++;
            faults += fn_faults == runs;
            fault_runs += fn_faults;
        }
    }
    std::printf("diff: %d functions x %d runs, %d differ; %d always fault on random inputs (%d faulting runs, the "
                "same in both; %d ended after 3 s)\n",
                tested, runs, failures, faults, fault_runs, g_timeouts);
    return failures ? 1 : 0;
}

__attribute__((noinline)) void empty_fn(nx::CPU& c) { c.x[0] ^= 1; }

// Time this thread has run, in nanoseconds. Windows counts the thread's own cycles (QueryThreadCycleTime), so time
// the scheduler gives other processes is left out on a busy machine; the rate is measured once against the clock.
double thread_ns() {
#if defined(_WIN32)
    static const double ns_per_cycle = [] {
        ULONG64 c0 = 0, c1 = 0;
        if (!QueryThreadCycleTime(GetCurrentThread(), &c0)) return std::nan("");
        const auto t0 = std::chrono::steady_clock::now();
        volatile uint64_t spin = 0;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100)) spin = spin + 1;
        if (!QueryThreadCycleTime(GetCurrentThread(), &c1) || c1 <= c0) return std::nan("");
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        return ns / double(c1 - c0);
    }();
    ULONG64 cyc = 0;
    if (std::isfinite(ns_per_cycle) && QueryThreadCycleTime(GetCurrentThread(), &cyc))
        return double(cyc) * ns_per_cycle;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return std::nan("");
    const auto ticks = [](FILETIME time) { return double(time.dwHighDateTime) * 4294967296.0 + time.dwLowDateTime; };
    return 100 * (ticks(kernel) + ticks(user));
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return std::nan("");
    return double(ts.tv_sec) * 1e9 + double(ts.tv_nsec);
#endif
}

// Nanoseconds a call, the fastest of seven batches; the CPU state is copied in before each call.
__attribute__((noinline)) double time_loop(nx::Fn fn_in, const nx::CPU& init, double ms) {
    nx::Fn volatile fn = fn_in;  // a real call, as the game makes it
    nx::CPU& c = *reinterpret_cast<nx::CPU*>(kTimedCpu);
    c = init;
    uint64_t iters = 16;
    for (;;) {  // calibrate
        const double t0 = thread_ns();
        for (uint64_t k = 0; k < iters; k++) {
            c = init;
            fn(c);
        }
        const double el = (thread_ns() - t0) / 1e6;
        if (!std::isfinite(el) || el < 0) return std::nan("");
        if (el > ms / 10) {
            const double estimated = double(iters) * ((ms / 5) / el);
            if (estimated >= double(UINT64_MAX)) return std::nan("");
            iters = uint64_t(estimated) + 1;
            break;
        }
        if (iters > UINT64_MAX / 4) return std::nan("");
        iters *= 4;
    }
    double best = std::numeric_limits<double>::infinity();
    for (int rep = 0; rep < 7; rep++) {
        const double t0 = thread_ns();
        for (uint64_t k = 0; k < iters; k++) {
            c = init;
            fn(c);
        }
        const double elapsed = thread_ns() - t0;
        if (!std::isfinite(elapsed) || elapsed < 0) return std::nan("");
        best = std::min(best, elapsed / double(iters));
    }
    return best;  // the fastest batch: the least disturbed by other work on the machine
}

// time_loop, or NaN when a later call faults (the state it leaves in memory can lead a function astray).
__attribute__((noinline)) double time_one(nx::Fn fn, const nx::CPU& init, double ms) {
    g_run_start = now_ms();
    g_run_id++;
    g_in_run = true;
    if (BENCH_SETJMP()) {
        g_in_run = false;
        after_fault();
        return std::nan("");
    }
    const double t = time_loop(fn, init, ms);
    g_in_run = false;
    return t;
}

int time_all(double ms, size_t first, size_t count) {
    nx::CPU c{};
    const double base = time_one(empty_fn, c, ms);
    if (!std::isfinite(base)) {
        std::fprintf(stderr, "cannot measure the empty-call baseline\n");
        return 1;
    }
    std::printf("%-72s %10s %10s %8s\n", "function (recipe)", "plain ns", "opt ns", "speedup");
    if (count != SIZE_MAX) {
        size_t scheduled = 0;
        for (const Image& im : g_images)
            for (size_t n = 0; n < im.mod->count; ++n)
                if (std::strcmp(im.mod->fns[n].recipe, "random") != 0) ++scheduled;
        // The wrapper needs to know whether to start another process even if this function stops the harness.
        if (first < scheduled && count < scheduled - first) std::puts("more");
    }
    double sum_p = 0, sum_o = 0;
    int n_timed = 0;
    size_t index = 0;
    for (const Image& im : g_images) {
        for (size_t n = 0; n < im.mod->count; n++) {
            const bench::Fn& fn = im.mod->fns[n];
            if (!std::strcmp(fn.recipe, "random")) continue;
            if (index++ < first) continue;
            if (index - first > count) return 0;
            g_current = fn.name;
            Rng r{mix(fn.off)};
            recipe_state(c, fn.recipe, r);
            Snapshot init;
            init.take(c);
            select_variant(0);
            if (!run(fn.plain, c)) {
                std::printf("%-72s faults with its recipe\n", fn.name);
                continue;
            }
            double tp = HUGE_VAL, to = HUGE_VAL;
            for (int round = 0; round < 3; round++) {  // alternated, so both see the same machine
                init.restore(c);
                select_variant(0);
                const double plain = time_one(fn.plain, init.cpu, ms) - base;
                if (plain > 0 && std::isfinite(plain)) tp = std::min(tp, plain);
                init.restore(c);
                select_variant(1);
                const double optimized = time_one(fn.opt, init.cpu, ms) - base;
                if (optimized > 0 && std::isfinite(optimized)) to = std::min(to, optimized);
            }
            init.restore(c);
            if (!std::isfinite(tp) || !std::isfinite(to)) {
                std::printf("%-72s no reliable timing above baseline\n", fn.name);
                continue;
            }
            char label[96];
            std::snprintf(label, sizeof label, "%.60s (%s)", fn.name, fn.recipe);
            std::printf("%-72s %10.1f %10.1f %7.2fx\n", label, tp, to, tp / to);
            sum_p += tp, sum_o += to, n_timed++;
            g_progress++;
        }
    }
    if (n_timed) std::printf("total of %d: %.1f ns -> %.1f ns, %.2fx (empty call %.1f ns, subtracted)\n", n_timed, sum_p, sum_o, sum_p / sum_o, base);
    return 0;
}

// The random sample (typical game code: object methods that call others) from the differential test's state: each
// function that returns from it without a fault in under a millisecond, timed plain and optimised. One line each,
// `T <index> <plain ns> <opt ns> <name>`, from the index `first` on; tools/bench/sample.py runs it, starts it again
// past a function whose random pointers broke the harness itself, and sums up.
int time_sample(double ms, size_t first) {
    nx::CPU c{};
    const double base = time_one(empty_fn, c, ms);
    if (!std::isfinite(base)) {
        std::fprintf(stderr, "cannot measure the empty-call baseline\n");
        return 1;
    }
    size_t index = 0;
    for (const Image& im : g_images) {
        for (size_t n = 0; n < im.mod->count; n++) {
            const bench::Fn& fn = im.mod->fns[n];
            if (std::strcmp(fn.recipe, "random")) continue;
            if (index++ < first) continue;
            g_current = fn.name;
            std::printf("S %zu\n", index - 1);
            Rng r{mix(fn.off * 1000003)};
            for (const Image& other : g_images)
                std::memcpy(reinterpret_cast<void*>(other.base + other.data), other.init.data(), other.init.size());
            random_state(c, r);
            c.x[30] = im.base + fn.off;
            Snapshot init;
            init.take(c);
            select_variant(0);
            const int64_t t0 = now_ms();
            if (!run(fn.plain, c) || now_ms() - t0 > 1) continue;
            init.restore(c);
            const double tp = time_one(fn.plain, init.cpu, ms) - base;
            init.restore(c);
            select_variant(1);
            const double to = time_one(fn.opt, init.cpu, ms) - base;
            init.restore(c);
            g_progress++;
            if (!(tp >= 5) || !(to > 0)) continue;  // faulted, or below what the copy of the state lets us see
            std::printf("T %zu %.2f %.2f %s+%" PRIx64 " %s\n", index - 1, tp, to, im.mod->name, fn.off, fn.name);
        }
    }
    std::printf("E\n");
    return 0;
}

}  // namespace

bench::Register::Register(const bench::Module& m) { modules().push_back(&m); }

void bench::stub(nx::CPU& c, uint64_t target, uint64_t reads) {
    uint64_t h = mix(target);
    for (int k = 0; k < 8; k++)
        h = mix(h ^ (reads >> k & 1 ? c.x[k] : 0) ^ (reads >> (32 + k) & 1 ? mix(c.v[k].u64[0]) : 0));
    c.x[0] = kArena + ((h % (kArenaSize / 2)) & ~uint64_t(15));
    for (int k = 1; k < 19; k++) c.x[k] = k == 1 ? (h & 0xFF) : mix(h + uint64_t(k));
    c.v[0] = nx::vzero();
    c.v[0].f32[0] = float(h >> 40) / float(1 << 24);
    for (int k = 1; k < 32; k++) {
        if (k >= 8 && k < 16) {
            c.v[k].u64[1] = mix(h ^ uint64_t(k));  // only the low halves of v8-v15 are kept
            continue;
        }
        c.v[k].u64[0] = mix(h + 100 + uint64_t(k)), c.v[k].u64[1] = mix(h + 200 + uint64_t(k));
    }
    nx::set_nzcv(c, uint32_t(h >> 60));
}

namespace nx {

void call(CPU& c, uint64_t target) {  // as the runtime's: the modules' tables, then what is not lifted here
    for (const Image& im : g_images) {
        const uint64_t off = target - im.base;
        if (off < im.text) {
            if (const Fn fn = im.table[g_variant][off >> 2]) return fn(c);
            break;
        }
    }
    bench::stub(c, target);
}

static uint64_t g_target = 0;  // (one thread runs lifted code here)
Fn target_of(CPU&, uint64_t target) {
    g_target = target;
    return [](CPU& c) { call(c, g_target); };
}
Fn import_of(CPU& c, Import& import) { return target_of(c, ld<uint64_t>(import.slot)); }

[[noreturn]] void unimpl(CPU&, uint64_t pc, const char* what) {
    if (g_in_run) recover();
    std::fprintf(stderr, "unimplemented at %" PRIx64 ": %s\n", pc, what);
    std::abort();
}

void svc(CPU& c, uint32_t, uint64_t) { c.x[0] = 0; }
uint64_t mrs(CPU&, uint32_t) { return 0; }
void msr(CPU&, uint32_t, uint64_t) {}
void trace_sp(CPU&, uint64_t) {}

}  // namespace nx

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: bench <out dir> diff [runs] | time [ms] [start] [count] | sample [ms] [start]\n");
        return 2;
    }
    const std::string dir = argv[1], mode = argv[2];
    int runs = 16;
    double milliseconds = mode == "time" ? 200.0 : 20.0;
    size_t first = 0, count = SIZE_MAX;
    if (mode == "diff") {
        const auto value = argc > 3 ? qilin::rt::parse_integer<int>(argv[3]) : std::optional{runs};
        if (argc > 4 || !value || *value <= 0) {
            std::fprintf(stderr, "diff expects a positive run count\n");
            return 2;
        }
        runs = *value;
    } else if (mode == "time" || mode == "sample") {
        const auto duration = argc > 3 ? qilin::rt::parse_finite_real(argv[3]) : std::optional{milliseconds};
        const auto start = argc > 4 ? qilin::rt::parse_integer<size_t>(argv[4]) : std::optional{first};
        const auto length = argc > 5 ? qilin::rt::parse_integer<size_t>(argv[5]) : std::optional{count};
        if (argc > (mode == "time" ? 6 : 5) || !duration || *duration <= 0 || !start || !length || *length == 0) {
            std::fprintf(stderr, "timing expects a positive duration, nonnegative start and positive count\n");
            return 2;
        }
        milliseconds = *duration;
        first = *start;
        count = *length;
    } else {
        std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
        return 2;
    }
    if (modules().empty() || modules().size() > std::size(nx::dispatch_modules)) {
        std::fprintf(stderr, "invalid number of benchmark modules\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    install_fault_handler();
    remember_main_thread();
    if (!map_fixed(kArena, kArenaSize) || !map_fixed(kStack, kStackSize) ||
        !map_fixed(kTimedCpu, (sizeof(nx::CPU) + 0xFFFF) & ~uint64_t(0xFFFF))) {
        std::fprintf(stderr, "cannot map the arena and stack\n");
        return 2;
    }
    for (const bench::Module* m : modules()) {
        const std::string base = dir + "/" + m->name;
        std::ifstream layout(base + ".layout.txt");
        uint64_t load = 0, size = 0, data = 0, text = 0;
        if (!(layout >> std::hex >> load >> size >> data >> text) ||
            !(layout >> std::ws).eof() || load != m->base || size == 0 || size > nx::kModuleSize ||
            size % 0x1000 || load > UINT64_MAX - size || data > size || text == 0 || text > size || text % 4) {
            std::fprintf(stderr, "cannot read %s.layout.txt\n", base.c_str());
            return 2;
        }
        for (size_t k = 0; k < m->count; ++k) {
            const bench::Fn& fn = m->fns[k];
            if (fn.off % 4 || fn.off >= text) {
                std::fprintf(stderr, "%s has a function outside its text range\n", m->name);
                return 2;
            }
        }
        std::ifstream image(base + ".img", std::ios::binary | std::ios::ate);
        if (!image || image.tellg() != static_cast<std::streamoff>(size) || !image.seekg(0)) {
            std::fprintf(stderr, "cannot read %s.img\n", base.c_str());
            return 2;
        }
        if (!map_fixed(load, size)) {
            std::fprintf(stderr, "cannot map %s at %" PRIx64 "\n", m->name, load);
            return 2;
        }
        if (!image.read(reinterpret_cast<char*>(load), static_cast<std::streamsize>(size)) ||
            image.peek() != std::char_traits<char>::eof() || image.bad()) {
            std::fprintf(stderr, "cannot read %s.img\n", base.c_str());
            return 2;
        }
        Image im{m, load, size, data, text, {}, {}};
        im.init.assign(reinterpret_cast<uint8_t*>(load + data), reinterpret_cast<uint8_t*>(load + size));
        for (int v = 0; v < 2; v++) {
            im.table[v].assign(text / 4 + 1, nullptr);
            for (size_t k = 0; k < m->count; k++) im.table[v][m->fns[k].off / 4] = v ? m->fns[k].opt : m->fns[k].plain;
        }
        g_images.push_back(std::move(im));
        std::printf("%s: %zu functions, optimised with %s\n", m->name, m->count, m->options);
    }
    select_variant(0);
    std::thread(watchdog).detach();
    if (mode == "diff") return diff(runs);
#if defined(_WIN32)
    if (mode == "time" || mode == "sample") SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif
    if (mode == "time") return time_all(milliseconds, first, count);
    return time_sample(milliseconds, first);
}
