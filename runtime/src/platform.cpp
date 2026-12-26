// The runtime core's host layer (platform.hpp): Windows and POSIX.
#include "platform.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <thread>
#include <vector>

#include <nx/runtime.h>
#include <qilin/host/crash_report.hpp>
#include <qilin/host/short_memory.hpp>
#include <qilin/path.hpp>
#include <qilin/rt/game_priority.hpp>
#include <qilin/rt/page_watch.hpp>

#include "layout.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#include <psapi.h>
#else
#include <pthread.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <dlfcn.h>
#endif
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__) || defined(__ANDROID__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#endif

namespace nx::plat {

namespace {
void (*guest_exit_cleanup)() = nullptr;

bool readable_file_range(FILE* file, int64_t offset, const void* buffer, uint64_t bytes, std::error_code* error) {
    if (error) error->clear();
    if (file && offset >= 0 && (!bytes || buffer) && bytes <= SIZE_MAX &&
        bytes <= uint64_t(INT64_MAX - offset)) return true;
    if (error) *error = std::make_error_code(std::errc::invalid_argument);
    return false;
}
}  // namespace

void set_guest_exit_cleanup(void (*cleanup)()) { guest_exit_cleanup = cleanup; }

void exit_guest() {
    if (guest_exit_cleanup) guest_exit_cleanup();
    exit_process(0);
}

// Room for the fault handler once a thread's stack has overflowed (deep recursion in the game's code): without it
// the report of the overflow overflows again and the game ends with nothing in its log. Each thread start_thread
// starts, and the thread that sets the handler.
void prepare_fault_stack() {
#if defined(_WIN32)
    ULONG reserve = 64u << 10;
    SetThreadStackGuarantee(&reserve);
#else
    struct AltStack {
        stack_t s{};
        AltStack() {
            s.ss_size = 64u << 10;
            s.ss_sp = std::malloc(s.ss_size);
            if (s.ss_sp && sigaltstack(&s, nullptr) != 0) std::free(s.ss_sp), s.ss_sp = nullptr;
        }
        ~AltStack() {
            if (!s.ss_sp) return;
            stack_t off{};
            off.ss_flags = SS_DISABLE;
            sigaltstack(&off, nullptr);
            std::free(s.ss_sp);
        }
    };
    thread_local AltStack stack;
    (void)stack;
#endif
}

#if defined(_WIN32)

bool reserve(uint64_t addr, uint64_t size) {
    void* p = VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_RESERVE, PAGE_NOACCESS);
    if (p == reinterpret_cast<void*>(addr)) return p != nullptr;
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    return false;
}

// VirtualQuery: every allocation (reserved or committed) in [lo, hi); the tag is its type (MEM_IMAGE, MEM_MAPPED,
// MEM_PRIVATE), the protection that of its first pages.
std::string mappings(uint64_t lo, uint64_t hi) {
    std::string out;
    uint64_t at = lo;
    while (at < hi) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof info) != sizeof info) break;
        const uint64_t start = reinterpret_cast<uint64_t>(info.BaseAddress), end = start + info.RegionSize;
        if (end <= at) break;
        if (info.State != MEM_FREE) {
            char line[128];
            std::snprintf(line, sizeof line, "  mapped %#llx..%#llx tag %#lx protection %#lx\n",
                          static_cast<unsigned long long>(start), static_cast<unsigned long long>(end),
                          static_cast<unsigned long>(info.Type), static_cast<unsigned long>(info.Protect));
            out += line;
        }
        at = end;
    }
    return out;
}

void release(uint64_t addr, uint64_t size) {
    qilin::rt::page_watch_open(reinterpret_cast<void*>(addr), size);
    (void)size;  // (MEM_RELEASE: the whole reservation, size 0)
    VirtualFree(reinterpret_cast<void*>(addr), 0, MEM_RELEASE);
}

namespace {
std::string utf8_of(const wchar_t* text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    out.resize(size_t(n - 1));
    return out;
}

// The program's own path (C:\...\captaintoad.exe).
std::wstring program_path() {
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    path.resize(n < path.size() ? n : 0);
    return path;
}

// Where the program's file asks to be loaded (its header's ImageBase, read from the file: the loaded copy's header
// may be rewritten when Windows moves it); 0 when it can't be read. `dynamic`: the program was built with ASLR.
uint64_t preferred_base(const std::wstring& path, bool& dynamic) {
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 0;
    uint8_t head[4096] = {};
    DWORD got = 0;
    const bool read = ReadFile(f, head, sizeof head, &got, nullptr) != 0;
    CloseHandle(f);
    if (!read || got < sizeof(IMAGE_DOS_HEADER)) return 0;
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, head, sizeof dos);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
        size_t(dos.e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > got)
        return 0;
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, head + dos.e_lfanew, sizeof nt);
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    dynamic = (nt.OptionalHeader.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) != 0;
    return nt.OptionalHeader.ImageBase;
}
}  // namespace

