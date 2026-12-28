#include "qilin/rt/long_frame.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#include "qilin/path.hpp"
#include "qilin/rt/options.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <intrin.h>
#endif
#else
#include <sys/resource.h>
#include <time.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#endif

namespace qilin::rt {

namespace {

constexpr size_t kKinds = size_t(WaitFor::count);
constexpr uint64_t kMs = 1'000'000;
constexpr uint64_t kLongWait = 8 * kMs;       // a wait of another thread worth a word
constexpr uint64_t kLookEvery = 100 * kMs;    // between two looks at what the program uses (2 us)
constexpr uint64_t kSystemEvery = 500 * kMs;  // and at all processors (80 us on Windows)
constexpr uint64_t kFirstPictures = 60;       // the start takes as long as it takes
constexpr uint32_t kMostLines = 60;           // in one log
constexpr uint64_t kQuiet = 1000 * kMs;       // between two lines

uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct Mine {
    std::array<uint64_t, kKinds> waited{};
    uint32_t depth = 0;
};
thread_local constinit Mine t_mine;

// What only some threads wait for, and not in every frame.
constexpr bool telling(WaitFor what) {
    return what == WaitFor::driver || what == WaitFor::pipeline || what == WaitFor::file || what == WaitFor::save;
}
struct Long {
    uint64_t from = 0, to = 0;
    WaitFor what{};
    std::thread::id by;
    char name[56]{};
};
struct Part {  // of one thread's time
    uint64_t from = 0, to = 0, work = 0;
    std::array<uint64_t, kKinds> waited{};
};
struct Kept {
    std::mutex lock;
    std::array<Long, 32> waits;
    std::array<Part, 32> frames;  // the game's thread's last
    size_t next_wait = 0, next_frame = 0;
    std::thread::id game;
};
Kept& kept() {
    static Kept* k = new Kept;  // (never destroyed: threads still wait as the program ends)
    return *k;
}

// Since the last call by the same owner.
struct Meter {
    uint64_t at = 0, work = 0;
    std::array<uint64_t, kKinds> waited{};
    Part lap(uint64_t now) {
        const uint64_t work_now = detail::thread_work_ns();
        Part p;
        p.from = at, p.to = now, p.work = work_now > work ? work_now - work : 0;
        for (size_t k = 0; k < kKinds; ++k) p.waited[k] = t_mine.waited[k] - waited[k];
        at = now, work = work_now, waited = t_mine.waited;
        return p;
    }
};

uint64_t limit_ns() {
    static const uint64_t ns = uint64_t(env_integer<uint32_t>("TOAD_LONG_FRAMES").value_or(50)) * kMs;
    return ns;
}

const char* words(WaitFor what) {
    switch (what) {
    case WaitFor::gpu: return "the graphics card";
    case WaitFor::pictures: return "earlier pictures to be shown";
    case WaitFor::pace: return "the picture's time";
    case WaitFor::work: return "the game";
    case WaitFor::thread: return "the game's other threads";
    case WaitFor::window: return "the display";
    case WaitFor::driver: return "the graphics driver";
    case WaitFor::pipeline: return "pipelines being built";
    case WaitFor::file: return "the game's files";
    case WaitFor::save: return "the save being written";
    case WaitFor::count: break;
    }
    return "?";
}

template <class... A>
void add(std::string& to, const char* format, A... a) {
    char text[200];
    std::snprintf(text, sizeof text, format, a...);
    to += text;
}

double ms(uint64_t ns) { return double(ns) / 1e6; }

// "worked 12 ms; waited 63 ms for the game's files; 20 ms stopped otherwise (...)"
void tell(std::string& line, const char* who, const Part& p) {
    const uint64_t all = p.to - p.from;
    add(line, " %s: %.0f ms, worked %.0f", who, ms(all), ms(p.work));
    uint64_t known = p.work;
    std::array<size_t, kKinds> order;
    for (size_t k = 0; k < kKinds; ++k) order[k] = k;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return p.waited[a] > p.waited[b]; });
    for (size_t k : order) {
        known += p.waited[k];
        if (p.waited[k] >= kMs) add(line, ", waited %.0f for %s", ms(p.waited[k]), words(WaitFor(k)));
    }
    // (Work done within a wait, a driver's say, counts twice: then this comes out too small, never too large.)
    if (all > known + 2 * kMs) add(line, ", %.0f stopped otherwise (no processor free, a lock, or memory from the disk)", ms(all - known));
    line += '.';
}

