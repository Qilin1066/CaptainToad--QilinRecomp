// Module loader and dynamic linker (what rtld does on Horizon), the log, the HLE registry, and the dispatch of
// indirect calls.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdarg>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <nx/runtime.h>
#include <qilin/host/crash_report.hpp>
#include <qilin/host/writes_under_way.hpp>
#include <qilin/path.hpp>
#include <qilin/rt/big_read.hpp>
#include <qilin/rt/file.hpp>
#include <qilin/rt/report.hpp>

#include "before_end.hpp"
#include "kernel.h"
#include "hle_thunks.hpp"
#include "last_stop.hpp"
#include "left_out.hpp"
#include "function_symbols.hpp"
#include "module_tables.hpp"
#include "qilin/rt/options.hpp"
#include "nso_image.hpp"
#include "platform.hpp"
#if TOAD_GPU
#include "../gpu/src/sha256.hpp"
#endif

namespace nx {

bool g_trace = false;
std::atomic<uint64_t> g_frame{0};

namespace {

std::mutex g_log_lock;
FILE* g_log_file = nullptr;
std::string g_log_path;
#if !defined(_WIN32)
std::atomic<const char*> g_fault_log_path{nullptr};
static_assert(std::atomic<const char*>::is_always_lock_free);
#endif
// A long session's log stays bounded: past this size the file moves to <log>.1 (the one there before goes) and a
// new one starts, so the newest lines, a crash's, are always kept.
constexpr uint64_t kLogRotateBytes = 32ull << 20;
std::string g_log_open;  // the open file's path
uint64_t g_log_bytes = 0;

// Rotate in one replacement. A failed rotation leaves the existing reports available.
FILE* open_log(const std::string& name, const std::string& previous) {
    const auto path = qilin::native_path(name);
    std::error_code ec;
    const auto existing = std::filesystem::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory) ec.clear();
    if (!ec && std::filesystem::exists(existing)) {
        const auto backup = qilin::native_path(previous);
        const auto backup_status = std::filesystem::symlink_status(backup, ec);
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
        const auto replaceable = [](std::filesystem::file_status status) {
            return std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status);
        };
        if (!ec && (!replaceable(existing) || (std::filesystem::exists(backup_status) && !replaceable(backup_status))))
            ec = std::make_error_code(std::errc::invalid_argument);
        if (!ec) qilin::rt::rename_file(path, backup, ec);
    }
    if (ec) {
        plat::log_line(("log: can't rotate " + name + " to " + previous + ": " + ec.message()).c_str());
        return nullptr;
    }
#if defined(_WIN32)
    FILE* file = qilin::rt::open_file(path, "wx");
#else
    // The emergency fault writer also appends directly to this file.
    FILE* file = nullptr;
    if (const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0666); fd >= 0) {
        file = fdopen(fd, "a");
        if (!file) {
            const int error = errno;
            close(fd);
            errno = error;
        }
    }
#endif
    if (!file)
        plat::log_line(("log: can't open " + name + ": " + std::strerror(errno)).c_str());
    return file;
}

bool note_log_write(int count, bool flush = true) {
    if (count >= 0 && (!flush || std::fflush(g_log_file) == 0)) {
        g_log_bytes += static_cast<uint64_t>(count);
        return true;
    }
    const int error = errno;
    std::fclose(std::exchange(g_log_file, nullptr));
    plat::log_line(("log: can't write " + g_log_open + ": " + std::strerror(error ? error : EIO) +
                    ". The rest of this run's log goes to the console.").c_str());
    return false;
}

struct ModuleRecord {
    LoadedModule loaded;
    detail::FunctionSymbols symbols;
};
std::vector<ModuleRecord> g_modules;
std::unordered_map<std::string_view, uint64_t> g_exports;  // (the names are the modules' own: they stay)
detail::HleThunks g_thunks;

detail::NameMap<HleFn>& registry() {
    static detail::NameMap<HleFn> r;
    return r;
}

thread_local const char* t_hle_name = nullptr;

// Indirect calls (every blr of the game) look the target up in the modules' text ranges: a small flat array.
struct FastModule {
    uint64_t base, text_size;
    const Fn* table;
};
FastModule g_fast[4];
size_t g_fast_count = 0;
// The game's own module's, once sealed: where each function is, by its place in the text / 16 (all but a handful begin
// at a multiple of it), as a distance from `anchor`. An eighth of the table's size: a frame's calls go to thousands of
// functions all over it, and most looks into the larger one missed the caches.
struct PackedModule {
    uint64_t base = 0, places = 0;
    uintptr_t anchor = 0;
    std::vector<int32_t> to;  // 0: not here (the table knows)
};
PackedModule g_packed;
const int32_t* g_packed_to = nullptr;
bool g_sealed = false;
std::vector<std::pair<uint64_t, Fn>> g_odd;  // the handful of its functions that aren't in there, by offset

}  // namespace