// Whole allocations (VirtualQuery's regions joined by allocation base): a program or library by its path, other
// memory by its kind.
std::vector<Mapped> mapped(uint64_t lo, uint64_t hi) {
    std::vector<Mapped> out;
    uint64_t at = lo;
    while (at < hi) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof info) != sizeof info) break;
        const uint64_t start = reinterpret_cast<uint64_t>(info.BaseAddress), end = start + info.RegionSize;
        if (end <= at) break;
        at = end;
        if (info.State == MEM_FREE) continue;
        const uint64_t base = reinterpret_cast<uint64_t>(info.AllocationBase);
        if (!out.empty() && out.back().end == start && out.back().start == base) {
            out.back().end = end;
            continue;
        }
        std::string what;
        if (info.Type == MEM_IMAGE) {
            wchar_t path[1024] = {};
            if (GetModuleFileNameW(reinterpret_cast<HMODULE>(info.AllocationBase), path, DWORD(std::size(path))))
                what = utf8_of(path);
            if (what.empty()) what = "(a program or library)";
        } else {
            what = info.Type == MEM_MAPPED ? "(a mapped file or shared memory)" : "(the process's own memory)";
        }
        out.push_back({base < start ? base : start, end, std::move(what)});
    }
    return out;
}

uint64_t address_top() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const uint64_t highest = reinterpret_cast<uint64_t>(info.lpMaximumApplicationAddress);
    uint64_t top = 1;
    while (top && top <= highest) top <<= 1;
    return top;
}

// Exploit protection's "Force randomization for images" (Mandatory ASLR) relocates a program built without ASLR, as
// the game is (CMakeLists.txt, toad_fixed_base), and turns on bottom-up randomization for it: its thread stacks and
// heaps then land anywhere in the first TiB, where the guest's ranges go.
std::string address_space_advice(bool failed) {
    const std::wstring path = program_path();
    // A program built with ASLR is moved, and its memory randomized, by its own choice: not Exploit protection's.
    bool dynamic = false;
    const uint64_t preferred = preferred_base(path, dynamic);
    const bool moved = !dynamic && preferred && preferred != reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
    // GetProcessMitigationPolicy (Windows 8 and later; MinGW's headers declare it only for a newer _WIN32_WINNT than
    // theirs), ProcessASLRPolicy (1): PROCESS_MITIGATION_ASLR_POLICY's flags, bit 0 EnableBottomUpRandomization and
    // bit 1 EnableForceRelocateImages. Neither is on for a program built without ASLR unless Exploit protection says.
    bool forced = false;
    using GetPolicy = BOOL(WINAPI*)(HANDLE, int, void*, SIZE_T);
    GetPolicy get_policy = nullptr;
    if (const HMODULE kernel = GetModuleHandleW(L"kernel32.dll")) {
        const FARPROC found = GetProcAddress(kernel, "GetProcessMitigationPolicy");
        static_assert(sizeof get_policy == sizeof found);
        std::memcpy(&get_policy, &found, sizeof get_policy);  // (no cast between unrelated function types)
    }
    DWORD aslr = 0;
    if (!dynamic && get_policy && get_policy(GetCurrentProcess(), 1, &aslr, sizeof aslr)) forced = (aslr & 3) != 0;
    std::string exe = utf8_of(path.c_str());
    if (const size_t slash = exe.find_last_of("\\/"); slash != std::string::npos) exe.erase(0, slash + 1);
    if (exe.empty()) exe = "the game's program";
    const std::string where =
        "In Windows Security, open App & browser control > Exploit protection settings > Program settings, add " + exe +
        " (Add program to customize > By program name), and set \"Force randomization for images (Mandatory ASLR)\" and "
        "\"Randomize memory allocations (Bottom-up ASLR)\" to Off there, with \"Override system settings\" ticked. Then "
        "start the game again.";
    if (moved || forced) {
        if (!failed)
            return "Windows' Exploit protection moves " + exe +
                   " in memory (Mandatory ASLR); the game's memory was placed all the same, but should the game stop "
                   "at start: " + where;
        return "Windows' Exploit protection moves " + exe +
               " in memory (\"Force randomization for images (Mandatory ASLR)\" is on for it), which scatters its own "
               "memory over the addresses the game needs. " + where;
    }
    if (!failed) return {};
    return "If Windows' Exploit protection has \"Force randomization for images (Mandatory ASLR)\" or \"Randomize "
           "memory allocations (Bottom-up ASLR)\" on for every program, add an exception for " + exe + ". " + where;
}

