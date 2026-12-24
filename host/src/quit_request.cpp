// The system asking the program to end (quit_request.hpp; from Wii Sports').
#include "qilin/host/quit_request.hpp"

#include <atomic>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif !defined(QILIN_IOS)
#include <signal.h>
#include <unistd.h>
#endif

namespace qilin::host {

namespace {
std::atomic<int> g_asked{0};  // (lock-free: a signal handler adds to it)
std::atomic<bool> g_soon{false};

#if defined(_WIN32)
BOOL WINAPI on_console_event(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) {
        if (g_asked.fetch_add(1) >= 2) return FALSE;  // a third: the loop isn't answering, the system's own way
        return TRUE;
    }
    request_quit(true);
    // Windows ends the process as soon as this returns: the loop is waited for, within the 5 s the
    // system gives (it doesn't return from ending the program).
    Sleep(4800);
    return TRUE;
}
#elif !defined(QILIN_IOS) && !defined(__ANDROID__)
void on_quit_signal(int) {
    if (g_asked.fetch_add(1) >= 2) _exit(130);  // a third: the loop isn't answering
}
void take_signal(int number) {
    struct sigaction action {};
    action.sa_handler = on_quit_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;  // (a read or write under way goes on)
    struct sigaction before {};
    // (nohup's, or a shell's for a program in the background: left ignored)
    if (sigaction(number, nullptr, &before) == 0 && before.sa_handler == SIG_IGN) return;
    sigaction(number, &action, nullptr);
}
#endif
}  // namespace

void take_quit_requests(bool window) {
#if defined(_WIN32)
    (void)window;
    SetConsoleCtrlHandler(on_console_event, TRUE);
#elif !defined(QILIN_IOS)
    signal(SIGPIPE, SIG_IGN);
#if !defined(__ANDROID__)
    if (!window) take_signal(SIGINT), take_signal(SIGTERM);
    take_signal(SIGHUP);  // (the terminal it was started from closing)
#else
    (void)window;
#endif
#else
    (void)window;
#endif
}

bool quit_requested(bool* soon) {
    if (soon) *soon = g_soon.load(std::memory_order_acquire);
    return g_asked.load(std::memory_order_acquire) != 0;
}

void request_quit(bool soon) {
    if (soon) g_soon.store(true, std::memory_order_release);
    g_asked.fetch_add(1, std::memory_order_acq_rel);
}

}  // namespace qilin::host
