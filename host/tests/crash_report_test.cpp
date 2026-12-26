// What a crash says on Windows: the fault, and who called the place it happened in.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "qilin/host/crash_report.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace {
#if defined(_MSC_VER) && !defined(__clang__)
#define TEST_NOINLINE __declspec(noinline)
#else
#define TEST_NOINLINE __attribute__((noinline))
#endif

volatile int g_sink = 0;
int* volatile g_nowhere = nullptr;

LONG CALLBACK on_fault(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    static char what[1024];
    qilin::host::describe_exception(e, what, sizeof what);
    const char* const callers = qilin::host::crash_callers();
    std::printf("%s\ncalled from %s\n", what, callers);
    int found = 0;
    for (const char* p = callers; (p = std::strstr(p, "crash_report_test")) != nullptr; ++p) ++found;
    // inner's two callers and main at the least, all in this program; then the system's start of a program.
    const bool good = std::strstr(what, "an access violation (writing address") && found >= 3 && std::strstr(callers, " < ");
    // And the dump: it is one ("MDMP"), and not an empty one.
    char dump[64];  // (this run's own: another may be running)
    std::snprintf(dump, sizeof dump, "crash_report_test-%lu.dmp", GetCurrentProcessId());
    char head[4] = {};
    bool dumped = qilin::host::write_crash_dump(dump);
    if (std::FILE* f = std::fopen(dump, "rb")) {
        dumped = dumped && std::fread(head, 1, 4, f) == 4 && std::memcmp(head, "MDMP", 4) == 0 && std::fseek(f, 0, SEEK_END) == 0 && std::ftell(f) > 10'000;
        std::fclose(f);
    } else {
        dumped = false;
    }
    std::remove(dump);
    std::printf("dump: %s\n", dumped ? "passed" : "FAILED");
    std::puts(good && dumped ? "crash_report_test: passed" : "crash_report_test: FAILED");
    std::fflush(stdout);
    std::_Exit(good && dumped ? 0 : 1);
}

TEST_NOINLINE void inner() {
    *g_nowhere = 1;
    g_sink = g_sink + 1;
}
TEST_NOINLINE void middle() {
    inner();
    g_sink = g_sink + 1;
}
TEST_NOINLINE void outer() {
    middle();
    g_sink = g_sink + 1;
}
}  // namespace

int main() {
    if (*qilin::host::crash_callers()) return 1;  // (nothing crashed yet)
    AddVectoredExceptionHandler(1, on_fault);
    outer();
    return 1;
}
#else
#include <sys/wait.h>
#include <unistd.h>

namespace {
volatile int g_sink = 0;
int* volatile g_nowhere = nullptr;
int g_out = -1;

void on_fault(int number, siginfo_t* info, void* context) {
    char what[256];
    qilin::host::describe_signal(number, info, context, what, sizeof what);
    const char* const callers = qilin::host::crash_callers();
    (void)!write(g_out, what, std::strlen(what));
    (void)!write(g_out, "\ncalled from ", 13);
    (void)!write(g_out, callers, std::strlen(callers));
    _exit(3);
}
__attribute__((noinline)) void inner() {
    *g_nowhere = 1;
    g_sink = g_sink + 1;
}
__attribute__((noinline)) void middle() {
    inner();
    g_sink = g_sink + 1;
}
__attribute__((noinline)) void outer() {
    middle();
    g_sink = g_sink + 1;
}

int fault_test() {
    int ends[2];
    if (pipe(ends) != 0) return 1;
    const pid_t child = fork();
    if (child == 0) {
        g_out = ends[1];
        qilin::host::prepare_signal_reports();
        struct sigaction action {};
        action.sa_sigaction = on_fault;
        action.sa_flags = SA_SIGINFO;
        for (int s : qilin::host::kCrashSignals) sigaction(s, &action, nullptr);
        outer();
        _exit(1);
    }
    close(ends[1]);
    std::string said;
    char part[512];
    for (ssize_t n; (n = read(ends[0], part, sizeof part)) > 0;) said.append(part, size_t(n));
    close(ends[0]);
    int status = 0;
    waitpid(child, &status, 0);
    std::printf("%s\n", said.c_str());
    int found = 0;
    for (size_t at = 0; (at = said.find("crash_report_test+0x", at)) != said.npos; ++at) ++found;
    const bool good = WIFEXITED(status) && WEXITSTATUS(status) == 3 && said.find("a segmentation fault") != said.npos && found >= 3;
    std::puts(good ? "callers: passed" : "callers: FAILED");
    return good ? 0 : 1;
}
}  // namespace

int main() {
    if (*qilin::host::crash_callers()) return 1;  // (nothing crashed yet)
    setenv("QILIN_NO_STOP_BOX", "1", 1);
    if (!qilin::host::messages_are_seen()) return 1;
    qilin::host::show_stop_reason("crash_report_test", "nobody sees this");
    char what[256];
    qilin::host::prepare_signal_reports();
    qilin::host::describe_signal(SIGABRT, nullptr, nullptr, what, sizeof what);
    const bool good = std::strcmp(what, "an abort") == 0;
    std::puts(good ? "crash_report_test: passed" : "crash_report_test: FAILED");
#if defined(__SANITIZE_ADDRESS__)
    return good ? 0 : 1;  // (its own handlers)
#else
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
    return good ? 0 : 1;
#endif
#endif
    return good && fault_test() == 0 ? 0 : 1;
#endif
}
#endif