bool commit(uint64_t addr, uint64_t size) {
    qilin::rt::page_watch_open(reinterpret_cast<void*>(addr), size);
    return VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void decommit(uint64_t addr, uint64_t size) {
    qilin::rt::page_watch_open(reinterpret_cast<void*>(addr), size);
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type"
#endif
    VirtualFree(reinterpret_cast<void*>(addr), size, MEM_DECOMMIT);
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
}

namespace {
struct Start {
    ThreadFn fn;
    void* arg;
};
DWORD WINAPI thread_entry(LPVOID p) {
    Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    prepare_fault_stack();
    s.fn(s.arg);
    return 0;
}
}  // namespace

void start_thread(ThreadFn fn, void* arg, size_t stack_size) {
    Start* start = new Start{fn, arg};
    HANDLE h = nullptr;
    while (!(h = CreateThread(nullptr, stack_size, thread_entry, start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))) {
        // Not passed over: a guest thread that never starts leaves the game waiting on it for good (a black or
        // frozen window with nothing in the log).
        const DWORD error = GetLastError();
        if (qilin::host::wait_for_memory()) continue;  // (memory short for a moment: tried again for up to two seconds)
        delete start;
        nx::fatal("can't start a thread (a %zu MB stack): %s (Windows error %lu); close other programs and start the "
                  "game again", stack_size >> 20, std::system_category().message(int(error)).c_str(),
                  static_cast<unsigned long>(error));
    }
    CloseHandle(h);
}

void exit_thread() { ExitThread(0); }

void exit_process(int code) {
    nx::stub_report();
    nx::flush_log();  // (the lines still waiting for the log's writer)
    std::fflush(nullptr);
    ExitProcess(UINT(code));
}

void set_thread_name(const char* name) {
    if (!name) return;
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, nullptr, 0);
    if (!count) return;
    std::wstring wide(static_cast<size_t>(count), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide.data(), count))
        SetThreadDescription(GetCurrentThread(), wide.c_str());
}

void game_thread() { qilin::rt::raise_game_thread(); }

int64_t current_thread_id() { return int64_t(GetCurrentThreadId()); }

FILE* fopen_utf8(const std::string& path, const char* mode) {
    std::wstring m(mode, mode + std::char_traits<char>::length(mode));
    return _wfopen(qilin::native_path(path).c_str(), m.c_str());
}

uint64_t read_at(FILE* f, int64_t offset, void* buffer, uint64_t size, std::error_code* error) {
    if (!readable_file_range(f, offset, buffer, size, error) || !size) return 0;
    const qilin::rt::SystemWrite written(buffer, size);  // (into memory whose pages may be watched)
    struct FileLock {
        FILE* file;
        explicit FileLock(FILE* input) : file(input) { _lock_file(file); }
        ~FileLock() { _unlock_file(file); }
    } lock(f);
    const HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f)));
    // Reads on a synchronous Windows handle can move its cursor even with
    // an explicit offset. Preserve the position used by any buffered reads.
    LARGE_INTEGER previous{};
    if (!SetFilePointerEx(h, LARGE_INTEGER{}, &previous, FILE_CURRENT)) {
        if (error) error->assign(static_cast<int>(GetLastError()), std::system_category());
        return 0;
    }
    uint64_t done = 0;
    while (done < size) {
        OVERLAPPED o{};
        const uint64_t at = uint64_t(offset) + done;
        o.Offset = DWORD(at);
        o.OffsetHigh = DWORD(at >> 32);
        DWORD chunk = DWORD(std::min<uint64_t>(size - done, 1u << 30)), got = 0;
        if (!ReadFile(h, static_cast<uint8_t*>(buffer) + done, chunk, &got, &o)) {
            const DWORD code = GetLastError();
            if (error && code != ERROR_HANDLE_EOF) error->assign(static_cast<int>(code), std::system_category());
            break;
        }
        if (got == 0) break;
        done += got;
    }
    if (!SetFilePointerEx(h, previous, nullptr, FILE_BEGIN) && error && !*error)
        error->assign(static_cast<int>(GetLastError()), std::system_category());
    return done;
}