// ---- logging ------------------------------------------------------------------------------------------------------

namespace {
std::string g_last_stop;  // written once, before the first line of this session
void read_last_stop(const std::string& path) try {
    constexpr long kEnd = 64 * 1024;  // (a report's registers and backtrace are a few KB)
    const auto file = qilin::native_path(path);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return;
    const std::unique_ptr<FILE, int (*)(FILE*)> log(qilin::rt::open_file(file, "rb"), std::fclose);
    if (!log) return;
    if (std::fseek(log.get(), -kEnd, SEEK_END) != 0 && std::fseek(log.get(), 0, SEEK_SET) != 0) return;
    std::string text(size_t(kEnd), '\0');
    text.resize(std::fread(text.data(), 1, text.size(), log.get()));
    g_last_stop = stop_said_in(text);
} catch (const std::bad_alloc&) {
}
}  // namespace

std::string last_stop() { return g_last_stop; }

void set_log_file(const std::string& path) {
    read_last_stop(path);
    std::lock_guard lk(g_log_lock);
    g_log_path = path;
#if !defined(_WIN32)
    static const std::string fault_log(path);  // process lifetime, independent of log rotation
    g_fault_log_path.store(fault_log.c_str(), std::memory_order_release);
#endif
}

#if !defined(_WIN32)
const char* fault_log_path() { return g_fault_log_path.load(std::memory_order_acquire); }
#endif

// The lines go out from a thread of their own: the console's write (a Windows console window, a terminal being
// scrolled, a pipe nobody reads quickly takes tens of ms, more while its window is dragged) and the file's write and
// flush were made by the logging thread under g_log_lock, so a line from the renderer, the audio pump or the game held
// that thread up and every other thread logging waited behind it. A line is queued, in order; the writer takes the
// lines waiting and writes them under g_log_lock. flush_log writes those still waiting, in their place, before it
// returns: fatal, a fault and every way out call it, so the last lines before a stop are always written.
namespace {
struct LogQueue {
    std::mutex lock;
    std::condition_variable wake;  // the writer: lines waiting
    std::condition_variable room;  // loggers: room again
    std::vector<std::string> lines;
    bool started = false, no_writer = false;
};
// Never destroyed: the writer and logging threads still run when the program ends.
LogQueue& log_queue() {
    static LogQueue* q = new LogQueue;
    return *q;
}
// A flood waits for room rather than growing without end (or dropping lines).
constexpr size_t kLogQueueLines = 8192;
thread_local bool t_log_writing = false;  // this thread is writing lines (g_log_lock held)

// One line, console and file (g_log_lock held).
void write_line(const std::string& line, bool last = true) {
    if (!g_log_file && !g_log_path.empty()) {
        // The previous session's log is kept next to it: a problem report survives starting the game again.
        g_log_file = open_log(g_log_path, g_log_path + ".prev");
        g_log_open = std::move(g_log_path);
        g_log_path.clear();
        g_log_bytes = 0;
    }
    plat::log_line(line.c_str());
    // (Flushed with the last line of a batch: write_waiting.)
    if (g_log_file && note_log_write(std::fprintf(g_log_file, "%s\n", line.c_str()), last) &&
        g_log_bytes >= kLogRotateBytes) {
        std::fclose(g_log_file);
        const std::string older = g_log_open + ".1";
        g_log_file = open_log(g_log_open, older);
        g_log_bytes = 0;
        if (g_log_file) note_log_write(std::fprintf(g_log_file, "(the log goes on from %s)\n", older.c_str()));
    }
}

// Writes the lines waiting, in order. `crashing`: from a fault handler, which must not wait for a lock (the thread
// that faulted may hold one): nothing is written if the writer or a logger holds it.
void write_waiting(bool crashing) {
    if (t_log_writing) return;  // a fault while this thread was writing: its lock is already held
    LogQueue& q = log_queue();
    std::unique_lock file(g_log_lock, std::defer_lock);
    if (crashing ? !file.try_lock() : (file.lock(), false)) return;
    std::vector<std::string> batch;
    {
        std::unique_lock queue(q.lock, std::defer_lock);
        if (crashing ? !queue.try_lock() : (queue.lock(), false)) return;
        batch.swap(q.lines);
    }
    q.room.notify_all();
    t_log_writing = true;
    for (size_t k = 0; k < batch.size(); ++k) write_line(batch[k], k + 1 == batch.size());
    t_log_writing = false;
}

void log_writer() {
    plat::set_thread_name("log");
    LogQueue& q = log_queue();
    for (;;) {
        {
            std::unique_lock queue(q.lock);
            q.wake.wait(queue, [&] { return !q.lines.empty(); });
        }
        write_waiting(false);
    }
}
}  // namespace

