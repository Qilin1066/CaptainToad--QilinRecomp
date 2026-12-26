// Host runtime: memory map, module loader/linker, dispatch, HLE registry, logging.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

#include <nx/cpu.h>
#include <nx/module.h>

namespace nx {

// ---- logging --------------------------------------------------------------------------------------------------

void log(const char* fmt, ...);
void flush_log();
void set_log_file(const std::string& path);  // where log() also writes, from the next line on
[[noreturn]] void fatal(const char* fmt, ...);
extern bool g_trace;  // verbose tracing (NX_TRACE=1)

// ---- address space --------------------------------------------------------------------------------------------
// Guest pointers are host pointers. Everything the guest can see lives in these reserved ranges.

constexpr uint64_t kAddressSpaceBase = 0x0008000000ull;
constexpr uint64_t kAddressSpaceSize = 0x7FF8000000ull;  // 39-bit, like an application on Horizon
constexpr uint64_t kModuleBase = NX_BASE;  // main; sdk at +0x10000000 (NX_BASE, nx/cpu.h: generated code adds to it)
constexpr uint64_t kHeapMax = 0x180000000ull;  // 6 GiB
constexpr uint64_t kStackSize = 0x100000000ull;
constexpr uint64_t kKernelSize = 0x100000000ull;
constexpr uint64_t kThunkSize = 0x100000ull;
constexpr uint64_t kModuleSize = 0x20000000ull;

// Where the guest's other ranges go: the guest learns each from svcGetInfo, and nothing generated is built for one,
// so memory_init picks, at start, the first of the platform's layouts (kLayouts, preferred first) that fits the
// host's address space and touches nothing the system mapped before main (layout.hpp). Every range stays inside
// Horizon's 39 bits (kAddressSpaceBase..+kAddressSpaceSize).
struct Layout {
    const char* name;
    uint64_t heap, alias, alias_size, stack, kernel, thunk;
};
// Linux, Windows and Android (all four are tried on each, in kLayouts' order):
// "standard": everything above the modules, the alias at 0x58..0x68. Where the host has 47 or 48 bits (x86-64,
// Windows, most arm64 Linux) or 42 (64 KiB pages, 2 levels) nothing of the system's comes near.
// "low alias": the alias below the modules. A 39-bit arm64 address space (Android; Linux with 4 KiB pages and 3
// levels, as on a Raspberry Pi's and other boards' kernels) puts a position-independent program at a random address
// from about 0x55_5555_0000 to 0x65_5555_0000 (2/3 of the space, randomized by up to 64 GiB), inside 0x58..0x68: a
// Galaxy S23 refused the alias there ("the range is in use", app_process64 at 0x5f_0972_b000). Below the modules
// nothing is mapped (ART keeps to the low 4 GiB). The heap, stack, kernel and thunks stay below 0x70_0000_0000: a
// 39-bit space maps the process's libraries, heap and stack from its top (0x7F_FFFF_FFFF) down.
// "below the modules": all of it in 0x1_0000_0000..0x16_0010_0000, for when 0x50..0x70 is taken as well.
// "between": all of it in 0x41_0000_0000..0x55_0010_0000, for a 39-bit space with the legacy layout (an unlimited
// stack, `ulimit -s unlimited`), whose libraries go upward from a quarter of it (0x20_0000_0000, randomized by up to
// 64 GiB), with the program high.
// (name; heap, alias, alias size; stack, kernel, thunks)
inline constexpr Layout kLayoutStandard{"standard",          0x5000000000ull, 0x5800000000ull, 0x1000000000ull,
                                        0x6800000000ull,     0x6A00000000ull, 0x6F00000000ull};
inline constexpr Layout kLayoutLowAlias{"low alias",         0x5000000000ull, 0x2000000000ull, 0x1000000000ull,
                                        0x6800000000ull,     0x6A00000000ull, 0x6F00000000ull};
inline constexpr Layout kLayoutBelow{"below the modules",    0x1100000000ull, 0x0100000000ull, 0x1000000000ull,
                                     0x1300000000ull,        0x1400000000ull, 0x1600000000ull};
inline constexpr Layout kLayoutBetween{"between",            0x5100000000ull, 0x4100000000ull, 0x1000000000ull,
                                       0x5300000000ull,      0x5400000000ull, 0x5500000000ull};
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_OSX
// macOS: the modules at 0x3_0000_0000 (NX_BASE); the rest in 0x70_0000_0000 and up, still inside Horizon's 39 bits.
// macOS 26's malloc reserves a 12 GiB range (no access) at a random place in 0x4_0000_0000..0xF_FFFF_FFFF before
// main, where these were; should it ever cover the modules, the game starts again (main.cpp).
inline constexpr Layout kLayouts[] = {{"macOS", 0x7800000000ull, 0x7000000000ull, 0x400000000ull, 0x7400000000ull,
                                       0x7500000000ull, 0x7700000000ull}};
#elif defined(__APPLE__)
// iOS: only 0x3_0000_0000..0xF_FFFF_FFFF is free below 0x70_0000_0000 (see NX_BASE).
inline constexpr Layout kLayouts[] = {{"iOS", 0x400000000ull, 0x600000000ull, 0x400000000ull, 0xA00000000ull,
                                       0xB00000000ull, 0xE00000000ull}};
#elif defined(__ANDROID__)
// Android is always 39-bit on arm64, its zygote's program often where "standard" puts the alias: its own first.
inline constexpr Layout kLayouts[] = {kLayoutLowAlias, kLayoutBelow, kLayoutBetween, kLayoutStandard};
#else
inline constexpr Layout kLayouts[] = {kLayoutStandard, kLayoutLowAlias, kLayoutBelow, kLayoutBetween};
#endif
// The layout in use: kLayouts[0] until memory_init picks one (before the guest or anything that reads these runs),
// then fixed for the session. Read through the names below.
inline Layout g_layout = kLayouts[0];
inline const uint64_t& kHeapBase = g_layout.heap;
inline const uint64_t& kAliasBase = g_layout.alias;
inline const uint64_t& kAliasSize = g_layout.alias_size;
inline const uint64_t& kStackBase = g_layout.stack;
inline const uint64_t& kKernelBase = g_layout.kernel;
inline const uint64_t& kThunkBase = g_layout.thunk;
// kKernelBase: TLS pages, main thread stack (memory we hand out). kThunkBase: HLE function addresses (never mapped).

void memory_init();
// memory_init, reporting instead of stopping: false with the reason (memory_init's message: what is in the way, the
// host's address space) if no layout's ranges could be reserved.
bool memory_try_init(char* problem, size_t size);
// After memory_init: the layout picked and the host's address space ("standard layout, 47-bit address space"), and
// anything of note (Windows: the program moved by Mandatory ASLR), for the log.
std::string memory_summary();
bool commit(uint64_t addr, uint64_t size);   // make [addr, addr+size) read/write
// For a stop's last words: the advice when the system has refused memory in this run ("" when it hasn't). What stops
// the game then is only what tripped over it.
const char* out_of_memory_advice();
void decommit(uint64_t addr, uint64_t size);
// Called before memory is given back, on the thread that does (the renderer's reading ahead). Set before the game starts.
void on_decommit(void (*leaving)(uint64_t addr, uint64_t size));
uint64_t kernel_alloc(uint64_t size, uint64_t align = 0x1000);  // from the kernel region
uint64_t kernel_region_used();                                  // bytes kernel_alloc has handed out

// Horizon memory states for QueryMemory.
enum MemState : uint32_t {
    kMemFree = 0x00,
    kMemCode = 0x03,
    kMemCodeData = 0x04,
    kMemHeap = 0x05,
    kMemStatic = 0x0C,  // module ro/data seen as static
    kMemStack = 0x0B,
    kMemThreadLocal = 0x0C,
    kMemAlias = 0x0E,
    kMemInaccessible = 0x10,
};
void vm_set(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm);
struct VmInfo {
    uint64_t addr, size;
    uint32_t state, perm;
};
VmInfo vm_query(uint64_t addr);

// ---- modules --------------------------------------------------------------------------------------------------

struct LoadedModule {
    const ModuleInfo* info;
    uint64_t base, size;
    Fn* table;  // text offset / 4 -> function
};

// Reads each module's NSO from `exefs_dir`, maps it at its base and links all of them.
// `game`: the --game folder, where a function that the lift left out is noted when it is called (left_out.hpp).
void load_modules(const ModuleInfo* const* mods, size_t count, const std::string& exefs_dir, const std::string& game = {});
uint64_t find_symbol(const char* name);  // 0 when not found
// The modules' tables are as they will stay (hooks put in): calls take the quick way from now on, and a later change of a
// table's entry is not seen by them.
void seal_functions();
const LoadedModule* module_at(uint64_t addr);
std::string describe(uint64_t addr);  // "sdk+0x1234 (symbol+0x10)"

// ---- HLE ------------------------------------------------------------------------------------------------------

using HleFn = void (*)(CPU&);
struct HleRegistrar {
    HleRegistrar(const char* name, HleFn fn);
};
#define NX_HLE_CAT2(a, b) a##b
#define NX_HLE_CAT(a, b) NX_HLE_CAT2(a, b)
#define NX_HLE(sym, fn) static ::nx::HleRegistrar NX_HLE_CAT(hle_reg_, __LINE__)(sym, fn)

uint64_t hle_address(const char* name);  // thunk address; unknown names get a logging stub
// TOAD_STUB_REPORT=1: every call that reaches something only stubbed (an unresolved import, an NVN proc not
// implemented, a no-op NVN call, a service or command with no implementation, an unhandled SVC, a fake applet) is
// counted under (kind, name); stub_report() logs one line per name, busiest first, once, as the program ends.
bool stub_report_enabled();
void stub_hit(const char* kind, std::string_view name);
void stub_report();
uint64_t hle_address_or(const char* name, HleFn fallback);  // unknown names get `fallback`
const char* hle_current_name();  // an HLE function, before it calls into the guest: the name its thunk was made for
HleFn hle_lookup(const char* name);
// Player 1's buttons (NpadButton bits) as the game last read them through hid: after the overlay and remapping took
// what they use, so what the game itself sees. 0 before the first read.
uint64_t hid_buttons();

// Call guest code at `addr` on context c (args already in x0..).
inline void guest_call(CPU& c, uint64_t addr) { call(c, addr); }

// ---- kernel ---------------------------------------------------------------------------------------------------

extern std::atomic<uint64_t> g_frame;  // frames presented so far (vkQueuePresentKHR)

void kernel_init();
uint32_t create_main_thread(uint64_t stack_size);  // the calling host thread becomes it
CPU& current_cpu();
uint64_t system_tick();
// A file the game can open under a mount, served from memory; it takes precedence over a real file of the same path.
void add_virtual_file(const std::string& path, std::string data);
// The contents of a real game file under the data folder ("" if missing).
std::string read_game_file(const std::string& relative_to_romfs);

}  // namespace nx