int64_t file_size(FILE* f) {
    if (!f) return -1;
    LARGE_INTEGER s{};
    if (!GetFileSizeEx(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f))), &s)) return -1;
    return s.QuadPart;
}

MemoryUsed memory_used() {
    PROCESS_MEMORY_COUNTERS_EX m{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m)) return {};
    return {m.WorkingSetSize, m.PeakWorkingSetSize, m.PrivateUsage};
}

MemoryKinds memory_kinds(uint64_t from, uint64_t to) {
    std::vector<ULONG_PTR> pages(1);  // the count, then a word a page
    for (int tries = 0;; ++tries) {
        if (K32QueryWorkingSet(GetCurrentProcess(), pages.data(), DWORD(pages.size() * sizeof pages[0]))) break;
        if (tries == 4 || GetLastError() != ERROR_BAD_LENGTH) return {};
        pages.resize(size_t(pages[0]) + 16384);  // (some more by the next look)
    }
    MemoryKinds kinds;
    for (size_t k = 1; k <= pages[0] && k < pages.size(); ++k) {
        const uint64_t at = uint64_t(pages[k]) & ~uint64_t(0xFFF);
        (at >= from && at < to ? kinds.within : pages[k] >> 8 & 1 ? kinds.files : kinds.rest) += 4096;  // (bit 8: can be shared)
    }
    return kinds;
}

namespace {
FaultFn g_fault = nullptr;
LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    // A C++ exception nobody caught, thrown by GCC's runtime: it only asks whether a debugger wants it. Told to go on,
    // it calls std::terminate, which reports it (main.cpp); passed on, Windows ended the game there with nothing in
    // its log.
    if ((e->ExceptionRecord->ExceptionCode & 0x20FFFFFFu) == 0x20474343u &&
        !(e->ExceptionRecord->ExceptionFlags & EXCEPTION_NONCONTINUABLE))
        return EXCEPTION_CONTINUE_EXECUTION;
    qilin::host::begin_crash_report();
    static char what[1024];  // (one report at a time; not on what is left of the stack)
    qilin::host::describe_exception(e, what, sizeof what);
    if (g_fault) g_fault(what);
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void set_fault_handler(FaultFn fn) {
    g_fault = fn;
    // The last chance, not a vectored handler: those see every first-chance exception in the process, so one a
    // graphics driver or a system library raises and handles itself ended the game as a "FAULT".
    SetUnhandledExceptionFilter(on_exception);
    // What ends the program past that filter: an abort, an invalid argument to the C library, a pure virtual call.
    qilin::host::report_c_library_stops([](const char* what) {
        if (g_fault) g_fault(what);
    });
    prepare_fault_stack();
}

void log_line(const char* line) {
    // In one write: the C library's own printing to a redirected stderr writes a character at a time (4 ms for 800).
    const std::string text = std::string(line) + '\n';
    std::fwrite(text.data(), 1, text.size(), stderr);
    if (IsDebuggerPresent()) {
        OutputDebugStringA(line);
        OutputDebugStringA("\n");
    }
}

#else  // POSIX

#if defined(__APPLE__)
// mmap's address is only a hint on Darwin (no MAP_FIXED_NOREPLACE), and macOS 26 was found not to honour it where
// macOS 15 did: vm_allocate's fixed flag maps there or fails, and never over a mapping already there.
bool reserve(uint64_t addr, uint64_t size) {
    vm_address_t at = addr;
    const kern_return_t kr = vm_allocate(mach_task_self(), &at, size, VM_FLAGS_FIXED);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "reserve %#llx (+%#llx): %s\n", static_cast<unsigned long long>(addr),
                     static_cast<unsigned long long>(size), mach_error_string(kr));
        // What is in the way: the mappings from the range's start to its end (or the first one past it).
        vm_address_t at_or_after = addr;
        for (int i = 0; i < 8 && at_or_after < addr + size; ++i) {
            vm_size_t region = 0;
            vm_region_extended_info_data_t info{};
            mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
            mach_port_t object = MACH_PORT_NULL;
            if (vm_region_64(mach_task_self(), &at_or_after, &region, VM_REGION_EXTENDED_INFO,
                             reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS) {
                std::fprintf(stderr, "  nothing mapped from there on\n");
                break;
            }
            std::fprintf(stderr, "  mapped: %#llx..%#llx tag %u protection %d\n",
                         static_cast<unsigned long long>(at_or_after),
                         static_cast<unsigned long long>(at_or_after + region), info.user_tag, info.protection);
            at_or_after += region;
        }
        return false;
    }
    if (mprotect(reinterpret_cast<void*>(addr), size, PROT_NONE) != 0) {  // reserved: no access until committed
        vm_deallocate(mach_task_self(), at, size);
        return false;
    }
    return true;
}
#else
bool reserve(uint64_t addr, uint64_t size) {
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#if defined(MAP_FIXED_NOREPLACE)
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void* want = reinterpret_cast<void*>(addr);
    void* p = mmap(want, size, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != want) {  // the hint was not honoured: the range is in use
        munmap(p, size);
        return false;
    }
    return true;
}
#endif