void log(const char* fmt, ...) {
    char brief[1024];
    va_list ap, again;
    va_start(ap, fmt);
    va_copy(again, ap);
    const int length = std::vsnprintf(brief, sizeof brief, fmt, ap);
    va_end(ap);
    std::string line;
    if (length >= int(sizeof brief)) {  // (whole, however long)
        line.resize(size_t(length));
        std::vsnprintf(line.data(), line.size() + 1, fmt, again);
    } else {
        line = length < 0 ? fmt : brief;
    }
    va_end(again);
    LogQueue& q = log_queue();
    bool direct = false;
    {
        std::unique_lock queue(q.lock);
        if (!q.started) {
            q.started = true;
            try {
                std::thread(log_writer).detach();
                std::atexit([] { flush_log(); });  // (a way out through exit(): what is waiting still written)
            } catch (...) {
                q.no_writer = true;  // (no thread to be had: each line written by the thread logging it)
            }
        }
        direct = q.no_writer || t_log_writing;
        if (!direct) q.room.wait(queue, [&] { return q.lines.size() < kLogQueueLines; });
        q.lines.push_back(std::move(line));
    }
    if (direct) write_waiting(false);
    else q.wake.notify_one();
}

void flush_log() {
    write_waiting(false);
    std::lock_guard lk(g_log_lock);
    if (g_log_file) std::fflush(g_log_file);
}

// A fault handler's: the lines waiting, without waiting for a lock (before the fault's own report).
void flush_log_for_fault() { write_waiting(true); }

void fatal(const char* fmt, ...) {
    // One report: the first thread to stop holds this until the process ends. Let go, a second thread stopping at
    // the same moment wrote its FATAL and build lines after the first's, and the log no longer said which stop was
    // the cause. The same thread coming back (a stop on the way out) goes on.
    static std::recursive_mutex reporting;
    reporting.lock();
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    if (const char* line = qilin::rt::build()) log("  build: %s", line);  // (a report sent on its own says which)
    if (const auto used = plat::memory_used(); used.resident)
        log("  memory: %llu MB in use, %llu at most", static_cast<unsigned long long>(used.resident >> 20),
            static_cast<unsigned long long>(used.most >> 20));
    flush_log();
    before_end();
    qilin::host::settle_writes();  // (a save or the settings another thread is writing: two seconds at most)
    // (Windows: a player who started the game by a double click sees no messages: the window simply vanished.)
    qilin::host::show_stop_reason("Captain Toad: Treasure Tracker", (std::string(buf) + out_of_memory_advice()).c_str());
    plat::exit_process(1);
}

// ---- HLE registry -------------------------------------------------------------------------------------------------

HleRegistrar::HleRegistrar(const char* name, HleFn fn) { registry()[name] = fn; }

HleFn hle_lookup(const char* name) {
    if (!name) return nullptr;
    auto it = registry().find(name);
    return it == registry().end() ? nullptr : it->second;
}

static void missing_stub(CPU& c) {
    log("missing import called: %s (lr %s) -> 0", t_hle_name, describe(c.x[30]).c_str());
    stub_hit("import", t_hle_name ? t_hle_name : "?");
    c.x[0] = 0;
}

// ---- stub report ----------------------------------------------------------------------------------------------------

namespace {
using StubKey = std::pair<std::string, std::string>;
using StubKeyView = std::pair<std::string_view, std::string_view>;
struct CompareStubKeys {
    using is_transparent = void;
    bool operator()(StubKeyView left, StubKeyView right) const { return left < right; }
};

struct StubCounts {
    std::mutex lock;
    std::map<StubKey, uint64_t, CompareStubKeys> counts;
    std::atomic<bool> reported{false};
};
StubCounts& stub_counts() {
    static StubCounts* s = new StubCounts;  // never destroyed: hit from threads still running at the end
    return *s;
}
}  // namespace

bool stub_report_enabled() {
    static const bool on = qilin::rt::env_switch("TOAD_STUB_REPORT");
    return on;
}

