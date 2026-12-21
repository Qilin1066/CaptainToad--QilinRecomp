// The crash handler (report.hpp): signals on POSIX, the unhandled-exception
// filter on Windows, and std::terminate. POSIX signal reports use fixed buffers and direct writes.
#include "qilin/rt/report.hpp"
#include "qilin/rt/fault_text.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace qilin::rt {

namespace {
std::atomic<const char*> g_build{nullptr};  // set_build: g_build_text, once written
char g_build_text[256];
}  // namespace

// (The runtime core's fatal and fault reports, nx::fatal and on_fault, name it too.)
void set_build(const char* text) {
    std::snprintf(g_build_text, sizeof g_build_text, "%s (%s)", text, platform());
    g_build.store(g_build_text, std::memory_order_release);
}
const char* build() { return g_build.load(std::memory_order_acquire); }

#if !defined(_WIN32)
const char* fault_signal_name(int signal) {
    switch (signal) {
        case SIGSEGV: return "a segmentation fault";
        case SIGBUS: return "a bus error";
        case SIGILL: return "an illegal instruction";
        case SIGFPE: return "an arithmetic fault";
        case SIGABRT: return "an abort";
        default: return "a signal";
    }
}

void write_fault_text(std::string_view text, const char* log_path) {
    const auto write_all = [&](int fd) {
        std::string_view remaining = text;
        while (!remaining.empty()) {
            const ssize_t count = write(fd, remaining.data(), remaining.size());
            if (count > 0) remaining.remove_prefix(static_cast<size_t>(count));
            else if (count == 0 || errno != EINTR) break;
        }
    };
    if (log_path) {
        const int fd = open(log_path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            struct stat status{};
            if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode)) write_all(fd);
            close(fd);
        }
    }
    write_all(STDERR_FILENO);
}
#endif

// What happened, on stderr, and the build. (This game's runtime keeps no guest registers per host thread for the
// report, so the rest of report.hpp's crash report has nothing to add; the program ends right after.)
void report_crash(const char* what) {
    std::fprintf(stderr, "crash: %s\n", what ? what : "(unknown)");
    if (const char* line = build()) std::fprintf(stderr, "  build: %s\n", line);
    std::fflush(stderr);
}

namespace {
[[noreturn]] void on_terminate() {
    const char* what = "an error nothing caught (std::terminate)";
    std::string text;
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            text = std::string("an exception nothing caught: ") + x.what();
            what = text.c_str();
        } catch (...) {
            what = "an exception nothing caught";
        }
    }
    report_crash(what);
    std::_Exit(70);
}

#if defined(_WIN32)
LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    const char* kind = r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION        ? "an access violation"
                       : r.ExceptionCode == EXCEPTION_STACK_OVERFLOW        ? "a stack overflow"
                       : r.ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION   ? "an illegal instruction"
                       : r.ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO    ? "an integer division by zero"
                       : r.ExceptionCode == EXCEPTION_IN_PAGE_ERROR         ? "a page that couldn't be read in"
                                                                            : "an exception";
    char what[160];
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2)
        std::snprintf(what, sizeof what, "%s (%s address %p) at %p", kind, r.ExceptionInformation[0] == 1 ? "writing" : "reading",
                      reinterpret_cast<void*>(r.ExceptionInformation[1]), r.ExceptionAddress);
    else
        std::snprintf(what, sizeof what, "%s (code %08lX) at %p", kind, static_cast<unsigned long>(r.ExceptionCode), r.ExceptionAddress);
    report_crash(what);
    std::_Exit(70);
}
#else
void on_signal(int sig, siginfo_t* info, void*) {
    static_assert(std::atomic<const char*>::is_always_lock_free);
    FaultText text;
    text.append("crash: ");
    text.append(fault_signal_name(sig));
    if (info) {
        text.append(" (address 0x");
        text.hex(reinterpret_cast<uintptr_t>(info->si_addr));
        text.append(")");
    }
    text.append("\n");
    if (const char* line = build()) {
        text.append("  build: ");
        text.append(line);
        text.append("\n");
    }
    write_fault_text(text.view());
    std::_Exit(70);
}
#endif
}  // namespace

void install_crash_handler() {
    std::set_terminate(on_terminate);
#if defined(_WIN32)
    SetUnhandledExceptionFilter(on_exception);
#else
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;  // (on prepare_crash_stack's stack where the thread has one)
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGPIPE);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);
#endif
    prepare_crash_stack();
}

void prepare_crash_stack() {
    // Microsoft's runtime keeps the terminate handler per thread (the standard's is the
    // program's): each thread that asks gets it (found by Rhythm Heaven Fever's exception test).
    std::set_terminate(on_terminate);
#if defined(_WIN32)
    // What is left for the handler once the stack has overflowed: without it, a
    // report of the overflow would overflow again and end the program silently.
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
        ~AltStack() {  // the thread ends: the stack goes with it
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

// (Compiled into each platform's kit, and once for each architecture of the macOS one: the
// player's own build of the game says what it runs on.)
const char* platform() {
#if defined(_WIN32)
#define QILIN_PLATFORM_OS "Windows"
#elif defined(__ANDROID__)
#define QILIN_PLATFORM_OS "Android"
#elif defined(__APPLE__) && TARGET_OS_IPHONE
#define QILIN_PLATFORM_OS "iOS"
#elif defined(__APPLE__)
#define QILIN_PLATFORM_OS "macOS"
#else
#define QILIN_PLATFORM_OS "Linux"
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define QILIN_PLATFORM_ARCH "x86-64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define QILIN_PLATFORM_ARCH "ARM64"
#else
#define QILIN_PLATFORM_ARCH "(another CPU)"
#endif
    return QILIN_PLATFORM_OS " " QILIN_PLATFORM_ARCH;
#undef QILIN_PLATFORM_OS
#undef QILIN_PLATFORM_ARCH
}

}  // namespace qilin::rt