void release(uint64_t addr, uint64_t size) {
    qilin::rt::page_watch_open(reinterpret_cast<void*>(addr), size);
#if defined(__APPLE__)
    vm_deallocate(mach_task_self(), vm_address_t(addr), vm_size_t(size));
#else
    munmap(reinterpret_cast<void*>(addr), size);
#endif
}

std::vector<Mapped> mapped(uint64_t lo, uint64_t hi) {
    std::vector<Mapped> out;
#if defined(__APPLE__)
    vm_address_t at = lo;
    while (at < hi) {
        vm_size_t size = 0;
        vm_region_extended_info_data_t info{};
        mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
        mach_port_t object = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_EXTENDED_INFO, reinterpret_cast<vm_region_info_t>(&info),
                         &count, &object) != KERN_SUCCESS || at >= hi)
            break;
        out.push_back({uint64_t(at), uint64_t(at + size), "(tag " + std::to_string(info.user_tag) + ")"});
        at += size;
    }
#else
    // /proc/self/maps, read whole (it is made as it is read: one read at a time, the lines stay whole).
    std::string text;
    if (FILE* f = std::fopen("/proc/self/maps", "r")) {
        char chunk[4096];
        size_t n;
        while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, n);
        std::fclose(f);
    }
    for (Mapped& m : parse_proc_maps(text))
        if (m.start < hi && lo < m.end) out.push_back(std::move(m));
#endif
    return out;
}

uint64_t address_top() {
#if defined(__APPLE__)
    return 0;  // (the Apple layouts are made for their systems: nothing to choose by)
#else
    return address_top_of(mapped(0, ~uint64_t{0}));
#endif
}

std::string address_space_advice(bool failed) {
    if (!failed) return {};
#if defined(__APPLE__)
    return "Restart the computer and start the game again.";
#else
    // (A limit is the only thing that keeps a program from addresses nobody uses: the ranges are only reserved.)
    rlimit addresses{};
    if (getrlimit(RLIMIT_AS, &addresses) == 0 && addresses.rlim_cur != RLIM_INFINITY)
        return "This account or the program that started the game limits the memory a program may address (ulimit -v). Start it "
               "where that is unlimited.";
    return "Another library in the game's process may be in the way: start it without LD_PRELOAD and without other programs' overlays.";
#endif
}

std::string mappings(uint64_t lo, uint64_t hi) {
    std::string out;
#if defined(__APPLE__)
    vm_address_t at = lo;
    while (at < hi) {
        vm_size_t size = 0;
        vm_region_extended_info_data_t info{};
        mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
        mach_port_t object = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_EXTENDED_INFO, reinterpret_cast<vm_region_info_t>(&info),
                         &count, &object) != KERN_SUCCESS || at >= hi)
            break;
        char line[128];
        std::snprintf(line, sizeof line, "  mapped %#llx..%#llx tag %u protection %d\n",
                      static_cast<unsigned long long>(at), static_cast<unsigned long long>(at + size), info.user_tag,
                      info.protection);
        out += line;
        at += size;
    }
#else
    for (const Mapped& m : mapped(lo, hi)) {
        char line[96];
        std::snprintf(line, sizeof line, "  mapped %#llx..%#llx ", static_cast<unsigned long long>(m.start),
                      static_cast<unsigned long long>(m.end));
        out += line + m.what + "\n";
    }
#endif
    return out;
}

namespace {
// The system's page: 16 KB on Apple's processors (and some ARM64 Linux and Android), where the game's are 4 KB. mprotect
// and mmap refuse an address inside a page.
uint64_t host_page() {
    static const uint64_t page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    return page;
}
}  // namespace

