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
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#if defined(__ANDROID__)
#include <fcntl.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <fstream>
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

uint64_t free_memory() {
#if defined(_WIN32)
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
#elif defined(__APPLE__)
    uint64_t all = 0;
    size_t size = sizeof all;
    return sysctlbyname("hw.memsize", &all, &size, nullptr, 0) == 0 ? all / 3 : 0;
#else
    std::ifstream in("/proc/meminfo");
    for (std::string line; std::getline(in, line);)
        if (line.starts_with("MemAvailable:")) return std::strtoull(line.c_str() + 13, nullptr, 10) * 1024;
    return 0;
#endif
}

std::string lift_reach(const std::filesystem::path& game, const std::string& wanted) {
    if (wanted.empty() || wanted == "full") return "full";
    if (wanted != "short") return {};
    std::error_code ec;
    return std::filesystem::exists(game / "lift-full.txt", ec) || ec ? "full" : "short";
}

std::string start_advice(System system, int code) {
    static constexpr const char* kUnpack = " Unpack the download again, all of it, and start from there.";
    if (system == System::Windows) {
        switch (code) {
        case 2:    // ERROR_FILE_NOT_FOUND
        case 3:    // ERROR_PATH_NOT_FOUND
        case 126:  // ERROR_MOD_NOT_FOUND
            return std::string("It isn't there any more: an antivirus program may have taken it away (its history says so).") + kUnpack;
        case 5:    // ERROR_ACCESS_DENIED
            return "Windows didn't allow it: an antivirus program or a rule on this PC blocks it. Look in the antivirus program's "
                   "history and allow the download's folder there, or unpack the download in a folder of your own.";
        case 8:     // ERROR_NOT_ENOUGH_MEMORY
        case 14:    // ERROR_OUTOFMEMORY
        case 1455:  // ERROR_COMMITMENT_LIMIT
            return "The PC's memory and page file are used up: close other programs and try again.";
        case 23:    // ERROR_CRC
        case 1392:  // ERROR_FILE_CORRUPT
            return std::string("The drive can't read it: the file or the drive is damaged.") + kUnpack;
        case 32:  // ERROR_SHARING_VIOLATION
            return "Another program holds it, an antivirus program for the most part: try again in a minute.";
        case 193:  // ERROR_BAD_EXE_FORMAT
        case 216:  // ERROR_EXE_MACHINE_TYPE_MISMATCH
            return std::string("The file is damaged, or this Windows can't run it (the download is for 64-bit Windows 10 and 11).") + kUnpack;
        case 206:  // ERROR_FILENAME_EXCED_RANGE
            return "Its path is too long for Windows: move the download to a folder with a short path, C:\\Games for one.";
        case 225:  // ERROR_VIRUS_INFECTED
        case 226:  // ERROR_VIRUS_DELETED
            return "The antivirus program took it for a virus and blocked it. If you trust the download, allow it in the antivirus "
                   "program's history and unpack it again.";
        case 1260:  // ERROR_ACCESS_DISABLED_BY_POLICY
            return "A rule on this PC forbids it (a work or school PC, or parental controls): whoever looks after the PC can allow it.";
        case 4551:  // ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION
            return "Windows' Smart App Control or a rule on this PC blocks programs that nobody has signed (README.txt, \"Playing\").";
        default: return {};
        }
    }
    // (By number: the codes of Linux and macOS are the same but for the last few, and either is tested on any system.)
    const bool mac = system == System::MacOS;
    if (code == 2)  // ENOENT: also a program whose own loader isn't there
        return mac ? "A part of the app is missing: download it again."
                   : std::string("It isn't there, or this system can't start programs made for others (NixOS: start the launcher in "
                                 "steam-run or with nix-ld).") + kUnpack;
    if (code == 13 || code == 1)  // EACCES, EPERM
        return mac ? "macOS didn't allow it: move the app to the Applications folder and open it once by hand (README.txt)."
                   : "The system didn't allow it: the download is on a drive that no program may be started from (mounted "
                     "\"noexec\", or FAT, exFAT or NTFS without the right to), its files lost their right to be started, or a security "
                     "rule forbids it. Unpack the .tar.gz again in your home folder and start from there.";
    if (code == 8 || (mac && code == 86))  // ENOEXEC, EBADARCH
        return mac ? "The app is damaged: download it again."
                   : std::string("The file is damaged, or it isn't for this processor (the download is for 64-bit PCs, x86-64).") + kUnpack;
    if (code == 12 || code == (mac ? 35 : 11))  // ENOMEM, EAGAIN
        return "The computer has no memory or no room for another program left: close other programs and try again.";
    if (code == 5)  // EIO
        return std::string("The drive can't read it: the file or the drive is damaged.") + kUnpack;
    if (code == 26 && !mac)  // ETXTBSY
        return "Another program is still writing it: try again in a minute.";
    return {};
}

#if defined(__ANDROID__)
namespace {
// posix_spawn, but with the reason where the program can't be started: Android's own leaves that to its child, which ends
// with exit code 127 as if the program had run and failed.
int start_program(pid_t& pid, char* const* argv) {
    int report[2];  // closed by the program's start; what comes out of it before is the reason why there was none
    if (pipe2(report, O_CLOEXEC) != 0) return errno;
    pid = fork();
    if (pid == 0) {  // (only calls allowed between fork and exec: other threads may hold any lock)
        execve(argv[0], argv, environ);
        const int why = errno;
        (void)!write(report[1], &why, sizeof why);
        _exit(127);
    }
    const int forked = errno;
    close(report[1]);
    int why = 0;
    ssize_t got = 0;
    if (pid > 0) {
        do got = read(report[0], &why, sizeof why);
        while (got < 0 && errno == EINTR);
    }
    close(report[0]);
    if (pid < 0) return forked;
    if (got != ssize_t(sizeof why)) return 0;
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    return why;
}
}  // namespace
#endif

int run_program(const std::filesystem::path& program, const std::vector<std::string>& args, std::string& error) {
#if defined(_WIN32)
    std::wstring command = quote_windows_argument(program.wstring());
    for (const std::string& a : args) command += L" " + quote_windows_argument(qilin::native_path(a).wstring());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        const DWORD code = GetLastError();
        const std::string advice = start_advice(System::Windows, static_cast<int>(code));
        error = "Can't start " + qilin::utf8_path(program) + " (Windows error " + std::to_string(code) + ")." +
                (advice.empty() ? "" : " " + advice);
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
#if defined(__ANDROID__)
    const int rc = start_program(pid, argv.data());
#else
    const int rc = posix_spawn(&pid, owned[0].c_str(), nullptr, nullptr, argv.data(), environ);
#endif
    if (rc != 0) {
#if defined(__APPLE__)
        const std::string advice = start_advice(System::MacOS, rc);
#else
        const std::string advice = start_advice(System::Linux, rc);
#endif
        error = "Can't start " + owned[0] + ": " + std::strerror(rc) + "." + (advice.empty() ? "" : " " + advice);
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
    const int signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    error = owned[0] + " ended by signal " + std::to_string(signal) +
            (signal == SIGKILL ?
#if defined(__APPLE__)  // (a program whose signature no longer fits its file is ended so, with nothing said)
                               " (macOS stopped it: memory ran out, and closing other programs helps, or the app was changed since it was "
                               "downloaded: download it again)"
#else
                               " (the system stopped it: usually memory ran out; close other programs and try again)"
#endif
             : signal == SIGSEGV || signal == SIGABRT || signal == SIGBUS || signal == SIGILL ? " (it crashed)" : "") + ".";
    return -1;
#endif
}

}  // namespace toad
