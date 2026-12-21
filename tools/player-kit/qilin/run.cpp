// Running another program (run.hpp).
#include "run.hpp"

#include "qilin/path.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#else
#include <cerrno>
#include <cstring>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace toad {

std::wstring quote_windows_argument(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
        } else {
            out.append(backslashes, L'\\');
        }
        backslashes = 0;
        out += c;
    }
    out.append(backslashes * 2, L'\\');
    return out + L"\"";
}

int run_program(const std::filesystem::path& program, const std::vector<std::string>& args, std::string& error) {
#if defined(_WIN32)
    std::wstring command = quote_windows_argument(program.wstring());
    for (const std::string& a : args) command += L" " + quote_windows_argument(qilin::native_path(a).wstring());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        error = "Can't start " + qilin::utf8_path(program) + " (Windows error " + std::to_string(GetLastError()) + ").";
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    // A crash ends a program with a Windows status (0xC0000005 an access violation, 0xC0000017 out of memory,
    // 0xC00000FD a stack overflow, 0xE0434352 an exception .NET didn't catch): negative as an int, where the callers
    // expect `error` said. Said, with what it means where it is a common one.
    if (code >= 0x80000000u) {
        char hex[16];
        std::snprintf(hex, sizeof hex, "0x%08lX", static_cast<unsigned long>(code));
        const char* what = code == 0xC0000005u   ? " (it crashed)"
                           : code == 0xC0000017u ? " (out of memory)"
                           : code == 0xC00000FDu ? " (a stack overflow)"
                           : code == 0xE0434352u ? " (an error .NET didn't catch)"
                           : code == 0xC000013Au ? " (stopped with Ctrl+C)"
                                                 : "";
        error = qilin::utf8_path(program.filename()) + " ended with Windows status " + hex + what + ".";
        return -1;
    }
    return static_cast<int>(code);
#else
    std::vector<std::string> owned;
    owned.push_back(program.string());
    owned.insert(owned.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& s : owned) argv.push_back(s.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, owned[0].c_str(), nullptr, nullptr, argv.data(), environ);
    if (rc != 0) {
        error = "Can't start " + owned[0] + ": " + std::strerror(rc) + ".";
        return -1;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            error = "Lost track of " + owned[0] + ".";
            return -1;
        }
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    error = owned[0] + " ended by signal " + std::to_string(WIFSIGNALED(status) ? WTERMSIG(status) : 0) + ".";
    return -1;
#endif
}

}  // namespace toad