// Every system page the range touches: a neighbour's part of the first or last becomes accessible with it.
bool commit(uint64_t addr, uint64_t size) {
    const uint64_t mask = host_page() - 1, from = addr & ~mask, to = (addr + size + mask) & ~mask;
    qilin::rt::page_watch_open(reinterpret_cast<void*>(from), to - from);
    return mprotect(reinterpret_cast<void*>(from), to - from, PROT_READ | PROT_WRITE) == 0;
}

// The system pages wholly in the range lose their access; its part of a page shared with a neighbour (who may use it)
// stays accessible and is zeroed, as memory committed again must be.
void decommit(uint64_t addr, uint64_t size) {
    if (size == 0) return;
    {
        const uint64_t mask = host_page() - 1, end = addr + size, from = (addr + mask) & ~mask, to = end & ~mask;
        const auto zero = [](uint64_t at, uint64_t until) {
            if (at < until && commit(at, until - at)) std::memset(reinterpret_cast<void*>(at), 0, until - at);
        };
        if (from >= to) return zero(addr, end);  // no whole page
        zero(addr, from);
        zero(to, end);
        addr = from, size = to - from;
    }
    qilin::rt::page_watch_open(reinterpret_cast<void*>(addr), size);
    // Fresh zero pages with no access, still reserved.
    if (mmap(reinterpret_cast<void*>(addr), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) !=
        MAP_FAILED)
        return;
    // Refused (Linux: as many mappings as the system allows a program): the old bytes stood there for the next to use
    // the memory, which counts on zeros. Cleared in place.
    if (mprotect(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE) != 0) return;
#if !defined(__APPLE__)  // (Apple's MADV_DONTNEED keeps the contents)
    if (madvise(reinterpret_cast<void*>(addr), size, MADV_DONTNEED) != 0)
#endif
        std::memset(reinterpret_cast<void*>(addr), 0, size);
    (void)mprotect(reinterpret_cast<void*>(addr), size, PROT_NONE);
}

namespace {
struct Start {
    ThreadFn fn;
    void* arg;
};
void* thread_entry(void* p) {
    Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    prepare_fault_stack();
    s.fn(s.arg);
    return nullptr;
}
}  // namespace

void start_thread(ThreadFn fn, void* arg, size_t stack_size) {
    Start* start = new Start{fn, arg};
    int error = 0;
    do {
        pthread_attr_t a;
        error = pthread_attr_init(&a);
        if (error == 0) {
            if (stack_size) error = pthread_attr_setstacksize(&a, stack_size);
            if (error == 0) error = pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
            pthread_t t;
            if (error == 0) error = pthread_create(&t, &a, thread_entry, start);
            pthread_attr_destroy(&a);
        }
        // (memory short for a moment: tried again for up to two seconds)
    } while ((error == EAGAIN || error == ENOMEM) && qilin::host::wait_for_memory());
    if (error != 0) {
        // Not passed over: a guest thread that never starts leaves the game waiting on it for good.
        delete start;
        nx::fatal("can't start a thread (a %zu MB stack): %s; close other programs and start the game again",
                  stack_size >> 20, std::strerror(error));
    }
}

void exit_thread() { pthread_exit(nullptr); }

void exit_process(int code) {
    nx::stub_report();
    nx::flush_log();  // (the lines still waiting for the log's writer)
    std::fflush(nullptr);
    std::_Exit(code);
}

void set_thread_name(const char* name) {
#if defined(__APPLE__) || defined(__linux__) || defined(__ANDROID__)
    if (!name) return;
#if defined(__APPLE__)
    char label[64];
#else
    char label[16];
#endif
    size_t count = 0;
    while (count + 1 < sizeof label && name[count]) ++count;
    // The platform uses a byte limit. Keep the last UTF-8 character whole.
    while (count && (static_cast<unsigned char>(name[count]) & 0xc0) == 0x80) --count;
    std::memcpy(label, name, count);
    label[count] = '\0';
#if defined(__APPLE__)
    pthread_setname_np(label);
#else
    prctl(PR_SET_NAME, label, 0, 0, 0);
#endif
#else
    (void)name;
#endif
}