void stub_hit(const char* kind, std::string_view name) {
    if (!stub_report_enabled()) return;
    StubCounts& s = stub_counts();
    std::lock_guard lk(s.lock);
    const StubKeyView key{kind, name};
    const auto found = s.counts.lower_bound(key);
    if (found != s.counts.end() && StubKeyView(found->first) == key) {
        ++found->second;
    } else {
        s.counts.emplace_hint(found, StubKey(key), 1);
    }
}

void stub_report() {
    if (!stub_report_enabled()) return;
    StubCounts& s = stub_counts();
    if (s.reported.exchange(true)) return;
    std::vector<std::pair<uint64_t, const StubKey*>> rows;
    {
        std::lock_guard lk(s.lock);
        rows.reserve(s.counts.size());
        for (const auto& [key, n] : s.counts) rows.emplace_back(n, &key);
    }
    // Keys stay alive and immutable while other threads record more calls.
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    log("stub report: %zu names reached a stub", rows.size());
    for (const auto& [n, key] : rows)
        log("stub %-8s %10llu %s", key->first.c_str(), static_cast<unsigned long long>(n), key->second.c_str());
    flush_log();
}

uint64_t hle_address_or(const char* name, HleFn fallback) {
    if (!name) return 0;
    if (const uint64_t address = g_thunks.address(name, hle_lookup, fallback)) return address;
    fatal("out of HLE thunks");
}

uint64_t hle_address(const char* name) { return hle_address_or(name, missing_stub); }

const char* hle_current_name() { return t_hle_name; }

// ---- describing addresses -----------------------------------------------------------------------------------------

static const ModuleRecord* module_record_at(uint64_t addr) {
    for (const auto& record : g_modules)
        if (addr - record.loaded.base < record.loaded.size) return &record;
    return nullptr;
}

const LoadedModule* module_at(uint64_t addr) {
    const auto* record = module_record_at(addr);
    return record ? &record->loaded : nullptr;
}

std::string describe(uint64_t addr) {
    char buf[512];
    if (addr - kThunkBase < kThunkSize) {
        const auto* thunk = g_thunks.find(addr);
        std::snprintf(buf, sizeof buf, "hle:%s", thunk ? thunk->name : "?");
        return buf;
    }
    const auto* record = module_record_at(addr);
    if (!record) {
        std::snprintf(buf, sizeof buf, "%llx", (unsigned long long)addr);
        return buf;
    }
    const auto& m = record->loaded;
    const uint64_t off = addr - m.base;
    const Symbol* best = record->symbols.preceding(off);
    if (best && off - best->value < 0x10000)
        std::snprintf(buf, sizeof buf, "%s+%llx (%s+%llx)", m.info->name, (unsigned long long)off, best->name,
                      (unsigned long long)(off - best->value));
    else
        std::snprintf(buf, sizeof buf, "%s+%llx", m.info->name, (unsigned long long)off);
    return buf;
}

static bool readable_region(uint64_t address, uint64_t bytes) {
    const auto region = vm_query(address);
    if (!(region.perm & 1) || address < region.addr) return false;
    const uint64_t offset = address - region.addr;
    return offset <= region.size && bytes <= region.size - offset;
}

// The guest's frame-pointer chain: every function of the game keeps x29 as a frame pointer.
void backtrace(CPU& c) {
    log("  lr  %s", describe(c.x[30]).c_str());
    uint64_t fp = c.x[29];
    for (int k = 0; k < 24 && fp && (fp & 7) == 0; ++k) {
        if (fp > UINT64_MAX - 15 || !readable_region(fp, 16)) break;
        const uint64_t lr = ld<uint64_t>(fp + 8);
        if (!lr) break;
        log("  #%-2d %s", k, describe(lr).c_str());
        const uint64_t next = ld<uint64_t>(fp);
        if (next <= fp) break;
        fp = next;
    }
}

static void dump_registers(const CPU& c) {
    for (int k = 0; k < 32; k += 4)
        log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k], (unsigned long long)c.x[k + 1],
            (unsigned long long)c.x[k + 2], (unsigned long long)c.x[k + 3]);
}

// ---- dispatch -----------------------------------------------------------------------------------------------------

