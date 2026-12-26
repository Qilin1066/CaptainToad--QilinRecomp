// A sampling profiler for the game on Windows, from outside the process: no rebuild, no administrator rights (ETW's
// kernel sampling needs them). It starts the program with its output piped, and while a window is open (from a line
// of output containing --start's text to one containing --stop's, or the whole run) it:
//
// - reads each of the program's threads' CPU time (cycle counts every tick; kernel + user times at the window's
//   ends), so idle threads cost nothing;
// - samples the threads that ran since the last tick: the thread is suspended just long enough to take its
//   registers and the top of its stack, and the stack is walked afterwards (dbghelp's StackWalk64 over the copy);
// - at the end, names every frame by the program's PDB (dbghelp) and writes a report: per thread CPU time, the
//   time by category (guest code, runtime/HLE, NVN layer, renderer replay, driver, OS, C library) by the frame that
//   ran and by the runtime frame that called it, and the hottest functions, self and inclusive.
//
// Build (zig, from the repository):
//   zig c++ -std=c++23 -O2 -target x86_64-windows-gnu tools/perf/toad_sampler.cpp -o toad_sampler.exe -ldbghelp -lpsapi -lwinmm -lshell32
// Use:
//   toad_sampler [--hz 1000] [--stack 32] [--blocked NAME] [--only NAME] [--seconds N] [--start TEXT] [--stop TEXT]
//                [--thread-refresh-ms 1000] [--out report.txt] [--log run.log]
//                [--raw samples.txt] -- program args...
// --seconds N ends the program after N seconds (for one that runs until closed).
// --only NAME samples only the thread named NAME (CPU times are still every thread's).
// --blocked NAME samples the thread named NAME also while it waits, so its waits show where they are.
// --thread-refresh-ms sets how often to check for additional threads. Shorter intervals can find short-lived workers.
// --hz 0 takes no samples (CPU times only: the run undisturbed). --raw writes every sample's frames, for scripts:
// first a "#mark <ms> <line>" line for each line of output with "present #" (the program's own milestones, to line
// samples up with its frames), then a line per sample: the time (ms since launch), the thread, its frames.
#if !defined(_WIN32)
#include <cstdio>
int main() {
    std::fputs("toad_sampler: Windows only\n", stderr);
    return 1;
}
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
// (after windows.h)
#include <dbghelp.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../runtime/include/qilin/command_line.hpp"
#include "../../runtime/include/qilin/path.hpp"
#include "../../runtime/include/qilin/rt/file.hpp"
#include "../../runtime/include/qilin/rt/options.hpp"

namespace {

struct Options {
    unsigned hz = 1000;
    unsigned stack = 32;
    unsigned thread_refresh_ms = 1000;
    std::string start, stop, out, log, raw;
    std::string blocked;  // --blocked NAME: the thread so named is sampled while it waits too
    std::string only;     // --only NAME: only the thread so named is sampled (more often, the walks being fewer)
    double seconds = 0;   // --seconds: the program is ended after this long (0: it ends by itself)
    std::vector<std::string> command;
};

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "toad_sampler: %s (error %lu)\n", what, GetLastError());
    std::exit(2);
}

[[noreturn]] void argument_error(const std::string& reason) {
    std::fprintf(stderr, "toad_sampler: %s\n", reason.c_str());
    std::exit(2);
}

void print_usage() {
    std::puts("usage: toad_sampler [--hz N] [--stack N] [--blocked NAME] [--only NAME] [--seconds N]\n"
              "                    [--start TEXT] [--stop TEXT] [--thread-refresh-ms N]\n"
              "                    [--out FILE] [--log FILE] [--raw FILE] -- program args...");
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n < 2) return {};
    std::string s(static_cast<std::size_t>(n), '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr)) return {};
    s.pop_back();
    return s;
}

// One argument quoted for CreateProcess's command line (the C runtime's rules).
std::wstring quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t ch : a) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        q.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        q += ch;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}

double qpc_ms(int64_t ticks) {
    static const double per_ms = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1000.0;
    }();
    return double(ticks) / per_ms;
}

int64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// A thread's cycles so far (exact, where GetThreadTimes counts whole scheduler quanta).
uint64_t thread_time(HANDLE h) {
    ULONG64 cycles = 0;
    QueryThreadCycleTime(h, &cycles);
    return cycles;
}

// The cycle counter's rate (the time stamp counter's, which thread cycle times count), per millisecond.
double cycles_per_ms() {
    const int64_t q0 = qpc();
    const uint64_t c0 = __rdtsc();
    Sleep(200);
    const int64_t q1 = qpc();
    const uint64_t c1 = __rdtsc();
    return double(c1 - c0) / qpc_ms(q1 - q0);
}

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);

