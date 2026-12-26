// A crash's report (crash_report.hpp). The Windows side is Wii Sports' and Road Rage's.
#include "qilin/host/crash_report.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#if defined(__MINGW32__)  // (llvm-mingw's headers stop at Windows 7 unasked: no GetCurrentThreadStackLimits)
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <csignal>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unwind.h>
#if !defined(__ANDROID__)
#include <spawn.h>
extern char** environ;
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <pthread.h>
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif
#endif

namespace qilin::host {

namespace {
std::atomic<bool> g_reporting{false}, g_box_up{false};
thread_local bool t_reporting = false;
}  // namespace

void begin_crash_report() {
    if (t_reporting) {
        constexpr char again[] = "(crashed again while reporting a crash)\n";
#if defined(_WIN32)
        std::fputs(again, stderr);
#else
        (void)!write(2, again, sizeof again - 1);
#endif
        std::_Exit(70);
    }
    t_reporting = true;
    if (!g_reporting.exchange(true, std::memory_order_acq_rel)) return;
    for (int tenths = 0; tenths < 100; tenths += g_box_up.load() ? 0 : 1) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::_Exit(70);  // (the first report never finished)
}

#if defined(_WIN32)

void describe_code_address(const void* address, char* out, std::size_t size) {
    HMODULE module = nullptr;
    // (As long as a path can be: one cut short ends inside a folder's name, and it was that, the player's own perhaps,
    // which the report then gave as the program's.)
    static wchar_t path[32768];
    static char name[512];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address), &module) &&
        module && GetModuleFileNameW(module, path, 32768) > 0) {
        const wchar_t* file = path;  // (its folder can hold the player's name: left out)
        for (const wchar_t* p = path; *p; ++p)
            if (*p == L'\\' || *p == L'/') file = p + 1;
        if (!WideCharToMultiByte(CP_UTF8, 0, file, -1, name, sizeof name, nullptr, nullptr)) name[0] = 0;
        std::snprintf(out, size, "%s+0x%llX (%p)", name,
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module)), address);
    } else {
        std::snprintf(out, size, "%p", address);
    }
}

namespace {
constexpr DWORD kCxxException = 0xE06D7363u;

// An MSVC C++ exception (code E06D7363): its record holds a magic number, the object thrown, its
// ThrowInfo and (64-bit) the module the ThrowInfo's offsets count from: the type's decorated name,
// and the message when it derives from std::exception without a virtual base.
bool describe_cxx(const EXCEPTION_RECORD& r, char* out, std::size_t size) {
    if (r.ExceptionCode != kCxxException || r.NumberParameters < 4) return false;
    const ULONG_PTR magic = r.ExceptionInformation[0];
    if (magic != 0x19930520u && magic != 0x19930521u && magic != 0x19930522u) return false;
    const auto* object = reinterpret_cast<const char*>(r.ExceptionInformation[1]);
    const auto* info = reinterpret_cast<const int*>(r.ExceptionInformation[2]);
    const auto* image = reinterpret_cast<const char*>(r.ExceptionInformation[3]);
    if (!info || !image) return false;
    const auto* types = reinterpret_cast<const int*>(image + info[3]);  // ThrowInfo: attributes, unwind, forward, types
    const char* name = nullptr;
    const char* message = nullptr;
    for (int i = 0; i < types[0] && i < 64; ++i) {
        // CatchableType: properties, type, this-displacement (member, virtual base, its offset), size, copy.
        const auto* type = reinterpret_cast<const int*>(image + types[1 + i]);
        const char* decorated = image + type[1] + 2 * sizeof(void*);  // TypeDescriptor: vtable, spare, name
        if (!name) name = decorated;
        if (object && type[3] == -1 && std::strcmp(decorated, ".?AVexception@std@@") == 0)
            message = reinterpret_cast<const std::exception*>(object + type[2])->what();
    }
    if (!name) return false;
    std::snprintf(out, size, "an exception nothing caught (%s)%s%s", name, message ? ": " : "", message ? message : "");
    return true;
}

const char* kind_of(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "an access violation";
    case EXCEPTION_STACK_OVERFLOW: return "a stack overflow";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "an illegal instruction (a processor without an instruction set this build uses?)";
    case EXCEPTION_PRIV_INSTRUCTION: return "a privileged instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "an integer division by zero";
    case EXCEPTION_INT_OVERFLOW: return "an integer overflow";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_UNDERFLOW:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
    case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_STACK_CHECK: return "a floating-point exception";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "a misaligned access";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "an array bounds check";
    case EXCEPTION_BREAKPOINT: return "a trap (a check compiled into the program failed)";
    case EXCEPTION_IN_PAGE_ERROR: return "a page that couldn't be read in (the program's file, on a drive that went away?)";
    default: return "an exception";
    }
}