namespace {

// TOAD_CALL_TRACE=<part>,<part>...: each indirect call (virtual calls, callbacks) into a function whose symbol has
// one of the parts in its name is logged with the frame, x0 to x2 and s0 to s2: "call @<frame> <symbol> ...", and its
// return with x0, s0 and, when x0 points to readable memory, the three floats there (a getTrans gives the position):
// "ret @<frame> <symbol> ...". From
// frame TOAD_CALL_TRACE_FROM (default 0), at most TOAD_CALL_TRACE_MAX lines (default 4000). A debugging aid for
// what the game's objects do frame by frame (which state a nerve or an action is in, say).
struct CallTrace {
    bool on = false;
    std::vector<std::string> parts;
    uint64_t from = 0;
    std::atomic<int64_t> left{0};
    std::mutex lock;
    std::unordered_map<uint64_t, const char*> names;  // by target: the symbol, or null if it doesn't match
};
CallTrace& call_trace() {
    static CallTrace t;
    return t;
}
const bool g_call_trace = [] {
    const char* v = std::getenv("TOAD_CALL_TRACE");
    if (!v || !*v) return false;
    CallTrace& t = call_trace();
    for (const char* p = v; *p;) {
        const char* end = std::strchr(p, ',');
        const size_t n = end ? size_t(end - p) : std::strlen(p);
        const auto part = qilin::rt::trim_number(std::string_view(p, n));
        if (!part.empty()) t.parts.emplace_back(part);
        p += n + (end ? 1 : 0);
    }
    t.from = qilin::rt::env_integer<uint64_t>("TOAD_CALL_TRACE_FROM").value_or(0);
    t.left = qilin::rt::env_integer<int64_t>("TOAD_CALL_TRACE_MAX").value_or(4000);
    t.on = !t.parts.empty();
    return t.on;
}();

// The symbol of a call that is traced (and logged here), or null.
const char* trace_call(const CPU& c, uint64_t target, const ModuleRecord& m) {
    CallTrace& t = call_trace();
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (frame < t.from || t.left.load(std::memory_order_relaxed) <= 0) return nullptr;
    const char* name = nullptr;
    {
        std::lock_guard lk(t.lock);
        auto it = t.names.find(target);
        if (it == t.names.end()) {
            const uint64_t offset = target - m.loaded.base;
            const Symbol* symbol = m.symbols.preceding(offset);
            if (symbol && symbol->value == offset) {
                const std::string_view sym = symbol->name;
                if (std::ranges::any_of(t.parts, [&](const std::string& part) { return sym.contains(part); }))
                    name = symbol->name;
            }
            it = t.names.emplace(target, name).first;
        }
        name = it->second;
    }
    if (!name || t.left.fetch_sub(1, std::memory_order_relaxed) <= 0) return nullptr;
    log("call @%llu %s x0 %llx x1 %llx x2 %llx s0 %g s1 %g s2 %g", static_cast<unsigned long long>(frame), name,
        static_cast<unsigned long long>(c.x[0]), static_cast<unsigned long long>(c.x[1]),
        static_cast<unsigned long long>(c.x[2]), double(c.v[0].f32[0]), double(c.v[1].f32[0]),
        double(c.v[2].f32[0]));
    return name;
}

void trace_return(const CPU& c, const char* name) {
    const uint64_t x0 = c.x[0];
    float at[3] = {};
    const bool readable = (x0 & 3) == 0 && x0 >= 0x1000 && x0 <= UINT64_MAX - 11 && readable_region(x0, 12);
    if (readable)
        for (int k = 0; k < 3; k++) at[k] = ld<float>(x0 + 4 * uint64_t(k));
    log("ret @%llu %s x0 %llx s0 %g%s %g %g %g", static_cast<unsigned long long>(g_frame.load(std::memory_order_relaxed)),
        name, static_cast<unsigned long long>(x0), double(c.v[0].f32[0]), readable ? " at" : " -",
        double(at[0]), double(at[1]), double(at[2]));
}

Fn find_function(CPU& c, uint64_t t);

thread_local uint64_t t_traced = 0;  // where call_traced goes
void call_traced(CPU& c) {
    const uint64_t t = t_traced;
    const auto* m = module_record_at(t);
    const char* name = m ? trace_call(c, t, *m) : nullptr;
    find_function(c, t)(c);
    if (name) trace_return(c, name);
}

// Every virtual call of the game's asks here: its own module's straight away.
NX_INLINE Fn own_function(uint64_t t) {
    const uint64_t place = std::rotr(t - g_packed.base, 4);  // (not a multiple of 16: past them all)
    if (place < g_packed.places) [[likely]]
        if (const int32_t to = g_packed_to[place]) [[likely]]
            return reinterpret_cast<Fn>(g_packed.anchor + uintptr_t(intptr_t(to)));
    return nullptr;
}

Fn other_function(CPU& c, uint64_t t) {
    if (g_call_trace) [[unlikely]] return t_traced = t, call_traced;
    return find_function(c, t);
}

}  // namespace

Fn target_of(CPU& c, uint64_t t) {
    if (const Fn fn = own_function(t)) [[likely]] return fn;
    return other_function(c, t);
}

