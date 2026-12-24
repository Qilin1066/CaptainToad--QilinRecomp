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
#include <windows.h>
#include <csignal>
#else
#include <dlfcn.h>
#include <unistd.h>
#if defined(__APPLE__)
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
    char path[MAX_PATH];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(address), &module) &&
        module && GetModuleFileNameA(module, path, sizeof path) > 0) {
        path[sizeof path - 1] = 0;
        const char* name = path;  // (its folder can hold the player's name: left out)
        for (const char* p = path; *p; ++p)
            if (*p == '\\' || *p == '/') name = p + 1;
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

bool is_cxx_exception(const void* e) {
    return static_cast<const EXCEPTION_POINTERS*>(e)->ExceptionRecord->ExceptionCode == kCxxException;
}

void describe_exception(const void* e, char* out, std::size_t size) {
    const EXCEPTION_RECORD& r = *static_cast<const EXCEPTION_POINTERS*>(e)->ExceptionRecord;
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
        if (const uintptr_t pc = fault_pc(context)) {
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

bool messages_are_seen() { return true; }
void show_stop_reason(const char*, const char*) {}

#endif

}  // namespace qilin::host