void (*g_c_library_report)(const char*) = nullptr;
[[noreturn]] void c_library_stop(const char* what) {
    begin_crash_report();
    if (g_c_library_report) g_c_library_report(what);
    std::fflush(nullptr);
    std::_Exit(70);
}
void __cdecl on_abort(int) { c_library_stop("an abort (a check in the program or a library failed)"); }
void __cdecl on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    c_library_stop("an invalid argument to the C library (a closed or null file, a null format, a size past a buffer)");
}
void __cdecl on_purecall() { c_library_stop("a pure virtual function called (an object used while it was being made or destroyed)"); }
}  // namespace

namespace {
char g_callers[1600];
const CONTEXT* g_crash = nullptr;  // what describe_exception was told of
const void* g_exception = nullptr;  // (whole)

// By the unwind data every module carries, from the registers as they were at the fault.
void find_callers(const CONTEXT& at) {
    g_callers[0] = 0;
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_ARM64) || defined(__aarch64__)
    static CONTEXT c;  // (one report at a time; not on what is left of the stack)
    c = at;
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    std::size_t used = 0;
    for (int depth = 0; depth < 20; ++depth) {
#if defined(_M_X64) || defined(__x86_64__)
        DWORD64 &pc = c.Rip, &sp = c.Rsp;
#else
        DWORD64 &pc = c.Pc, &sp = c.Sp;
#endif
        const DWORD64 from = sp;
        if (sp < low || sp + sizeof(DWORD64) > high || sp % sizeof(DWORD64)) return;
        DWORD64 base = 0;
        // (A return address is past its call, which may be the last instruction of its function.)
        const PRUNTIME_FUNCTION function = pc ? RtlLookupFunctionEntry(depth ? pc - 1 : pc, &base, nullptr) : nullptr;
        if (function) {
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, function, &c, &handler, &frame, nullptr);
        } else {
            if (depth) return;  // only the function that faulted may have none (a leaf, or a call to nowhere)
#if defined(_M_X64) || defined(__x86_64__)
            std::memcpy(&pc, reinterpret_cast<const void*>(sp), sizeof pc);
            sp += sizeof pc;
#else
            if (pc == c.Lr) return;
            pc = c.Lr;
#endif
        }
        if (!pc || sp < from || (depth && sp == from)) return;
        static char one[MAX_PATH + 64];
        describe_code_address(reinterpret_cast<const void*>(pc), one, sizeof one);
        if (char* bare = std::strstr(one, " (")) *bare = 0;
        const int n = std::snprintf(g_callers + used, sizeof g_callers - used, "%s%s", used ? " < " : "", one);
        if (n < 0 || used + static_cast<std::size_t>(n) >= sizeof g_callers) {
            g_callers[used] = 0;  // (no half an address)
            return;
        }
        used += static_cast<std::size_t>(n);
    }
#else
    (void)at;
#endif
}
}  // namespace

const char* crash_callers() {
    g_callers[0] = 0;
    if (g_crash) find_callers(*g_crash);
    return g_callers;
}

bool write_crash_dump(const char* path) {
    static wchar_t file[32768];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, file, 32768)) return false;
    const HMODULE lib = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return false;
    using Write = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, int, const void*, const void*, const void*);
    const auto write = reinterpret_cast<Write>(reinterpret_cast<void*>(GetProcAddress(lib, "MiniDumpWriteDump")));
    if (!write) return false;
    const HANDLE out = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