void call(CPU& c, uint64_t t) {
    if (const Fn fn = own_function(t)) [[likely]] return fn(c);
    return other_function(c, t)(c);
}

void seal_functions() {
    g_sealed = true;
    if (g_call_trace || !g_fast_count) return;  // (a trace sees every call)
    const FastModule& own = g_fast[0];
    std::vector<int32_t> to(size_t(own.text_size / 16), 0);
    const Fn* const first = std::find_if(own.table, own.table + own.text_size / 4, [](Fn fn) { return fn != nullptr; });
    if (first == own.table + own.text_size / 4) return;
    const uintptr_t anchor = reinterpret_cast<uintptr_t>(*first) - 1;
    for (size_t k = 0; k < to.size(); ++k)
        if (const Fn fn = own.table[k * 4]) {
            const auto distance = int64_t(reinterpret_cast<uintptr_t>(fn) - anchor);
            if (distance == int32_t(distance)) to[k] = int32_t(distance);
        }
    g_packed.to = std::move(to);
    g_packed.anchor = anchor;
    g_packed.base = own.base;
    g_packed_to = g_packed.to.data();
    g_packed.places = g_packed.to.size();
    // That is all of it but a handful: the table (two bytes for each of the code's) is let go.
    for (uint64_t k = 0; k < own.text_size / 4; ++k)
        if (own.table[k] && (k % 4 || !g_packed.to[size_t(k / 4)])) g_odd.emplace_back(k * 4, own.table[k]);
    auto& game = g_modules.front().loaded;
    if (game.table != own.table) return;
    g_fast[0].table = nullptr;
    delete[] std::exchange(game.table, nullptr);
}

namespace {

Fn odd_function(uint64_t offset) {
    const auto at = std::ranges::lower_bound(g_odd, offset, {}, &std::pair<uint64_t, Fn>::first);
    return at != g_odd.end() && at->first == offset ? at->second : nullptr;
}

std::string g_game_folder;  // (load_modules)

// A function that only a full lift has (left_out.hpp).
[[noreturn]] void call_left_out(CPU& c, uint64_t t) {
    static std::mutex once;  // (never let go: the first thread here ends the process)
    once.lock();
    const std::string what = describe(t) + ", called from " + describe(c.x[30]);
    log("left out of this build: %s", what.c_str());
    dump_registers(c);
    backtrace(c);
    if (lift_full_next(g_game_folder, what))
        fatal("This build lacks a part of the game's code that is needed after all: %s. It was noted: close the launcher, open it "
              "again and build the game again. The new build has all of the code.", what.c_str());
    fatal("This build lacks a part of the game's code that is needed after all: %s. The game has to be built again with all of "
          "its code (the lifter's --reach full).", what.c_str());
}

Fn host_function(CPU& c, const detail::HleThunks::Entry& thunk) {
    if (g_trace) [[unlikely]] log("hle %s", thunk.name);
    t_hle_name = thunk.name;  // (hle_current_name: good until the function calls into the guest)
    if (KThread* const self = self_thread()) [[likely]] {
        self->last_hle_return.store(c.x[30], std::memory_order_relaxed);
        self->host_fn.store(thunk.name, std::memory_order_release);
    }
    return thunk.fn.load(std::memory_order_relaxed);
}

// What isn't the game's own module: the host functions first (thousands a frame, most of them NVN's), then the SDK.
Fn find_function(CPU& c, uint64_t t) {
    if (const auto* thunk = g_thunks.find(t)) [[likely]] return host_function(c, *thunk);
    for (size_t k = 0; k < g_fast_count; k++) {
        const FastModule& m = g_fast[k];
        const uint64_t off = t - m.base;
        if (off < m.text_size) [[likely]] {
            if (const Fn fn = m.table ? m.table[off >> 2] : odd_function(off)) [[likely]] return fn;
            if (is_left_out(*g_modules[k].loaded.info, off)) call_left_out(c, t);  // (g_fast is g_modules' order)
            dump_registers(c);
            backtrace(c);
            fatal("call to %s (lr %s): the middle of a function", describe(t).c_str(), describe(c.x[30]).c_str());
        }
    }
    dump_registers(c);
    backtrace(c);
    fatal("call to %llx (%s), lr %s", (unsigned long long)t, describe(t).c_str(), describe(c.x[30]).c_str());
}

}  // namespace