template <class Use>
struct Looks {  // the last two
    Use older, newer;
    // The newest from before `from`: the late picture's time may have begun just before the last look.
    Use before(uint64_t from) const { return newer.at_ns <= from ? newer : older; }
    void add(const Use& now) { older = newer, newer = now; }
};

// The looks in between are taken by a thread that draws nothing: Linux makes up what /proc says as it is read, which
// takes the longer the more processors and interrupts there are.
struct Looker {
    std::mutex lock;
    std::condition_variable asked;
    bool program_due = false, processors_due = false;
    Looks<detail::ProgramUse> program;
    Looks<detail::ProcessorUse> processors;

    // Under `lock`. A look begun before the newest known is no news.
    template <class Use>
    static void add(Looks<Use>& to, const Use& now) {
        if (now.at_ns > to.newer.at_ns) to.add(now);
    }
    void run() {
        std::unique_lock hold(lock);
        for (;;) {
            asked.wait(hold, [this] { return program_due || processors_due; });
            const bool of_program = std::exchange(program_due, false), of_processors = std::exchange(processors_due, false);
            hold.unlock();
            detail::ProgramUse a;
            detail::ProcessorUse b;
            if (of_program) a = detail::program_use();
            if (of_processors) b = detail::processor_use();
            hold.lock();
            if (of_program) add(program, a);
            if (of_processors) add(processors, b);
        }
    }
};
Looker& looker() {
    static Looker* const l = [] {
        auto* made = new Looker;  // (never destroyed: its thread waits until the program ends)
        try {
            std::thread([made] { made->run(); }).detach();
        } catch (const std::system_error&) {
            // (Without it a line only says less.)
        }
        return made;
    }();
    return *l;
}

struct Watch {  // the picture thread's
    Meter meter;
    uint64_t pictures = 0, long_ones = 0, untold = 0, told_at = 0, worst = 0;
    uint32_t lines = 0;
    bool known = false;
    uint64_t program_asked = 0, processors_asked = 0;
} g_watch;

}  // namespace

Waiting::Waiting(WaitFor what, const char* name) : name_(name), what_(what) {
    if (!limit_ns()) what_ = WaitFor::count;
    if (what_ != WaitFor::count && t_mine.depth++ == 0) since_ = now_ns();
}

Waiting::~Waiting() {
    if (what_ == WaitFor::count) return;
    --t_mine.depth;
    if (!since_) return;
    const uint64_t now = now_ns(), took = now - since_;
    t_mine.waited[size_t(what_)] += took;
    if (took < kLongWait || !telling(what_)) return;
    char name[sizeof Long::name]{};
    std::snprintf(name, sizeof name, "%s", name_ ? name_ : "");
    if (file_ && !file_->empty()) try {
        const std::string file = qilin::utf8_path(file_->filename());
        std::snprintf(name, sizeof name, name_ ? "%s %s" : "%s", name_ ? name_ : file.c_str(), file.c_str());
    } catch (const std::bad_alloc&) {}  // (a wait is often long just because memory is short: a destructor that throws ends the game)
    Kept& k = kept();
    const std::lock_guard hold(k.lock);
    Long& w = k.waits[k.next_wait++ % k.waits.size()];
    w.from = since_, w.to = now, w.what = what_, w.by = std::this_thread::get_id();
    std::memcpy(w.name, name, sizeof w.name);
}

void game_frame_ends() {
    thread_local constinit Meter meter;
    if (!limit_ns()) return;
    const bool first = !meter.at;
    const Part p = meter.lap(now_ns());
    if (first) return;
    Kept& k = kept();
    const std::lock_guard hold(k.lock);
    k.frames[k.next_frame++ % k.frames.size()] = p;
    k.game = std::this_thread::get_id();
}