#pragma pack(push, 4)  // (as its header has it)
    struct ExceptionInformation {
        DWORD thread;
        const void* pointers;
        BOOL client;
    } const about{GetCurrentThreadId(), g_exception, FALSE};
#pragma pack(pop)
    static_assert(sizeof about == sizeof(DWORD) + sizeof(void*) + sizeof(BOOL));
    constexpr int kThreadInfo = 0x1000, kUnloadedModules = 0x20;
    const bool ok = write(GetCurrentProcess(), GetCurrentProcessId(), out, kThreadInfo | kUnloadedModules,
                          g_exception ? &about : nullptr, nullptr, nullptr) != 0;
    CloseHandle(out);
    if (!ok) DeleteFileW(file);
    return ok;
}

bool is_cxx_exception(const void* e) {
    return static_cast<const EXCEPTION_POINTERS*>(e)->ExceptionRecord->ExceptionCode == kCxxException;
}

void describe_exception(const void* e, char* out, std::size_t size) {
    const EXCEPTION_RECORD& r = *static_cast<const EXCEPTION_POINTERS*>(e)->ExceptionRecord;
    g_crash = static_cast<const EXCEPTION_POINTERS*>(e)->ContextRecord;
    g_exception = e;
    if (describe_cxx(r, out, size)) return;
    static char where[MAX_PATH + 64];  // (one report at a time; not on what is left of the stack)
    describe_code_address(r.ExceptionAddress, where, sizeof where);
    if ((r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION || r.ExceptionCode == EXCEPTION_IN_PAGE_ERROR) && r.NumberParameters >= 2) {
        const ULONG_PTR access = r.ExceptionInformation[0];
        std::snprintf(out, size, "%s (%s address %p) at %s", kind_of(r.ExceptionCode),
                      access == 1 ? "writing" : access == 8 ? "executing" : "reading", reinterpret_cast<const void*>(r.ExceptionInformation[1]),
                      where);
    } else {
        std::snprintf(out, size, "%s (code %08lX) at %s", kind_of(r.ExceptionCode), static_cast<unsigned long>(r.ExceptionCode), where);
    }
}

void report_c_library_stops(void (*report)(const char* what)) {
    g_c_library_report = report;
    (void)_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    (void)std::signal(SIGABRT, on_abort);
    (void)_set_invalid_parameter_handler(on_invalid_parameter);
    (void)_set_purecall_handler(on_purecall);
}

bool messages_are_seen() {
    if (const char* off = std::getenv("QILIN_NO_STOP_BOX"); off && *off && *off != '0') return true;
    const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode)) return true;  // a file, a pipe, or thrown away on purpose
    // A console of its own goes with the program; one a shell is in stays to be read.
    DWORD processes[2] = {};
    return GetConsoleProcessList(processes, 2) > 1;
}