struct Thread {
    DWORD tid = 0;
    HANDLE handle = nullptr;
    std::string name;
    uint64_t last_cycles = 0;
    uint64_t time_at_start = 0, time_at_stop = 0;  // QueryThreadCycleTime at the window's ends
    bool started = false, stopped = false, gone = false;
    uint64_t samples = 0;
};

struct Module {
    uint64_t base = 0, size = 0;
    std::string path, name;
};

// The window's state, shared with the output reader.
std::atomic<int> g_window{0};  // 0 before, 1 open, 2 closed
std::atomic<int64_t> g_window_start{0}, g_window_stop{0};
std::mutex g_marks_lock;
std::vector<std::pair<int64_t, std::string>> g_marks;  // lines of output with "present #", and when

void read_output(HANDLE pipe, const Options& o, FILE* log, const std::atomic<bool>& finished) {
    std::string line;
    char buf[4096];
    DWORD got = 0;
    auto take = [&](const std::string& l) {
        if (!o.raw.empty() && l.find("present #") != std::string::npos) {
            std::lock_guard lk(g_marks_lock);
            g_marks.emplace_back(qpc(), l);
        }
        if (g_window.load() == 0 && !o.start.empty() && l.find(o.start) != std::string::npos) {
            g_window_start = qpc();
            g_window = 1;
            std::fprintf(stderr, "toad_sampler: window opens: %s\n", l.c_str());
        } else if (g_window.load() == 1 && !o.stop.empty() && l.find(o.stop) != std::string::npos) {
            g_window_stop = qpc();
            g_window = 2;
            std::fprintf(stderr, "toad_sampler: window closes: %s\n", l.c_str());
        }
    };
    std::optional<DWORD> remaining;
    for (;;) {
        if (finished.load() && !remaining) {
            DWORD pending = 0;
            if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &pending, nullptr)) break;
            remaining = pending;
        }
        const DWORD length = remaining ? std::min<DWORD>(*remaining, sizeof buf) : DWORD(sizeof buf);
        if (!length) break;
        if (!ReadFile(pipe, buf, length, &got, nullptr)) {
            if (GetLastError() == ERROR_OPERATION_ABORTED && finished.load() && !remaining) continue;
            break;
        }
        if (!got) break;
        if (remaining) *remaining -= got;
        if (log) std::fwrite(buf, 1, got, log);
        for (DWORD k = 0; k < got; ++k) {
            if (buf[k] == '\n') {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                take(line);
                line.clear();
            } else {
                line += buf[k];
            }
        }
    }
    if (!line.empty()) take(line);
    if (log) std::fflush(log);
}

// The stack copy a sample walks: reads inside it come from the copy, the rest (code, unwind data) from the process.
struct StackCopy {
    uint64_t base = 0;
    std::array<uint8_t, 32 * 1024> bytes;
    size_t available = 0;
};
thread_local const StackCopy* t_stack = nullptr;

BOOL CALLBACK read_memory(HANDLE process, DWORD64 address, PVOID out, DWORD size, LPDWORD read) {
    if (t_stack && address >= t_stack->base) {
        const uint64_t offset = address - t_stack->base;
        if (offset <= t_stack->available && size <= t_stack->available - offset) {
            std::memcpy(out, t_stack->bytes.data() + offset, size);
            if (read) *read = size;
            return TRUE;
        }
    }
    SIZE_T n = 0;
    const BOOL ok = ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), out, size, &n);
    if (read) *read = DWORD(n);
    return ok && n == size;
}

struct Sample {
    int64_t t = 0;        // when it was taken (QueryPerformanceCounter)
    uint32_t thread = 0;  // index into threads
    std::size_t first = 0, count = 0;  // frames in the frame pool
};

// Categories, by the function's name and module.
enum Category { kGuest, kNvn, kRender, kGpuXlate, kHost, kAudio, kRuntime, kLibc, kDriver, kOs, kWait, kOther, kCategoryCount };
const char* kCategoryNames[kCategoryCount] = {"guest code",      "NVN layer (nx::nvn)", "renderer replay (nx::render)",
                                              "shader xlate (nx::gpu)", "host layer (qilin)", "audio (nx::audio)",
                                              "runtime/HLE (nx::)", "C/C++ library",       "driver (GPU/Vulkan)",
                                              "OS (ntdll/kernel)",  "waiting (off CPU)", "other"};