// The places of imports are written as the modules are linked, before anything runs, and never again.
Fn import_of(CPU& c, Import& import) {
    if (const void* host = __atomic_load_n(&import.host, __ATOMIC_ACQUIRE)) [[likely]]
        return host_function(c, *static_cast<const detail::HleThunks::Entry*>(host));
    const uint64_t t = ld<uint64_t>(import.slot);
    if (!g_sealed || g_call_trace) return target_of(c, t);  // (hooks may still be put in; a trace sees every call)
    if (const auto* thunk = g_thunks.find(t)) {
        __atomic_store_n(&import.host, static_cast<const void*>(thunk), __ATOMIC_RELEASE);
        return host_function(c, *thunk);
    }
    const Fn fn = target_of(c, t);
    __atomic_store_n(&import.fn, fn, __ATOMIC_RELEASE);
    return fn;
}

void trace_sp(CPU& c, uint64_t pc) {
    log("sp %llx at %s", (unsigned long long)c.x[31], describe(pc).c_str());
}

[[noreturn]] void unimpl(CPU& c, uint64_t pc, const char* what) {
    dump_registers(c);
    backtrace(c);
    fatal("unimplemented instruction at %s: %s (lr %s)", describe(pc).c_str(), what, describe(c.x[30]).c_str());
}

// ---- loading and linking ------------------------------------------------------------------------------------------

uint64_t find_symbol(const char* name) {
    if (!name) return 0;
    auto it = g_exports.find(name);
    return it == g_exports.end() ? 0 : it->second;
}

