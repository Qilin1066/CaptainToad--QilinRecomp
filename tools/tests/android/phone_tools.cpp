// The programs that the Android app builds the game with (qilin, the C++ compiler, the linker), each played by this one:
// tools/tests/android_build_test.py. It writes what the app looks for, notes each call in QILIN_TEST_CALLS, and
//   QILIN_TEST_CUT=n   at the n-th call writes half of its file, then ends the app under it, as Android or a battery does;
//   QILIN_TEST_FAIL=x  as a compiler, fails at x with an error, while all others speak of another one;
//   QILIN_TEST_KILL=x  is itself ended the first time it is asked for x, as Android does when memory is short.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <tlhelp32.h>
#else
#include <csignal>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

std::string variable(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

void end_app() {
#if defined(_WIN32)
    PROCESSENTRY32 entry{};
    entry.dwSize = sizeof entry;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    for (BOOL ok = Process32First(all, &entry); ok; ok = Process32Next(all, &entry))
        if (entry.th32ProcessID == GetCurrentProcessId()) break;
    const HANDLE app = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ParentProcessID);
    TerminateProcess(app, 9);
    WaitForSingleObject(app, 5000);
#else
    kill(getppid(), SIGKILL);
#endif
    std::exit(9);
}

std::string read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

bool cut = false;

void write(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text.substr(0, cut ? text.size() / 2 : text.size());
    if (cut) end_app();
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    const auto after = [&](const std::string& name) {
        const auto at = std::find(args.begin(), args.end(), name);
        return at == args.end() || at + 1 == args.end() ? std::string() : *(at + 1);
    };
    const std::string output = after("-o"), source = after("-c");
    std::string what = args.empty() ? "" : args[0];
    if (what == "clang") what = source.empty() ? "headers" : "compile " + fs::path(source).filename().string();

    const fs::path calls = variable("QILIN_TEST_CALLS");
    int number = 1;
    for (;; ++number) {  // (several run at once: the number is whoever makes the file first's)
#if defined(_WIN32)
        const HANDLE made = CreateFileW((calls / std::to_string(number)).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (made == INVALID_HANDLE_VALUE) continue;
        CloseHandle(made);
#else
        std::FILE* made = std::fopen((calls / std::to_string(number)).c_str(), "wx");
        if (!made) continue;
        std::fclose(made);
#endif
        break;
    }
    std::ofstream(calls / std::to_string(number)) << what;
    cut = variable("QILIN_TEST_CUT") == std::to_string(number);
    if (variable("QILIN_TEST_KILL") == what && !fs::exists(calls / "killed")) {
        std::ofstream(calls / "killed") << what;
        return 128 + 9;
    }

    if (const std::string failing = variable("QILIN_TEST_FAIL"); !failing.empty() && !source.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // (beside another)
        std::puts(what == failing ? "error: not C++" : "error: out of memory");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (what == failing) return 1;
    }

    if (what == "extract") {
        write(fs::path(after("--out")) / "layout.txt", "exefs");
    } else if (what == "lift") {
        for (const char* module : {"main", "sdk"}) {
            write(fs::path(args.at(2)) / module / "funcs.h", "// headers\n");
            for (int i = 0; i < 4; ++i)
                write(fs::path(args.at(2)) / module / ("code_00" + std::to_string(i) + ".cpp"), std::string(module) + std::string(100 + 10 * i, char('0' + i)));
        }
    } else if (what == "shaders") {
        write(fs::path(args.at(1)) / "shaders.pack", "shaders");
    } else if (what == "headers") {
        write(output, "read");
    } else if (!source.empty()) {
        write(output, "<" + read(source) + ">");
    } else if (what == "ld.lld") {
        std::vector<std::string> parts;  // (sorted: a kept file is called after its digest, a new one after its number)
        for (const std::string& arg : args)
            if (arg.ends_with(".o") && read(arg).starts_with("<")) parts.push_back(read(arg));
        std::sort(parts.begin(), parts.end());
        std::string all;
        for (const std::string& part : parts) all += part;
        write(output, all);
    }
    if (cut) end_app();  // (a call that writes nothing)
    return 0;
}