bool starts(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

bool is_guest(const std::string& n) {
    // The lifter's functions: main_XXXXXXXX, sdk_XXXXXXXX (and any rtld_).
    const size_t u = n.find('_');
    if (u == std::string::npos || n.size() - u - 1 < 8) return false;
    const std::string prefix = n.substr(0, u);
    if (prefix != "main" && prefix != "sdk" && prefix != "rtld") return false;
    for (size_t k = u + 1; k < n.size(); ++k)
        if (!std::isxdigit(static_cast<unsigned char>(n[k]))) return false;
    return true;
}

Category categorize(const std::string& name, const std::string& module, bool in_main_image) {
    std::string m = module;
    for (char& ch : m) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (!in_main_image) {
        if (starts(m, "nvogl") || starts(m, "nvgpucomp") || starts(m, "nvwgf") || starts(m, "nvd3d") ||
            starts(m, "vulkan-1") || starts(m, "amdvlk") || starts(m, "igvk") || starts(m, "nvldumd"))
            return kDriver;
        // A thread stopped in a wait: sampled because it ran since the last tick, but not running now.
        if (starts(m, "ntdll") && (name.find("Wait") != std::string::npos || name.find("Delay") != std::string::npos ||
                                   name.find("AlertByThreadId") != std::string::npos ||
                                   name.find("RemoveIoCompletion") != std::string::npos))
            return kWait;
        if (starts(m, "ntdll") || starts(m, "kernel32") || starts(m, "kernelbase") || starts(m, "win32u") ||
            starts(m, "user32") || starts(m, "gdi32"))
            return kOs;
        if (starts(m, "ucrtbase") || starts(m, "msvcrt") || starts(m, "vcruntime") || starts(m, "libc++") ||
            starts(m, "msvcp"))
            return kLibc;
        return kOther;
    }
    if (is_guest(name)) return kGuest;
    // Names as dbghelp gives them (undecorated C++: "nx::render::detail::Replayer::draw").
    auto has = [&](const char* p) { return name.find(p) != std::string::npos; };
    if (starts(name, "nx::nvn::") || starts(name, "nvn")) return kNvn;
    if (starts(name, "nx::render::")) return kRender;
    if (starts(name, "nx::gpu::")) return kGpuXlate;
    if (starts(name, "qilin::")) return kHost;
    if (starts(name, "nx::audio::")) return kAudio;
    if (starts(name, "nx::") || starts(name, "`anonymous namespace'::") || has("nx_hle")) return kRuntime;
    if (starts(name, "std::") || starts(name, "mem") || starts(name, "str") || starts(name, "__") ||
        starts(name, "operator new") || starts(name, "operator delete") || starts(name, "malloc") ||
        starts(name, "free") || starts(name, "_") || starts(name, "pthread") || starts(name, "abort"))
        return kLibc;
    return kOther;
}

}  // namespace