#if defined(__APPLE__) && TARGET_OS_OSX
// App Nap: a Mac puts a program whose window is covered, or on another desktop, to sleep in slices, its timers coming
// late by up to seconds: the game's sound broke up behind a browser. NSProcessInfo is told that something the player
// asked for is going on, whose timing matters (the Mac's own sleep stays allowed). By the Objective-C runtime found at
// run time: this file is also part of tools without the system's frameworks.
static void no_app_nap() {
    using Id = void*;
    const auto find = [](const char* name) { return dlsym(RTLD_DEFAULT, name); };
    const auto class_of = reinterpret_cast<Id (*)(const char*)>(find("objc_getClass"));
    const auto selector = reinterpret_cast<Id (*)(const char*)>(find("sel_registerName"));
    void* const send = find("objc_msgSend");
    if (!class_of || !selector || !send) return;
    const Id info_class = class_of("NSProcessInfo"), string_class = class_of("NSString");
    if (!info_class || !string_class) return;
    const auto ask = reinterpret_cast<Id (*)(Id, Id)>(send);
    const Id info = ask(info_class, selector("processInfo"));
    const Id why = reinterpret_cast<Id (*)(Id, Id, const char*)>(send)(string_class, selector("stringWithUTF8String:"), "the game is running");
    if (!info || !why) return;
    constexpr uint64_t kUserInitiatedAllowingIdleSystemSleep = 0x00FFFFFFull & ~(1ull << 20), kLatencyCritical = 0xFF00000000ull;
    const Id activity = reinterpret_cast<Id (*)(Id, Id, uint64_t, Id)>(send)(
        info, selector("beginActivityWithOptions:reason:"), kUserInitiatedAllowingIdleSystemSleep | kLatencyCritical, why);
    if (activity) ask(activity, selector("retain"));  // (for as long as the program runs)
}
#endif

void game_thread() {
    qilin::rt::raise_game_thread();
#if defined(__APPLE__) && TARGET_OS_OSX
    static const bool asked = (no_app_nap(), true);
    (void)asked;
#endif
}

int64_t current_thread_id() {
#if defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return int64_t(id);
#elif defined(__linux__) || defined(__ANDROID__)
    return int64_t(syscall(SYS_gettid));
#else
    return 0;
#endif
}

FILE* fopen_utf8(const std::string& path, const char* mode) { return std::fopen(path.c_str(), mode); }

uint64_t read_at(FILE* f, int64_t offset, void* buffer, uint64_t size, std::error_code* error) {
    if (!readable_file_range(f, offset, buffer, size, error) || !size) return 0;
    const qilin::rt::SystemWrite written(buffer, size);  // (into memory whose pages may be watched)
    const int fd = fileno(f);
    uint64_t done = 0;
    while (done < size) {
        const auto chunk = static_cast<size_t>(std::min<uint64_t>(size - done, 1u << 30));
        ssize_t got;
        do {
            got = pread(fd, static_cast<uint8_t*>(buffer) + done, chunk, off_t(offset + int64_t(done)));
        } while (got < 0 && errno == EINTR);
        if (got < 0) {
            if (error) error->assign(errno, std::generic_category());
            break;
        }
        if (got == 0) break;
        done += uint64_t(got);
    }
    return done;
}

int64_t file_size(FILE* f) {
    struct stat s{};
    if (!f || fstat(fileno(f), &s) != 0 || !S_ISREG(s.st_mode)) return -1;
    return int64_t(s.st_size);
}

MemoryUsed memory_used() {
    MemoryUsed used;
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
        used.resident = info.resident_size, used.own = info.phys_footprint;
    struct rusage most {};
    if (getrusage(RUSAGE_SELF, &most) == 0) used.most = uint64_t(most.ru_maxrss);
#else
    if (FILE* const f = std::fopen("/proc/self/status", "r")) {
        char line[256];
        unsigned long long kb = 0;
        while (std::fgets(line, sizeof line, f)) {
            if (std::sscanf(line, "VmRSS: %llu", &kb) == 1) used.resident = kb << 10, used.own += kb << 10;
            else if (std::sscanf(line, "VmHWM: %llu", &kb) == 1) used.most = kb << 10;
            else if (std::sscanf(line, "VmSwap: %llu", &kb) == 1) used.own += kb << 10;
        }
        std::fclose(f);
    }
#endif
    return used;
}