namespace {
struct Box {
    const char* title;
    const char* text;
};
DWORD WINAPI stop_box(void* p) {
    const Box box = *static_cast<const Box*>(p);
    g_box_up = true;
    static wchar_t title[128], text[4096];
    MultiByteToWideChar(CP_UTF8, 0, box.title, -1, title, 127);
    if (!MultiByteToWideChar(CP_UTF8, 0, box.text, -1, text, 4095)) text[4095] = 0;  // (longer: cut off)
    // Not owned by the game's window, whose thread may be the one stopping or be waiting for it;
    // above it, as it may fill the screen.
    MessageBoxW(nullptr, text, title, MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}
}  // namespace

void show_stop_reason(const char* title, const char* text) {
    if (messages_are_seen()) return;
    // One box: another thread that stops meanwhile waits for the first to end the process.
    static std::atomic<bool> shown{false};
    if (shown.exchange(true)) Sleep(INFINITE);
    // On a thread of its own: a box on the window's thread would run the window's messages, and
    // with them the renderer that has just failed.
    static Box box;
    box = {title, text};
    if (const HANDLE thread = CreateThread(nullptr, 0, stop_box, &box, 0, nullptr)) {
        // (A thread can't start while the one that failed holds the system's loader lock: then
        // there is no box, and the game ends without it.)
        if (WaitForSingleObject(thread, 5000) == WAIT_TIMEOUT && g_box_up) WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    g_box_up = false;
}

#else

namespace {
uintptr_t g_program_base = 0;
uintptr_t g_fault_pc = 0;  // describe_signal's last (a real fault's)
#if defined(__APPLE__)
uintptr_t g_fault_frame = 0, g_fault_link = 0;  // its frame pointer, and (arm64) where its function returns to
#endif
char g_callers[1600];

const char* signal_detail(int signal_number, int code) {
    switch (signal_number) {
    case SIGSEGV: return code == SEGV_MAPERR ? "nothing mapped there" : code == SEGV_ACCERR ? "the mapping refuses that access" : nullptr;
    case SIGBUS:
        return code == BUS_ADRALN   ? "a misaligned address"
               : code == BUS_ADRERR ? "no such physical address"
               : code == BUS_OBJERR ? "the object behind the mapping failed (a mapped file cut short?)"
                                    : nullptr;
    case SIGILL:
        return code == ILL_ILLOPC || code == ILL_ILLOPN ? "an instruction this processor hasn't got (a build for a newer one?)"
               : code == ILL_PRVOPC                     ? "a privileged instruction"
                                                        : nullptr;
    case SIGFPE:
        return code == FPE_INTDIV   ? "an integer division by zero"
               : code == FPE_INTOVF ? "an integer overflow"
               : code == FPE_FLTDIV ? "a floating-point division by zero"
               : code == FPE_FLTINV ? "an invalid floating-point operation"
                                    : nullptr;
    default: return nullptr;
    }
}

// The instruction that faulted, where this platform's layout is known, else 0.
uintptr_t fault_pc(const void* context) {
    if (!context) return 0;
#if defined(__linux__) && defined(__x86_64__)
    return static_cast<uintptr_t>(static_cast<const ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    return static_cast<uintptr_t>(static_cast<const ucontext_t*>(context)->uc_mcontext.pc);
#elif defined(__APPLE__) && defined(__x86_64__)
    return static_cast<uintptr_t>(static_cast<const ucontext_t*>(context)->uc_mcontext->__ss.__rip);
#elif defined(__APPLE__) && defined(__aarch64__) && defined(__darwin_arm_thread_state64_get_pc)
    return static_cast<uintptr_t>(__darwin_arm_thread_state64_get_pc(static_cast<const ucontext_t*>(context)->uc_mcontext->__ss));
#elif defined(__APPLE__) && defined(__aarch64__)
    return static_cast<uintptr_t>(static_cast<const ucontext_t*>(context)->uc_mcontext->__ss.__pc);
#else
    return 0;
#endif
}

#if defined(__APPLE__)
void keep_frame(const void* context) {
    g_fault_frame = g_fault_link = 0;
    if (!context) return;
    const auto& state = static_cast<const ucontext_t*>(context)->uc_mcontext->__ss;
#if defined(__x86_64__)
    g_fault_frame = static_cast<uintptr_t>(state.__rbp);
#elif defined(__darwin_arm_thread_state64_get_fp)
    g_fault_frame = static_cast<uintptr_t>(__darwin_arm_thread_state64_get_fp(state));
    g_fault_link = static_cast<uintptr_t>(__darwin_arm_thread_state64_get_lr(state));
#else
    g_fault_frame = static_cast<uintptr_t>(state.__fp), g_fault_link = static_cast<uintptr_t>(state.__lr);
#endif
}
#endif
}  // namespace

void prepare_signal_reports() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(&prepare_signal_reports), &info) != 0) g_program_base = reinterpret_cast<uintptr_t>(info.dli_fbase);
}