int main(int argc, char** argv) {
    const qilin::CommandLine arguments(argc, argv);
    Options o;
    int k = 1;
    for (; k < arguments.count(); ++k) {
        std::string a = arguments.values()[k];
        if (a == "--") {
            ++k;
            break;
        }
        std::optional<std::string> attached;
        if (const auto equal = a.find('='); equal != a.npos && a.starts_with("--")) {
            attached = a.substr(equal + 1);
            a.erase(equal);
        }
        auto value = [&]() -> std::string {
            if (attached) return *attached;
            if (k + 1 >= arguments.count() || std::string_view(arguments.values()[k + 1]).starts_with("--"))
                argument_error("missing value for " + a);
            return arguments.values()[++k];
        };
        if ((a == "--help" || a == "-h") && !attached) {
            print_usage();
            return 0;
        }
        if (a == "--hz" || a == "--stack" || a == "--thread-refresh-ms") {
            const auto number = qilin::rt::parse_integer<unsigned>(value());
            if (!number || (a != "--hz" && *number == 0))
                argument_error(a + (a == "--hz" ? " needs a nonnegative whole number" : " needs a positive whole number"));
            if (a == "--hz") o.hz = *number;
            else if (a == "--stack") o.stack = *number;
            else o.thread_refresh_ms = *number;
        }
        else if (a == "--blocked") o.blocked = value();
        else if (a == "--only") o.only = value();
        else if (a == "--seconds") {
            const auto number = qilin::rt::parse_finite_real(value());
            if (!number || *number < 0) argument_error("--seconds needs a finite nonnegative number");
            o.seconds = *number;
        }
        else if (a == "--start") o.start = value();
        else if (a == "--stop") o.stop = value();
        else if (a == "--out") o.out = value();
        else if (a == "--log") o.log = value();
        else if (a == "--raw") o.raw = value();
        else argument_error("unknown option " + a);
    }
    for (; k < arguments.count(); ++k) o.command.push_back(arguments.values()[k]);
    if (o.command.empty() || o.command.front().empty()) argument_error("no program given (after --)");

    std::array outputs{qilin::native_path(o.out), qilin::native_path(o.log), qilin::native_path(o.raw)};
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        if (outputs[i].empty()) continue;
        std::error_code ec;
        outputs[i] = qilin::normal_path(std::filesystem::absolute(outputs[i], ec));
        if (ec) argument_error("can't resolve an output path: " + ec.message());
        for (std::size_t j = 0; j < i; ++j) {
            if (outputs[j].empty()) continue;
            const bool same_name = CompareStringOrdinal(outputs[i].c_str(), -1, outputs[j].c_str(), -1, TRUE) == CSTR_EQUAL;
            if (same_name || std::filesystem::equivalent(outputs[i], outputs[j], ec))
                argument_error("--out, --log and --raw need separate files");
        }
    }
    bool output_failed = false;
    const auto open_output = [&](std::size_t i) -> FILE* {
        if (outputs[i].empty()) return nullptr;
        if (FILE* file = qilin::rt::open_file(outputs[i], i == 1 ? "wb" : "w")) return file;
        output_failed = true;
        std::fprintf(stderr, "toad_sampler: can't write %s: %s\n", qilin::utf8_path(outputs[i]).c_str(),
                     std::strerror(errno));
        return nullptr;
    };
    const auto close_output = [&](FILE* file) {
        if (!file) return;
        if (std::ferror(file)) output_failed = true;
        if (std::fclose(file) != 0) output_failed = true;
    };
    const double per_ms = cycles_per_ms();

    // The program, its output (both streams) into one pipe.
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out_read = nullptr, out_write = nullptr;
    if (!CreatePipe(&out_read, &out_write, &sa, 1 << 16)) fail("CreatePipe");
    if (!SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0)) fail("SetHandleInformation");
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) fail("open NUL");
    HANDLE drained = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!drained) fail("CreateEvent");
    SIZE_T attribute_bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
    if (!attribute_bytes) fail("find process attribute size");
    auto storage = std::make_unique<unsigned char[]>(attribute_bytes);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_bytes)) fail("make process attributes");
    HANDLE inherited[] = {nul, out_write};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof inherited,
                                   nullptr, nullptr)) fail("set inherited output handles");

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out_write;
    si.lpAttributeList = attributes;
    std::wstring line;
    for (const std::string& a : o.command) line += (line.empty() ? L"" : L" ") + quote(widen(a));
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                                        nullptr, nullptr, &si.StartupInfo, &pi);
    const DWORD launch_error = started ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(attributes);
    CloseHandle(out_write);
    CloseHandle(nul);
    if (!started) {
        SetLastError(launch_error);
        fail("CreateProcess");
    }
    FILE* log = open_output(1);
    const int64_t launched = qpc();
    if (o.start.empty()) {
        g_window_start = launched;
        g_window = 1;
    }
    std::atomic<bool> stop_reader{false};
    std::thread reader([&] {
        read_output(out_read, o, log, stop_reader);
        SetEvent(drained);
    });

    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    if (!SymInitializeW(pi.hProcess, nullptr, FALSE)) fail("SymInitialize");

    const auto get_description =
        reinterpret_cast<GetThreadDescriptionFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));

    std::vector<Thread> threads;
    std::unordered_map<DWORD, size_t> by_tid;
    std::vector<Module> modules;
    std::unordered_set<uint64_t> module_bases;
    std::vector<Sample> samples;
    std::vector<uint64_t> frames;
    uint64_t main_base = 0, main_size = 0;

    const auto finish_thread = [&](Thread& t) {
        if (t.started && !t.stopped) {
            t.time_at_stop = std::max(t.last_cycles, thread_time(t.handle));
            t.stopped = true;
        }
        by_tid.erase(t.tid);
        CloseHandle(t.handle);
        t.handle = nullptr;
        t.gone = true;
    };
    auto refresh_threads = [&] {
        for (Thread& t : threads)
            if (!t.gone && WaitForSingleObject(t.handle, 0) == WAIT_OBJECT_0) finish_thread(t);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) return;
        THREADENTRY32 te{};
        te.dwSize = sizeof te;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pi.dwProcessId || by_tid.count(te.th32ThreadID)) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE,
                                  FALSE, te.th32ThreadID);
            if (!h) continue;
            if (GetProcessIdOfThread(h) != pi.dwProcessId) {
                CloseHandle(h);
                continue;
            }
            Thread t;
            t.tid = te.th32ThreadID;
            t.handle = h;
            if (te.th32ThreadID == pi.dwThreadId) t.name = "main";
            ULONG64 cycles = 0;
            QueryThreadCycleTime(h, &cycles);
            t.last_cycles = cycles;
            by_tid[t.tid] = threads.size();
            threads.push_back(std::move(t));
        }
        CloseHandle(snap);
        for (Thread& t : threads) {
            if (t.gone || !get_description) continue;
            PWSTR d = nullptr;
            if (SUCCEEDED(get_description(t.handle, &d)) && d) {
                const std::string n = narrow(d);
                if (!n.empty()) t.name = n;
                LocalFree(d);
            }
        }
    };
    std::vector<HMODULE> module_handles(128);
    std::vector<wchar_t> module_path(MAX_PATH * 2);
    auto refresh_modules = [&] {
        DWORD need = 0;
        const auto enumerate = [&] {
            return EnumProcessModulesEx(pi.hProcess, module_handles.data(),
                                        static_cast<DWORD>(module_handles.size() * sizeof(HMODULE)), &need,
                                        LIST_MODULES_ALL);
        };
        if (!enumerate()) return;
        if (need / sizeof(HMODULE) > module_handles.size()) {
            module_handles.resize(need / sizeof(HMODULE));
            if (!enumerate()) return;
        }
        const std::size_t count = std::min<std::size_t>(need / sizeof(HMODULE), module_handles.size());
        for (std::size_t m = 0; m < count; ++m) {
            const auto handle = module_handles[m];
            const uint64_t base = reinterpret_cast<uint64_t>(handle);
            if (module_bases.contains(base)) continue;
            MODULEINFO mi{};
            if (!GetModuleInformation(pi.hProcess, handle, &mi, sizeof mi)) continue;
            DWORD length = 0;
            for (;;) {
                length = GetModuleFileNameExW(pi.hProcess, handle, module_path.data(), static_cast<DWORD>(module_path.size()));
                if (length < module_path.size() - 1 || module_path.size() >= 32768) break;
                module_path.resize(std::min<std::size_t>(module_path.size() * 2, 32768));
            }
            if (!length || length >= module_path.size()) continue;
            module_path[length] = L'\0';
            const wchar_t* path = module_path.data();
            module_bases.insert(base);
            Module mod;
            mod.base = base, mod.size = mi.SizeOfImage, mod.path = narrow(path);
            const size_t slash = mod.path.find_last_of("\\/");
            mod.name = slash == std::string::npos ? mod.path : mod.path.substr(slash + 1);
            if (!SymLoadModuleExW(pi.hProcess, nullptr, path, nullptr, base, mi.SizeOfImage, nullptr, 0) &&
                GetLastError() != ERROR_SUCCESS)
                std::fprintf(stderr, "toad_sampler: no symbols for %s\n", mod.name.c_str());
            if (m == 0) main_base = base, main_size = mi.SizeOfImage;
            modules.push_back(std::move(mod));
        }
    };

    timeBeginPeriod(1);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const int64_t period = std::max<int64_t>(1, freq.QuadPart / (o.hz ? o.hz : 100));
    const auto refresh_period = std::max<int64_t>(1, (freq.QuadPart / 1000) * o.thread_refresh_ms);
    int64_t next = qpc(), next_thread_refresh = 0, next_module_refresh = 0;
    int last_window = -1;
    int64_t cost_refresh = 0, cost_suspend = 0, cost_walk = 0, ticks = 0, refreshes = 0;
    StackCopy copy;
    // Cycles a thread must have used since the last tick to be sampled: a tenth of a tick (at 3 GHz or so).
    const uint64_t busy_cycles = o.hz ? 300'000'000ull / o.hz : 0;
    for (;;) {
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
        if (o.seconds > 0 && qpc_ms(qpc() - launched) > o.seconds * 1000.0) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
        const int64_t now = qpc();
        const int window = g_window.load();
        const bool changed = window != last_window;
        if (changed || (window != 2 && now >= next_thread_refresh)) {
            const int64_t r0 = qpc();
            refresh_threads();
            const int64_t finished = qpc();
            cost_refresh += finished - r0, ++refreshes;
            next_thread_refresh = finished + refresh_period;
        }
        if (window != 2 && now >= next_module_refresh) {
            refresh_modules();
            next_module_refresh = qpc() + freq.QuadPart;
        }
        if (changed) {  // the window's ends: every thread's time
            for (Thread& t : threads) {
                if (t.gone) continue;
                if (window == 1 && !t.started) {
                    t.time_at_start = o.start.empty() ? 0 : thread_time(t.handle);
                    t.started = true;
                }
                if (window == 2 && t.started && !t.stopped) {
                    t.time_at_stop = std::max(t.last_cycles, thread_time(t.handle));
                    t.stopped = true;
                }
            }
            last_window = window;
        }
        if (window == 2) {
            // The stop marker closes the sample window. Keep applying the child's time limit while it finishes.
            Sleep(10);
            continue;
        }
        for (size_t ti = 0; ti < threads.size(); ++ti) {
            Thread& t = threads[ti];
            if (t.gone) continue;
            if (window == 1 && !t.started) t.time_at_start = 0, t.started = true;  // born inside the window
            ULONG64 cycles = 0;
            if (!QueryThreadCycleTime(t.handle, &cycles)) {
                finish_thread(t);
                continue;
            }
            const bool ran = cycles >= t.last_cycles && cycles - t.last_cycles >= busy_cycles;
            t.last_cycles = cycles;
            if (window != 1 || !o.hz || (!ran && !(!o.blocked.empty() && t.name == o.blocked))) continue;
            if (!o.only.empty() && t.name != o.only) continue;
            const int64_t s0 = qpc();
            if (SuspendThread(t.handle) == DWORD(-1)) {
                finish_thread(t);
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            const BOOL got = GetThreadContext(t.handle, &ctx);
            if (got) {
                copy.base = ctx.Rsp;
                SIZE_T n = 0;
                ReadProcessMemory(pi.hProcess, reinterpret_cast<LPCVOID>(ctx.Rsp), copy.bytes.data(), copy.bytes.size(), &n);
                copy.available = n;
                // Near the stack's end, keep the readable pages that follow the initial partial read.
                while (copy.available < copy.bytes.size()) {
                    SIZE_T m = 0;
                    const uint64_t address = ctx.Rsp + copy.available;
                    const size_t page = 4096 - (address & 4095);
                    const size_t bytes = std::min(page, copy.bytes.size() - copy.available);
                    if (!ReadProcessMemory(pi.hProcess, reinterpret_cast<LPCVOID>(address),
                                           copy.bytes.data() + copy.available, bytes, &m) || !m)
                        break;
                    copy.available += m;
                }
            }
            ResumeThread(t.handle);
            const int64_t s1 = qpc();
            cost_suspend += s1 - s0;
            if (!got) continue;
            ++t.samples;
            Sample s;
            s.t = s1;
            s.thread = uint32_t(ti);
            s.first = frames.size();
            frames.push_back(ctx.Rip);
            if (o.stack > 1) {
                STACKFRAME64 sf{};
                sf.AddrPC.Offset = ctx.Rip, sf.AddrPC.Mode = AddrModeFlat;
                sf.AddrStack.Offset = ctx.Rsp, sf.AddrStack.Mode = AddrModeFlat;
                sf.AddrFrame.Offset = ctx.Rbp, sf.AddrFrame.Mode = AddrModeFlat;
                t_stack = &copy;
                for (unsigned step = 0; step < o.stack && frames.size() - s.first < o.stack; ++step) {
                    const uint64_t prior_pc = sf.AddrPC.Offset, prior_sp = sf.AddrStack.Offset;
                    if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, pi.hProcess, t.handle, &sf, &ctx, read_memory,
                                     SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !sf.AddrPC.Offset)
                        break;
                    if (sf.AddrPC.Offset == prior_pc && sf.AddrStack.Offset == prior_sp) {
                        if (!step) continue;  // DbgHelp can return the sampled frame on the first call.
                        break;
                    }
                    frames.push_back(sf.AddrPC.Offset - 1);  // inside the call
                }
                t_stack = nullptr;
            }
            s.count = frames.size() - s.first;
            samples.push_back(s);
            cost_walk += qpc() - s1;
        }
        ++ticks;
        next += period;
        const int64_t after = qpc();
        if (next < after) next = after;
        const double wait = qpc_ms(next - after);
        if (wait >= 1.0) Sleep(DWORD(wait));
        while (qpc() < next) YieldProcessor();
    }
    timeEndPeriod(1);
    std::fprintf(stderr, "toad_sampler: %lld ticks; refresh %.3f ms each (%lld), suspended %.3f ms, walks %.3f ms in all\n",
                 static_cast<long long>(ticks), refreshes ? qpc_ms(cost_refresh) / double(refreshes) : 0.0,
                 static_cast<long long>(refreshes), qpc_ms(cost_suspend), qpc_ms(cost_walk));
    const int64_t sampling_end = qpc();
    for (Thread& t : threads) {
        if (!t.gone && t.started && !t.stopped) {
            t.time_at_stop = std::max(t.last_cycles, thread_time(t.handle));
            t.stopped = true;
        }
    }
    WaitForSingleObject(pi.hProcess, 30000);
    while (WaitForSingleObject(drained, 1000) == WAIT_TIMEOUT) {
        // A descendant may have inherited the output pipe and kept it open after the sampled child ended.
        stop_reader.store(true);
        CancelSynchronousIo(reader.native_handle());
    }
    reader.join();
    CloseHandle(drained);
    CloseHandle(out_read);
    CloseHandle(pi.hThread);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    close_output(log);
    if (!o.start.empty() && g_window_start.load() == 0)
        std::fprintf(stderr, "toad_sampler: the start marker wasn't reached\n");

    // ---- names ----
    // A fresh session over the module files at their bases: the live one can't read a process that has ended, and
    // falls back to exports.
    SymCleanup(pi.hProcess);
    HANDLE names_session = reinterpret_cast<HANDLE>(uintptr_t{0x70ad});
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    if (!SymInitializeW(names_session, nullptr, FALSE)) fail("SymInitialize (names)");
    for (const Module& m : modules)
        SymLoadModuleExW(names_session, nullptr, widen(m.path).c_str(), nullptr, m.base, DWORD(m.size), nullptr, 0);
    struct Named {
        std::string name, module;
        Category category = kOther;
    };
    std::unordered_map<uint64_t, Named> names;
    alignas(SYMBOL_INFO) static char symbuf[sizeof(SYMBOL_INFO) + 1024];
    auto module_of = [&](uint64_t a) -> const Module* {
        for (const Module& m : modules)
            if (a >= m.base && a < m.base + m.size) return &m;
        return nullptr;
    };
    auto name_of = [&](uint64_t a) -> const Named& {
        auto it = names.find(a);
        if (it != names.end()) return it->second;
        Named n;
        const Module* m = module_of(a);
        n.module = m ? m->name : "?";
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(symbuf);
        std::memset(symbuf, 0, sizeof symbuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 1023;
        DWORD64 disp = 0;
        if (SymFromAddr(names_session, a, &disp, sym)) n.name = sym->Name;
        else {
            char b[64];
            std::snprintf(b, sizeof b, "%s+0x%llx", n.module.c_str(),
                          static_cast<unsigned long long>(m ? a - m->base : a));
            n.name = b;
        }
        n.category = categorize(n.name, n.module, a >= main_base && a < main_base + main_size);
        return names.emplace(a, std::move(n)).first->second;
    };

    FILE* out = open_output(0);
    if (!out) out = stdout;
    const int64_t window_start = g_window_start.load();
    const int64_t stopped_at = g_window_stop.load();
    const int64_t window_stop = stopped_at ? stopped_at : sampling_end;
    const double window_ms = window_start && window_stop >= window_start ? qpc_ms(window_stop - window_start) : 0.0;
    std::fprintf(out, "toad_sampler: exit code %lu; window %.1f ms; %zu samples at %u Hz, stacks of %u\n", code,
                 window_ms, samples.size(), o.hz, o.stack);

    // ---- threads ----
    std::vector<size_t> order(threads.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    auto cpu_ms = [&](const Thread& t) {
        return t.started && t.stopped && t.time_at_stop > t.time_at_start
                   ? double(t.time_at_stop - t.time_at_start) / per_ms : 0.0;
    };
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const double left = cpu_ms(threads[a]), right = cpu_ms(threads[b]);
        if (left != right) return left > right;
        if (threads[a].tid != threads[b].tid) return threads[a].tid < threads[b].tid;
        return a < b;
    });
    std::fprintf(out, "\n== threads (CPU time in the window) ==\n");
    double total_cpu = 0;
    for (size_t i : order) {
        const Thread& t = threads[i];
        const double ms = cpu_ms(t);
        total_cpu += ms;
        if (ms < 1.0 && !t.samples) continue;
        std::fprintf(out, "%10.1f ms %5.1f%%  %6llu samples  tid %5lu  %s\n", ms, window_ms > 0 ? 100.0 * ms / window_ms : 0.0,
                     static_cast<unsigned long long>(t.samples), t.tid, t.name.empty() ? "(unnamed)" : t.name.c_str());
    }
    std::fprintf(out, "%10.1f ms total (%.2f cores busy)\n", total_cpu, window_ms > 0 ? total_cpu / window_ms : 0.0);

    // ---- categories, per thread and overall ----
    // Self: the category of the frame that ran. Caller: for library, driver and OS frames, the first frame up the
    // stack that is the program's own code (guest, NVN, renderer...): who asked for the time.
    struct Tally {
        uint64_t self[kCategoryCount]{}, caller[kCategoryCount]{};
        uint64_t total = 0;
    };
    std::vector<Tally> per_thread(threads.size());
    Tally all;
    std::unordered_map<std::string, uint64_t> self_fn, incl_fn;
    std::vector<std::unordered_map<std::string, uint64_t>> self_by_thread(threads.size()), incl_by_thread(threads.size());
    std::map<std::pair<std::string, std::string>, uint64_t> foreign_by_caller;  // (callee module fn, caller fn)
    FILE* raw = open_output(2);
    if (raw) {
        std::lock_guard lk(g_marks_lock);
        for (const auto& [t, line] : g_marks) std::fprintf(raw, "#mark\t%.3f\t%s\n", qpc_ms(t - launched), line.c_str());
    }
    for (const Sample& s : samples) {
        Tally& t = per_thread[s.thread];
        const Named& leaf = name_of(frames[s.first]);
        Category caller = leaf.category;
        std::string caller_fn;
        auto foreign = [](Category c) { return c == kLibc || c == kDriver || c == kOs || c == kWait || c == kOther; };
        if (foreign(caller)) {
            for (std::size_t f = 1; f < s.count; ++f) {
                const Named& up = name_of(frames[s.first + f]);
                if (!foreign(up.category)) {
                    caller = up.category, caller_fn = up.name;
                    break;
                }
            }
        }
        ++t.self[leaf.category], ++t.caller[caller], ++t.total;
        ++all.self[leaf.category], ++all.caller[caller], ++all.total;
        self_fn[leaf.module + "!" + leaf.name]++;
        self_by_thread[s.thread][leaf.module + "!" + leaf.name]++;
        if (leaf.category == kDriver || leaf.category == kOs || leaf.category == kLibc || leaf.category == kWait)
            foreign_by_caller[{leaf.module + "!" + leaf.name, caller_fn.empty() ? "?" : caller_fn}]++;
        std::unordered_set<std::string> seen;
        for (std::size_t f = 0; f < s.count; ++f) {
            const Named& n = name_of(frames[s.first + f]);
            const std::string key = n.module + "!" + n.name;
            if (seen.insert(key).second) incl_fn[key]++, incl_by_thread[s.thread][key]++;
        }
        if (raw) {
            std::fprintf(raw, "%.3f\t%lu:%s", qpc_ms(s.t - launched), static_cast<unsigned long>(threads[s.thread].tid),
                         threads[s.thread].name.c_str());
            for (std::size_t f = 0; f < s.count; ++f) std::fprintf(raw, "\t%s", name_of(frames[s.first + f]).name.c_str());
            std::fputc('\n', raw);
        }
    }
    close_output(raw);
    auto print_tally = [&](const char* title, const Tally& t) {
        if (!t.total) return;
        std::fprintf(out, "\n-- %s: %llu samples --\n%-32s %8s %8s\n", title, static_cast<unsigned long long>(t.total),
                     "category", "self", "by caller");
        for (int c = 0; c < kCategoryCount; ++c)
            if (t.self[c] || t.caller[c])
                std::fprintf(out, "%-32s %7.1f%% %7.1f%%\n", kCategoryNames[c], 100.0 * double(t.self[c]) / double(t.total),
                             100.0 * double(t.caller[c]) / double(t.total));
    };
    std::fprintf(out, "\n== categories ==");
    print_tally("all threads", all);
    for (size_t i : order)
        if (per_thread[i].total && per_thread[i].total * 50 >= all.total)  // threads with at least 2% of the samples
            print_tally((threads[i].name.empty() ? std::string("tid ") + std::to_string(threads[i].tid) : threads[i].name).c_str(),
                        per_thread[i]);

    auto top = [&](const char* title, const std::unordered_map<std::string, uint64_t>& m, uint64_t total, size_t n) {
        std::vector<std::pair<std::string, uint64_t>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::fprintf(out, "\n-- %s --\n", title);
        for (size_t i = 0; i < std::min(n, v.size()); ++i)
            std::fprintf(out, "%7.2f%% %7llu  %s\n", total ? 100.0 * double(v[i].second) / double(total) : 0.0,
                         static_cast<unsigned long long>(v[i].second), v[i].first.c_str());
    };
    std::fprintf(out, "\n== functions ==");
    top("self, all threads", self_fn, all.total, 60);
    top("inclusive, all threads", incl_fn, all.total, 60);
    for (size_t i : order)
        if (per_thread[i].total && per_thread[i].total * 20 >= all.total) {  // threads with at least 5% of the samples
            const std::string n = threads[i].name.empty() ? "tid " + std::to_string(threads[i].tid) : threads[i].name;
            top(("self, " + n).c_str(), self_by_thread[i], per_thread[i].total, 40);
            top(("inclusive, " + n).c_str(), incl_by_thread[i], per_thread[i].total, 40);
        }
    {
        std::vector<std::pair<std::pair<std::string, std::string>, uint64_t>> v(foreign_by_caller.begin(), foreign_by_caller.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::fprintf(out, "\n-- library, driver and OS time by the program's caller --\n");
        for (size_t i = 0; i < std::min<size_t>(40, v.size()); ++i)
            std::fprintf(out, "%7.2f%%  %s  <-  %s\n", 100.0 * double(v[i].second) / double(all.total ? all.total : 1),
                         v[i].first.first.c_str(), v[i].first.second.c_str());
    }
    if (out != stdout) close_output(out);
    SymCleanup(names_session);
    for (const Thread& thread : threads)
        if (thread.handle) CloseHandle(thread.handle);
    CloseHandle(pi.hProcess);
    if (output_failed) std::fprintf(stderr, "toad_sampler: one or more output files could not be completed\n");
    return code == 0 && output_failed ? 2 : static_cast<int>(code);
}
#endif
