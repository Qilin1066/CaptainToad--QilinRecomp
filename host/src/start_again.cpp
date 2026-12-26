// The program begun again (start_again.hpp).
#include "qilin/host/start_again.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#include <crt_externs.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <unistd.h>

#include <vector>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#endif

namespace qilin::host {

#if defined(_WIN32)

bool can_start_again() { return true; }

bool start_again() {
    std::wstring program(1024, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, program.data(), static_cast<DWORD>(program.size()));
        if (n == 0) return false;
        if (n < program.size()) {
            program.resize(n);
            break;
        }
        program.resize(program.size() * 2);
    }
    std::wstring command = GetCommandLineW();  // (CreateProcessW writes into it)
    STARTUPINFOW start{};
    start.cb = sizeof start;
    PROCESS_INFORMATION made{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &made)) return false;
    AllowSetForegroundWindow(made.dwProcessId);  // (its window comes to the front, as this one's was)
    CloseHandle(made.hThread);
    CloseHandle(made.hProcess);
    return true;
}

bool show_running_copy(const char* title) {
    struct Search {
        wchar_t title[128];
        HWND found;
    } search{};
    if (!MultiByteToWideChar(CP_UTF8, 0, title, -1, search.title, 128)) return false;
    EnumWindows([](HWND window, LPARAM user) -> BOOL {
        Search& s = *reinterpret_cast<Search*>(user);
        wchar_t text[128], kind[16];
        DWORD process = 0;
        GetWindowThreadProcessId(window, &process);
        if (process == GetCurrentProcessId() || !IsWindowVisible(window) || !GetClassNameW(window, kind, 16) ||
            lstrcmpW(kind, L"SDL_app") != 0 || !GetWindowTextW(window, text, 128) || lstrcmpW(text, s.title) != 0)
            return TRUE;
        s.found = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    if (!search.found) return false;
    if (IsIconic(search.found)) ShowWindowAsync(search.found, SW_RESTORE);  // (not waited for: that copy may hang)
    return SetForegroundWindow(search.found) != 0;
}

#elif (defined(__APPLE__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))

bool can_start_again() { return true; }

namespace {
// The graphics driver's and the libraries' files, sockets and devices don't stay open in the new program.
void close_files_on_start() {
    long most = sysconf(_SC_OPEN_MAX);
    if (most < 0 || most > 65536) most = 65536;
    for (int fd = 3; fd < int(most); ++fd)
        if (const int flags = fcntl(fd, F_GETFD); flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}
}  // namespace

bool start_again() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> path(size + 1);
    if (_NSGetExecutablePath(path.data(), &size) != 0) return false;
    char** const arguments = *_NSGetArgv();
    const char* const program = path.data();
#else
    // (Not kept from main: every program of the family has it here.)
    std::ifstream file("/proc/self/cmdline", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (text.empty()) return false;
    if (text.back() != '\0') text += '\0';
    std::vector<char*> list;
    for (size_t at = 0; at < text.size(); at = text.find('\0', at) + 1) list.push_back(text.data() + at);
    list.push_back(nullptr);
    char** const arguments = list.data();
    const char* const program = "/proc/self/exe";
#endif
    close_files_on_start();
#if !defined(__APPLE__)
    // By its own path where that is still the program: begun as /proc/self/exe the process is called "exe", to the
    // system's monitor, the sound mixer and whoever ends it by its name.
    char own[4096];
    if (const ssize_t n = readlink(program, own, sizeof own - 1); n > 0) {
        own[n] = 0;
        struct stat running{}, there{};
        if (stat(program, &running) == 0 && stat(own, &there) == 0 && running.st_ino == there.st_ino && running.st_dev == there.st_dev)
            execv(own, arguments);
    }
#endif
    execv(program, arguments);
    return false;
}

#else

bool can_start_again() { return false; }
bool start_again() { return false; }

#endif

#if !defined(_WIN32)
bool show_running_copy(const char*) { return false; }
#endif

}  // namespace qilin::host