void describe_signal(int signal_number, const siginfo_t* info, const void* context, char* out, std::size_t size) {
    if (!size) return;
    std::size_t n = 0;
    const auto text = [&](const char* t) {
        while (*t && n + 1 < size) out[n++] = *t++;
    };
    const auto hex = [&](unsigned long long v) {
        int digits = 1;
        while (digits < 16 && v >> (4 * digits)) ++digits;
        text("0x");
        for (int k = digits - 1; k >= 0 && n + 1 < size; --k) out[n++] = "0123456789ABCDEF"[(v >> (4 * k)) & 15u];
    };
    text(signal_number == SIGSEGV   ? "a segmentation fault"
         : signal_number == SIGBUS  ? "a bus error"
         : signal_number == SIGILL  ? "an illegal instruction"
         : signal_number == SIGFPE  ? "an arithmetic fault"
         : signal_number == SIGTRAP ? "a trap (a check compiled into the program failed)"
                                    : "an abort");
    if (signal_number != SIGABRT) {
        const char* const detail = info ? signal_detail(signal_number, info->si_code) : nullptr;
        if (info && signal_number != SIGTRAP) {
            text(" (");
            if (detail) text(detail), text(", ");
            text("address ");
            hex(reinterpret_cast<uintptr_t>(info->si_addr));
            text(")");
        }
        g_fault_pc = fault_pc(context);
#if defined(__APPLE__)
        keep_frame(context);
#endif
        if (const uintptr_t pc = g_fault_pc) {
            text(" at ");
            hex(pc);
            // (Which module that is in can't be asked here; the program's own is told by this.)
            if (g_program_base) text(", the program loaded at "), hex(g_program_base);
        }
    }
    out[n] = 0;
}

void end_with_signal(int signal_number) {
    signal(signal_number, SIG_DFL);
    raise(signal_number);  // (blocked while its handler runs: it comes as the handler returns)
}

// ---- The callers ----
// By the unwind tables the exceptions use. Neither those nor dladdr are for a signal handler by the letter: another
// thread may hold what they lock. The report itself is written by then, and an alarm ends the program should this hang.
namespace {
struct Walk {
    std::size_t used = 0;
    int listed = 0;
    bool reached = false;  // the place that faulted, below the handler's own functions
};

void name_frame(Walk& walk, uintptr_t pc) {
    char one[320];
    std::size_t n = 0;
    const auto text = [&](const char* t) {
        while (*t && n + 1 < sizeof one) one[n++] = *t++;
    };
    const auto hex = [&](uintptr_t v) {
        int digits = 1;
        while (digits < 16 && v >> (4 * digits)) ++digits;
        for (int k = digits - 1; k >= 0 && n + 1 < sizeof one; --k) one[n++] = "0123456789ABCDEF"[(v >> (4 * k)) & 15u];
    };
    if (walk.used) text(" < ");
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(pc), &info) != 0 && info.dli_fname && info.dli_fbase) {
        const char* name = info.dli_fname;  // (its folder can hold the player's name: left out)
        for (const char* p = name; *p; ++p)
            if (*p == '/') name = p + 1;
        text(name), text("+0x"), hex(pc - reinterpret_cast<uintptr_t>(info.dli_fbase));
    } else {
        text("0x"), hex(pc);
    }
    if (walk.used + n >= sizeof g_callers) return;  // (no half an address)
    std::memcpy(g_callers + walk.used, one, n);
    walk.used += n;
    g_callers[walk.used] = 0;
    ++walk.listed;
}