MemoryKinds memory_kinds([[maybe_unused]] uint64_t from, [[maybe_unused]] uint64_t to) {
    MemoryKinds kinds;
#if !defined(__APPLE__)
    if (FILE* const f = std::fopen("/proc/self/smaps", "r")) {
        char line[512];
        uint64_t* kind = &kinds.rest;
        while (std::fgets(line, sizeof line, f)) {
            unsigned long long begin = 0, end = 0, inode = 0, kb = 0;
            if (std::sscanf(line, "%llx-%llx %*s %*s %*s %llu", &begin, &end, &inode) == 3)
                kind = begin >= from && begin < to ? &kinds.within : inode ? &kinds.files : &kinds.rest;
            else if (std::sscanf(line, "Rss: %llu", &kb) == 1) *kind += kb << 10;
        }
        std::fclose(f);
    }
#endif
    return kinds;
}

namespace {
FaultFn g_fault = nullptr;
void on_signal(int signal, siginfo_t* info, void* context) {
    if ((signal == SIGSEGV || signal == SIGBUS) && info && qilin::rt::page_fault(info->si_addr)) return;
    qilin::host::begin_crash_report();
    char what[512];
    qilin::host::describe_signal(signal, info, context, what, sizeof what);
    if (g_fault) g_fault(what);
    std::_Exit(1);
}
}  // namespace

void set_fault_handler(FaultFn fn) {
    g_fault = fn;
    qilin::host::prepare_signal_reports();
    struct sigaction sa{};
    sa.sa_sigaction = on_signal;
    // (SA_NODEFER: a crash inside the report, by the same signal, comes back to begin_crash_report, which ends it.)
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGPIPE);
    for (int s : qilin::host::kCrashSignals) sigaction(s, &sa, nullptr);
    prepare_fault_stack();
}

void log_line(const char* line) { std::fprintf(stderr, "%s\n", line); }

#endif

#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
// The guest's sleeps (svcSleepThread) on a high-resolution waitable timer: a plain sleep on Windows lasts a whole
// tick of the system's timer, 15.6 ms unless some program raised it, so the game's short sleeps (1 ms, in loops
// waiting for a load or another thread) took 15 times as long. Measured: 20 sleeps of 1 ms, 300 ms with
// std::this_thread::sleep_for, 30 ms on this timer. Without one (before Windows 10 1803), the plain sleep.
void sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    struct Timer {
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        Timer() = default;
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
        ~Timer() {
            if (handle) CloseHandle(handle);
        }
    };
    thread_local Timer timer;
    if (timer.handle) {
        LARGE_INTEGER due;
        due.QuadPart = -std::max<int64_t>(1, ns / 100);  // relative, in 100 ns units
        if (SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) &&
            WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0)
            return;
    }
    std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
}

// timeBeginPeriod, found in winmm.dll when the program starts (not linked: the player kit links the program with
// its own list of libraries). Measured, a condition variable's timed wait of 5 ms took 15.6 ms on the default timer
// and 5.0 at 1 ms; of 16 ms (a frame), 21.6 and 16.2. Windows ends the period with the process.
void fine_timer() {
    struct TimerPeriod {
        using Fn = UINT(WINAPI*)(UINT);
        HMODULE module = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        Fn end = nullptr;
        TimerPeriod() {
            if (!module) return;
            const auto begin = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, "timeBeginPeriod")));
            const auto finish = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, "timeEndPeriod")));
            if (begin && finish && begin(1) == 0) end = finish;
        }
        ~TimerPeriod() {
            if (end) end(1);
            if (module) FreeLibrary(module);
        }
    };
    static const TimerPeriod period;
    // Windows 11 takes that back from a program whose window is minimised or wholly covered: its waits then last the
    // default timer's 15.6 ms again, and the game, playing on behind another window, falls behind with its sound.
    // SetProcessInformation(ProcessPowerThrottling) asks it not to (Windows 10 doesn't know the flag, and doesn't do it).
    static const bool kept = [] {
        struct Throttling {
            ULONG version, control, state;
        } wanted{1, 4 /* IGNORE_TIMER_RESOLUTION */, 0};
        using Set = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
        const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        const auto set = kernel ? reinterpret_cast<Set>(reinterpret_cast<void*>(GetProcAddress(kernel, "SetProcessInformation"))) : nullptr;
        constexpr int kProcessPowerThrottling = 4;
        return set && set(GetCurrentProcess(), kProcessPowerThrottling, &wanted, sizeof wanted);
    }();
    (void)kept;
}
#else
void sleep_ns(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
void fine_timer() {}
#endif

void yield() { std::this_thread::yield(); }

uint64_t monotonic_ns() {
    return uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace nx::plat