std::string look_at_frames(uint64_t pictures, bool held) {
    if (!limit_ns()) return {};
    Watch& w = g_watch;
    const uint64_t now = now_ns();
    if (held || !w.known) {
        w.known = !held, w.pictures = pictures;
        w.meter.lap(now);
        return {};
    }
    if (pictures == w.pictures) return {};
    w.pictures = pictures;
    const Part own = w.meter.lap(now);
    const uint64_t took = own.to - own.from;
    const bool late = took > limit_ns() && pictures > kFirstPictures;
    const bool program_due = now - w.program_asked >= kLookEvery, processors_due = now - w.processors_asked >= kSystemEvery;
    if (!late) {
        if (program_due || processors_due) {
            Looker& l = looker();
            {
                const std::lock_guard hold(l.lock);
                l.program_due |= program_due, l.processors_due |= processors_due;
            }
            l.asked.notify_one();
            if (program_due) w.program_asked = now;
            if (processors_due) w.processors_asked = now;
        }
        return {};
    }
    ++w.long_ones;
    w.worst = std::max(w.worst, took);
    if (w.lines >= kMostLines || (w.told_at && now - w.told_at < kQuiet)) {
        ++w.untold;
        return {};
    }
    ++w.lines, w.told_at = now;
    // (Late already: looked at here and now.)
    const detail::ProgramUse program_now = detail::program_use();
    const detail::ProcessorUse processors_now = detail::processor_use();
    w.program_asked = w.processors_asked = now;
    detail::ProgramUse program;
    detail::ProcessorUse processors;
    {
        Looker& l = looker();
        const std::lock_guard hold(l.lock);
        program = l.program.before(own.from), processors = l.processors.before(own.from);
        Looker::add(l.program, program_now), Looker::add(l.processors, processors_now);
    }

    std::string line;
    add(line, "long frame: picture %llu came %.0f ms after the one before.", static_cast<unsigned long long>(pictures), ms(took));
    std::string meanwhile;
    {
        Kept& k = kept();
        const std::lock_guard hold(k.lock);
        // The game's frame that takes up the most of this time.
        const Part* most = nullptr;
        uint64_t shared = 0;
        for (const Part& p : k.frames)
            if (const uint64_t from = std::max(p.from, own.from), to = std::min(p.to, own.to); to > from && to - from > shared)
                most = &p, shared = to - from;
        if (most) tell(line, "The game's thread", *most);
        for (const Long& l : k.waits) {
            if (l.to <= own.from || l.from >= own.to) continue;
            if (meanwhile.size() > 300) break;
            const char* who = l.by == k.game ? "the game's thread" : l.by == std::this_thread::get_id() ? "the picture thread" : "another thread";
            add(meanwhile, "%s %s %.0f ms for %s%s%s", meanwhile.empty() ? "" : ",", who, ms(l.to - l.from), words(l.what),
                l.name[0] ? " " : "", l.name);
        }
    }
    tell(line, "The picture thread", own);
    if (!meanwhile.empty()) line += " Single waits:" + meanwhile + ".";
    if (const auto& use = program_now; program.at_ns) {
        add(line, " This program in %.0f ms: %llu page faults", ms(use.at_ns - program.at_ns),
            static_cast<unsigned long long>(use.faults - program.faults));
        if (use.disk_faults > program.disk_faults)
            add(line, " (%llu from the disk)", static_cast<unsigned long long>(use.disk_faults - program.disk_faults));
        add(line, ", %.1f MB read.", double(use.read_bytes - program.read_bytes) / 1e6);
    }
    if (const auto& use = processors_now; processors.at_ns && use.total > processors.total) {
        const uint64_t span = use.at_ns - processors.at_ns;
        add(line, " The computer's processors in %.0f ms: %.0f %% busy, %.0f %% with this program.", ms(span),
            100.0 * double(use.busy - processors.busy) / double(use.total - processors.total),
            100.0 * double(use.own_ns - processors.own_ns) / (double(span) * detail::processors()));
    }
    if (w.untold) add(line, " (%llu more since the last line.)", static_cast<unsigned long long>(std::exchange(w.untold, 0)));
    if (w.lines == kMostLines) line += " No more of these lines in this log.";
    return line;
}

std::string long_frames_summary() {
    const Watch& w = g_watch;
    if (!w.long_ones) return {};
    std::string line;
    add(line, "long frames: %llu of %llu pictures came more than %.0f ms after the one before, the worst %.0f ms",
        static_cast<unsigned long long>(w.long_ones), static_cast<unsigned long long>(w.pictures), ms(limit_ns()), ms(w.worst));
    return line;
}