_Unwind_Reason_Code on_frame(_Unwind_Context* context, void* user) {
    Walk& walk = *static_cast<Walk*>(user);
    const uintptr_t pc = static_cast<uintptr_t>(_Unwind_GetIP(context));
    if (!pc) return _URC_END_OF_STACK;
    if (!walk.reached) {
        // (The fault's own place is in the report already.)
        walk.reached = pc == g_fault_pc;
        return _URC_NO_REASON;
    }
    name_frame(walk, pc);
    return walk.listed < 20 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

#if defined(__APPLE__)
// Where the unwinder doesn't get past the signal's own frame (seen on Intel Macs): the frames' chain, which Apple's
// compilers keep. Only what lies in this thread's stack is read, and only upwards.
void walk_frames(Walk& walk) {
    const pthread_t self = pthread_self();
    const uintptr_t top = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self)), low = top - pthread_get_stacksize_np(self);
    constexpr uintptr_t kAddress = 0x7FFFFFFFFFFF;  // (the system's own functions sign theirs on arm64)
    uintptr_t frame = g_fault_frame, last = low;
    for (bool first = true; walk.listed < 20; first = false) {
        if (frame < last || frame % sizeof(uintptr_t) || frame > top - 2 * sizeof(uintptr_t)) return;
        uintptr_t at[2];  // the caller's frame, and where this one returns to
        std::memcpy(at, reinterpret_cast<const void*>(frame), sizeof at);
        const uintptr_t back = at[1] & kAddress, link = g_fault_link & kAddress;
        // (A function that calls none keeps no frame on arm64: its caller is in the link register alone.)
        if (first && link && link != back) name_frame(walk, link);
        if (!back) return;
        name_frame(walk, back);
        last = frame + 1, frame = at[0];
    }
}
#endif
}  // namespace

const char* crash_callers() {
    g_callers[0] = 0;
    if (!g_fault_pc) return g_callers;
    signal(SIGALRM, SIG_DFL);
    alarm(5);
    Walk walk;
    _Unwind_Backtrace(on_frame, &walk);
#if defined(__APPLE__)
    if (!walk.listed) walk_frames(walk);
#endif
    alarm(0);
    return g_callers;
}

// ---- The last word ----
#if defined(__ANDROID__) || (defined(__APPLE__) && !TARGET_OS_OSX)
bool messages_are_seen() { return true; }  // (their own ways: the launcher's page, ios::show_fatal)
void show_stop_reason(const char*, const char*) {}
#else
bool messages_are_seen() {
    if (const char* off = std::getenv("QILIN_NO_STOP_BOX"); off && *off && *off != '0') return true;
#if !defined(__APPLE__)
    const auto set = [](const char* name) {
        const char* value = std::getenv(name);
        return value && *value;
    };
    if (!set("DISPLAY") && !set("WAYLAND_DISPLAY")) return true;  // (nowhere to show one)
#endif
    struct stat to{};
    if (fstat(2, &to) != 0) return false;
    // A terminal, a file or a pipe is read by somebody. A program started from the desktop has /dev/null there, or
    // the system journal's socket.
    return S_ISCHR(to.st_mode) ? isatty(2) == 1 : !S_ISSOCK(to.st_mode);
}

void show_stop_reason(const char* title, const char* text) {
    if (messages_are_seen()) return;
    static std::atomic<bool> shown{false};
    if (shown.exchange(true)) return;
    // The dialog is a program of its own, which stays when this one ends: waited for, the stopped game's window would
    // stand before it. It must not keep this one's files open (the data folder's lock: the next start would be refused).
    for (int fd = 3; fd < 4096; ++fd)
        if (const int flags = fcntl(fd, F_GETFD); flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    const auto run = [](const char* const* arguments) {
        pid_t child = 0;
        if (posix_spawnp(&child, arguments[0], nullptr, nullptr, const_cast<char* const*>(arguments), environ) != 0) return false;
        for (int tenths = 0; tenths < 5; ++tenths) {  // (one that can't show anything ends at once)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            int status = 0;
            if (waitpid(child, &status, WNOHANG) == child) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        return true;
    };
#if defined(__APPLE__)
    const char* const alert[] = {"/usr/bin/osascript", "-e", "on run argv", "-e",
                                 "display dialog (item 2 of argv) with title (item 1 of argv) buttons {\"OK\"} default button 1 with icon stop",
                                 "-e", "end run", title, text, nullptr};
    (void)run(alert);
#else
    const char* const zenity[] = {"zenity", "--error", "--no-markup", "--width=480", "--title", title, "--text", text, nullptr};
    const char* const kdialog[] = {"kdialog", "--title", title, "--error", text, nullptr};
    const char* const xmessage[] = {"xmessage", "-center", "-title", title, text, nullptr};
    (void)(run(zenity) || run(kdialog) || run(xmessage));
#endif
}
#endif

#endif

}  // namespace qilin::host
