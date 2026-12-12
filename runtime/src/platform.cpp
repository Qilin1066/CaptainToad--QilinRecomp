// The runtime core's host layer (platform.hpp): Windows and POSIX.
#include "platform.hpp"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <cstdlib>
#include <thread>

#include <nx/runtime.h>
#include <qilin/path.hpp>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#if !defined(__APPLE__)
#include <ucontext.h>  // (Darwin: ucontext_t comes with signal.h)
#endif
#include <sys/mman.h>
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

#if defined(_WIN32)

bool reserve(uint64_t addr, uint64_t size) {
    void* p = VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_RESERVE, PAGE_NOACCESS);
    return p == reinterpret_cast<void*>(addr);
}

std::string mappings(uint64_t, uint64_t) { return {}; }

bool commit(uint64_t addr, uint64_t size) {
    return VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void decommit(uint64_t addr, uint64_t size) {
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
    s.fn(s.arg);
    return 0;
}
}  // namespace

void start_thread(ThreadFn fn, void* arg, size_t stack_size) {
    HANDLE h = CreateThread(nullptr, stack_size, thread_entry, new Start{fn, arg}, STACK_SIZE_PARAM_IS_A_RESERVATION,
                            nullptr);
    if (h) CloseHandle(h);
}

void exit_thread() { ExitThread(0); }

void exit_process(int code) {
    nx::stub_report();
    std::fflush(nullptr);
    ExitProcess(UINT(code));
}

void set_thread_name(const char* name) {
    wchar_t w[64] = {};
    for (size_t k = 0; name[k] && k + 1 < std::size(w); k++) w[k] = wchar_t(static_cast<unsigned char>(name[k]));
    SetThreadDescription(GetCurrentThread(), w);
}

int64_t current_thread_id() { return int64_t(GetCurrentThreadId()); }

FILE* fopen_utf8(const std::string& path, const char* mode) {
    std::wstring m(mode, mode + std::char_traits<char>::length(mode));
    return _wfopen(qilin::native_path(path).c_str(), m.c_str());
}

uint64_t read_at(FILE* f, int64_t offset, void* buffer, uint64_t size) {
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f)));
    uint64_t done = 0;
    while (done < size) {
        OVERLAPPED o{};
        const uint64_t at = uint64_t(offset) + done;
        o.Offset = DWORD(at);
        o.OffsetHigh = DWORD(at >> 32);
        DWORD chunk = DWORD(std::min<uint64_t>(size - done, 1u << 30)), got = 0;
        if (!ReadFile(h, static_cast<uint8_t*>(buffer) + done, chunk, &got, &o) || got == 0) break;
        done += got;
    }
    return done;
}

int64_t file_size(FILE* f) {
    LARGE_INTEGER s{};
    if (!GetFileSizeEx(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f))), &s)) return -1;
    return s.QuadPart;
}

namespace {
FaultFn g_fault = nullptr;
LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    // C++ exceptions (the guest's longjmp) and debugger events are not faults.
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_IN_PAGE_ERROR)
        return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t address =
        e->ExceptionRecord->NumberParameters >= 2 ? uint64_t(e->ExceptionRecord->ExceptionInformation[1]) : 0;
    if (g_fault) g_fault(address, uint64_t(reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress)));
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void set_fault_handler(FaultFn fn) {
    g_fault = fn;
    AddVectoredExceptionHandler(0, on_exception);
}

void log_line(const char* line) {
    std::fprintf(stderr, "%s\n", line);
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
    (void)lo, (void)hi;
#endif
    return out;
}

bool commit(uint64_t addr, uint64_t size) {
    return mprotect(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE) == 0;
}

void decommit(uint64_t addr, uint64_t size) {
    // Fresh zero pages with no access, still reserved.
    mmap(reinterpret_cast<void*>(addr), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}

namespace {
struct Start {
    ThreadFn fn;
    void* arg;
};
void* thread_entry(void* p) {
    Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    s.fn(s.arg);
    return nullptr;
}
}  // namespace

void start_thread(ThreadFn fn, void* arg, size_t stack_size) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack_size);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    pthread_create(&t, &a, thread_entry, new Start{fn, arg});
    pthread_attr_destroy(&a);
}

void exit_thread() { pthread_exit(nullptr); }

void exit_process(int code) {
    nx::stub_report();
    std::fflush(nullptr);
    std::_Exit(code);
}

void set_thread_name(const char* name) {
#if defined(__APPLE__)
    pthread_setname_np(name);
#elif defined(__linux__) || defined(__ANDROID__)
    prctl(PR_SET_NAME, name, 0, 0, 0);
#else
    (void)name;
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

uint64_t read_at(FILE* f, int64_t offset, void* buffer, uint64_t size) {
    const int fd = fileno(f);
    uint64_t done = 0;
    while (done < size) {
        ssize_t got = pread(fd, static_cast<uint8_t*>(buffer) + done, size - done, off_t(offset + int64_t(done)));
        if (got <= 0) break;
        done += uint64_t(got);
    }
    return done;
}

int64_t file_size(FILE* f) {
    struct stat s{};
    if (fstat(fileno(f), &s) != 0) return -1;
    return int64_t(s.st_size);
}

namespace {
FaultFn g_fault = nullptr;
void on_signal(int, siginfo_t* info, void* context) {
    uint64_t pc = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    pc = static_cast<ucontext_t*>(context)->uc_mcontext->__ss.__pc;
#elif defined(__APPLE__)
    pc = static_cast<ucontext_t*>(context)->uc_mcontext->__ss.__rip;
#elif defined(__linux__) && defined(__x86_64__)
    pc = uint64_t(static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    pc = static_cast<ucontext_t*>(context)->uc_mcontext.pc;
#else
    (void)context;
#endif
    if (g_fault) g_fault(uint64_t(reinterpret_cast<uintptr_t>(info->si_addr)), pc);
    std::_Exit(1);
}
}  // namespace

void set_fault_handler(FaultFn fn) {
    g_fault = fn;
    struct sigaction sa{};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE}) sigaction(s, &sa, nullptr);
}

void log_line(const char* line) { std::fprintf(stderr, "%s\n", line); }

#endif

void sleep_ns(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }

void yield() { std::this_thread::yield(); }

uint64_t monotonic_ns() {
    return uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace nx::plat