namespace detail {

unsigned processors() {
    static const unsigned n = std::max(std::thread::hardware_concurrency(), 1u);
    return n;
}

#if defined(_WIN32)

namespace {
uint64_t in_ns(const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime) * 100; }
}  // namespace

uint64_t thread_work_ns() {
#if defined(__x86_64__) || defined(_M_X64)
    // (GetThreadTimes moves on in steps of 16 ms.) The cycles are the processor's time stamp's, whose rate is measured.
    struct Start {
        uint64_t stamp = __rdtsc(), ns = now_ns();
    };
    static const Start start;
    const uint64_t ns = now_ns() - start.ns;
    ULONG64 cycles = 0;
    if (ns < 1000 || !QueryThreadCycleTime(GetCurrentThread(), &cycles)) return 0;
    static double rate = 0;  // nanoseconds a cycle, once it is known well enough
    static std::once_flag measured;
    if (ns > 1000 * kMs) std::call_once(measured, [&] { rate = double(ns) / double(__rdtsc() - start.stamp); });
    else return uint64_t(double(cycles) * double(ns) / double(__rdtsc() - start.stamp));
    return uint64_t(double(cycles) * rate);
#else
    FILETIME made, ended, kernel, user;
    return GetThreadTimes(GetCurrentThread(), &made, &ended, &kernel, &user) ? in_ns(kernel) + in_ns(user) : 0;
#endif
}

ProcessorUse processor_use() {
    ProcessorUse u;
    u.at_ns = now_ns();
    FILETIME idle, kernel, user, made, ended;
    if (GetSystemTimes(&idle, &kernel, &user)) {  // (the kernel's holds the idle time too)
        u.total = in_ns(kernel) + in_ns(user);
        u.busy = u.total - in_ns(idle);
    }
    if (GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user)) u.own_ns = in_ns(kernel) + in_ns(user);
    return u;
}

ProgramUse program_use() {
    ProgramUse u;
    u.at_ns = now_ns();
    PROCESS_MEMORY_COUNTERS m{};
    m.cb = sizeof m;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m)) u.faults = m.PageFaultCount;
    IO_COUNTERS io{};
    if (GetProcessIoCounters(GetCurrentProcess(), &io)) u.read_bytes = io.ReadTransferCount;
    return u;
}

#else

uint64_t thread_work_ns() {
    timespec t{};
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0 ? uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_nsec) : 0;
}

ProcessorUse processor_use() {
    ProcessorUse u;
    u.at_ns = now_ns();
    rusage own{};
    if (getrusage(RUSAGE_SELF, &own) == 0) {
        const auto ns = [](const timeval& t) { return uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_usec) * 1000; };
        u.own_ns = ns(own.ru_utime) + ns(own.ru_stime);
    }
#if defined(__APPLE__)
    host_cpu_load_info_data_t load{};
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    static const mach_port_t host = mach_host_self();
    if (host_statistics(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &n) == KERN_SUCCESS) {
        for (const natural_t ticks : load.cpu_ticks) u.total += ticks;
        u.busy = u.total - load.cpu_ticks[CPU_STATE_IDLE];
    }
#else
    // (Android keeps /proc/stat from programs: not known there.)
    if (std::FILE* f = std::fopen("/proc/stat", "re")) {
        unsigned long long t[8]{};
        if (std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", t, t + 1, t + 2, t + 3, t + 4, t + 5, t + 6, t + 7) == 8) {
            for (const auto ticks : t) u.total += ticks;
            u.busy = u.total - t[3] - t[4];  // (idle, and idle with the disk at work)
        }
        std::fclose(f);
    }
#endif
    return u;
}

ProgramUse program_use() {
    ProgramUse u;
    u.at_ns = now_ns();
    rusage own{};
    if (getrusage(RUSAGE_SELF, &own) == 0) {
        u.disk_faults = uint64_t(own.ru_majflt);
        u.faults = uint64_t(own.ru_minflt) + u.disk_faults;
    }
#if !defined(__APPLE__)
    if (std::FILE* f = std::fopen("/proc/self/io", "re")) {
        unsigned long long read = 0;
        if (std::fscanf(f, "rchar: %llu", &read) == 1) u.read_bytes = read;
        std::fclose(f);
    }
#endif
    return u;
}

#endif

}  // namespace detail

}  // namespace qilin::rt