void load_modules(const ModuleInfo* const* mods, size_t count, const std::string& exefs_dir, const std::string& game) {
    g_game_folder = game;
    // Map every module first, so the symbols of all of them are known before relocating.
    g_modules.reserve(g_modules.size() + count);
    for (size_t i = 0; i < count; i++) {
        const ModuleInfo* mi = mods[i];
        if (mi->left_out_count && lift_full_waits(game))
            fatal("This build of the game stopped at a part of the code that it lacks, and would stop there again. Close the "
                  "launcher, open it again and build the game: the new build has all of the code.");
        const std::string path = qilin::utf8_path(qilin::native_path(exefs_dir) / mi->name);  // (after \\?\ a / is no separator)
        const auto close_file = [](FILE* handle) { std::fclose(handle); };
        const std::unique_ptr<FILE, decltype(close_file)> file(qilin::rt::open_held_file(qilin::native_path(path), "rb"), close_file);
        if (!file) {
            const int why = errno;
            fatal("cannot open %s (%s): extract or copy the game's files again, or connect the drive they are on",
                  path.c_str(), std::strerror(why));
        }
        const int64_t file_size = plat::file_size(file.get());
        std::array<uint8_t, nso::kHeaderBytes> bytes{};
        const auto read = [](void* handle, uint64_t offset, std::span<uint8_t> dst) {
            const qilin::rt::UrgentRead now;
            std::error_code error;
            const uint64_t bytes_read = plat::read_at(static_cast<FILE*>(handle), int64_t(offset), dst.data(), dst.size(), &error);
            return bytes_read == dst.size() && !error;
        };
        if (file_size < int64_t(bytes.size()) || !read(file.get(), 0, bytes))
            fatal("cannot read the module header of %s", path.c_str());
        nso::Header h;
        if (!nso::parse_header(bytes, h) || !nso::matches_module(h, *mi))
            fatal("%s is not the module the code was generated from: another version of the game? This build runs "
                  "the 1.3.0 update's exefs, extracted from its NSP (README, \"Game files\")",
                  path.c_str());
        const uint64_t image = mi->data + mi->data_size;
        if (const char* problem = nso::layout_problem(h, uint64_t(file_size), image))
            fatal("%s: %s", path.c_str(), problem);
        if (mi->bss > kModuleSize || mi->bss_size > kModuleSize - mi->bss)
            fatal("%s: module BSS is outside its reserved memory", path.c_str());
        const uint64_t size = (std::max(image, mi->bss + mi->bss_size) + 0xFFF) & ~0xFFFull;
        const uint64_t module_offset = mi->base - kModuleBase;
        if (module_offset >= kModuleSize || module_offset % 0x1000 || size > kModuleSize - module_offset)
            fatal("%s: module placement is outside its reserved memory", path.c_str());
        if (const char* table_error = detail::check_module_tables(*mi, size))
            fatal("%s: %s", path.c_str(), table_error);
        for (const auto& previous : g_modules) {
            const auto& mapped = previous.loaded;
            if (mi->base < mapped.base + mapped.size && mapped.base < mi->base + size)
                fatal("%s: module overlaps %s in memory", path.c_str(), mapped.info->name);
        }
        if (!commit(mi->base, size))
            fatal("cannot commit module %s", mi->name);
        const std::string err = nso::load(h, uint64_t(file_size), std::span(reinterpret_cast<uint8_t*>(mi->base), image),
                                           read, file.get());
        if (!err.empty()) fatal("%s: %s: the file is damaged or can't be read; extract or copy it again", path.c_str(), err.c_str());
#if TOAD_GPU
        // Its data against the header's own hashes, before the relocations change it. (Not the code: the program has its
        // own.) Said, not refused: a crash's report then has the reason.
        for (const nso::Segment* s : {&h.ro, &h.data})
            if (s->hashed && gpu::sha256({reinterpret_cast<const uint8_t*>(mi->base) + s->memory_offset, s->size}) != s->hash)
                log("%s: its %s aren't what the file's header says: damaged or changed", path.c_str(), s == &h.ro ? "constants" : "variables");
#endif

        vm_set(mi->base + mi->text, mi->text_size, kMemCode, 5);
        vm_set(mi->base + mi->ro, mi->ro_size, kMemCode, 1);
        vm_set(mi->base + mi->data, size - mi->data, kMemCodeData, 3);

        LoadedModule lm{mi, mi->base, size, new Fn[mi->text_size / 4]()};
        for (size_t k = 0; k < mi->func_count; k++) lm.table[mi->funcs[k].offset / 4] = mi->funcs[k].fn;
        g_modules.push_back({lm, detail::FunctionSymbols(std::span(mi->symbols, mi->symbol_count))});
        if (g_fast_count < std::size(g_fast)) g_fast[g_fast_count++] = {lm.base, mi->text_size, lm.table};

        g_exports.reserve(g_exports.size() + mi->symbol_count);
        for (size_t k = 0; k < mi->symbol_count; k++) {
            const Symbol& s = mi->symbols[k];
            if (s.imported || !s.name[0] || s.bind == 0) continue;  // locals
            g_exports.try_emplace(s.name, mi->base + s.value);       // the first definition wins
        }
        log("loaded %s at %llx (%zu functions, %zu left out, %zu relocations)", mi->name, (unsigned long long)mi->base,
            mi->func_count, mi->left_out_count, mi->reloc_count);
    }

    size_t hle = 0, missing = 0, linked = 0;
    // What each symbol resolved to: a virtual table's entries name the same few functions thousands of times.
    struct Resolved {
        uint64_t target = 0;
        enum : uint8_t { kNot, kHost, kLinked, kOwn, kMissing } how = kNot;
    };
    std::vector<Resolved> resolved;
    for (const auto& record : g_modules) {
        const auto& lm = record.loaded;
        const ModuleInfo* mi = lm.info;
        resolved.assign(mi->symbol_count, {});
        for (size_t k = 0; k < mi->reloc_count; k++) {
            const Reloc& r = mi->relocs[k];
            const uint64_t slot = lm.base + r.offset;
            if (r.type == R_AARCH64_RELATIVE) {
                st<uint64_t>(slot, lm.base + uint64_t(r.addend));
                continue;
            }
            if (r.type != R_AARCH64_GLOB_DAT && r.type != R_AARCH64_JUMP_SLOT && r.type != R_AARCH64_ABS64) {
                log("%s: relocation type %u at %llx not handled", mi->name, r.type, (unsigned long long)r.offset);
                continue;
            }
            const Symbol& s = mi->symbols[r.sym];
            Resolved& to = resolved[r.sym];
            if (to.how == Resolved::kNot) {
                // A host function registered under the symbol's name takes the place of the guest's own definition.
                if ((s.type == 2 || s.imported) && hle_lookup(s.name) && (to.target = hle_address(s.name))) {
                    to.how = Resolved::kHost;
                } else if ((to.target = find_symbol(s.name))) {
                    to.how = Resolved::kLinked;
                } else if (!s.imported) {
                    to = {lm.base + s.value, Resolved::kOwn};
                } else {
                    // Unresolved: functions get a logging stub; data stays null. A weak import stays null as rtld leaves
                    // it (code that tests `if (&weak_fn)` must see it absent, not call a stub that answers 0).
                    if (s.bind != 2 && (s.type == 2 || s.type == 0)) to.target = hle_address(s.name);
                    to.how = Resolved::kMissing;
                    if (g_trace) log("unresolved: %s", s.name);
                }
            }
            hle += to.how == Resolved::kHost;
            linked += to.how == Resolved::kLinked;
            missing += to.how == Resolved::kMissing;
            st<uint64_t>(slot, to.target + uint64_t(r.addend));
        }
    }
    log("linked: %zu to host functions, %zu across modules, %zu unresolved", hle, linked, missing);
}

}  // namespace nx
