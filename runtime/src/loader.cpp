// Module loader and dynamic linker (what rtld does on Horizon), the log, the HLE registry, and the dispatch of
// indirect calls.
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <iterator>
#include <map>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nx/runtime.h>
#include <qilin/rt/report.hpp>

#include "kernel.h"
#include "nso_image.hpp"
#include "platform.hpp"

namespace nx {

bool g_trace = false;
std::atomic<uint64_t> g_frame{0};

namespace {

std::mutex g_log_lock;
FILE* g_log_file = nullptr;
std::string g_log_path;
// A long session's log stays bounded: past this size the file moves to <log>.1 (the one there before goes) and a
// new one starts, so the newest lines, a crash's, are always kept.
constexpr uint64_t kLogRotateBytes = 32ull << 20;
std::string g_log_open;  // the open file's path
uint64_t g_log_bytes = 0;

// `from` to `to`, the file there before gone. The paths are UTF-8 (a save folder under a user's name).
void move_log(const std::string& from, const std::string& to) {
    const auto path = [](const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); };
    std::error_code ec;
    std::filesystem::remove(path(to), ec);
    std::filesystem::rename(path(from), path(to), ec);
}

std::vector<LoadedModule> g_modules;
std::unordered_map<std::string, uint64_t> g_exports;

struct Thunk {
    std::string name;
    HleFn fn;
};
std::vector<Thunk> g_thunks;
std::unordered_map<std::string, uint64_t> g_thunk_by_name;

std::unordered_map<std::string, HleFn>& registry() {
    static std::unordered_map<std::string, HleFn> r;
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

}  // namespace

// ---- logging ------------------------------------------------------------------------------------------------------

void set_log_file(const std::string& path) {
    std::lock_guard lk(g_log_lock);
    g_log_path = path;
}

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard lk(g_log_lock);
    if (!g_log_file && !g_log_path.empty()) {
        // The previous session's log is kept next to it: a problem report survives starting the game again.
        move_log(g_log_path, g_log_path + ".prev");
        g_log_file = plat::fopen_utf8(g_log_path, "w");
        if (!g_log_file) {  // (said where it can be: a report without the log otherwise has no clue why)
            const std::string why = "log: can't write " + g_log_path + " (" + std::strerror(errno) +
                                    "): this run's log goes to the console only";
            plat::log_line(why.c_str());
        }
        g_log_open = std::move(g_log_path);
        g_log_path.clear();
        g_log_bytes = 0;
    }
    plat::log_line(buf);
    if (g_log_file) {
        const int n = std::fprintf(g_log_file, "%s\n", buf);
        std::fflush(g_log_file);
        if (n > 0) g_log_bytes += uint64_t(n);
        if (g_log_bytes >= kLogRotateBytes) {
            std::fclose(g_log_file);
            const std::string older = g_log_open + ".1";
            move_log(g_log_open, older);
            g_log_file = plat::fopen_utf8(g_log_open, "w");
            g_log_bytes = 0;
            if (!g_log_file) {
                const std::string why = "log: can't start " + g_log_open + " again after moving it to " + older +
                                        ": the rest of this run's log goes to the console only";
                plat::log_line(why.c_str());
            }
            if (g_log_file) std::fprintf(g_log_file, "(the log goes on from %s)\n", older.c_str());
        }
    }
}

void flush_log() {
    std::lock_guard lk(g_log_lock);
    if (g_log_file) std::fflush(g_log_file);
}

void fatal(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    if (const char* line = qilin::rt::build()) log("  build: %s", line);  // (a report sent on its own says which)
    flush_log();
    plat::exit_process(1);
}

// ---- HLE registry -------------------------------------------------------------------------------------------------

HleRegistrar::HleRegistrar(const char* name, HleFn fn) { registry()[name] = fn; }

HleFn hle_lookup(const char* name) {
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
struct StubCounts {
    std::mutex lock;
    std::map<std::pair<std::string, std::string>, uint64_t, std::less<>> counts;
    std::atomic<bool> reported{false};
};
StubCounts& stub_counts() {
    static StubCounts* s = new StubCounts;  // never destroyed: hit from threads still running at the end
    return *s;
}
}  // namespace

bool stub_report_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("TOAD_STUB_REPORT");
        return v && *v && *v != '0';
    }();
    return on;
}

void stub_hit(const char* kind, std::string_view name) {
    if (!stub_report_enabled()) return;
    StubCounts& s = stub_counts();
    std::lock_guard lk(s.lock);
    auto key = std::make_pair(std::string(kind), std::string(name));
    s.counts[std::move(key)]++;
}

void stub_report() {
    if (!stub_report_enabled()) return;
    StubCounts& s = stub_counts();
    if (s.reported.exchange(true)) return;
    std::vector<std::pair<uint64_t, const std::pair<std::string, std::string>*>> rows;
    {
        std::lock_guard lk(s.lock);
        for (const auto& [key, n] : s.counts) rows.emplace_back(n, &key);
        std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        log("stub report: %zu names reached a stub", rows.size());
        for (const auto& [n, key] : rows)
            log("stub %-8s %10llu %s", key->first.c_str(), static_cast<unsigned long long>(n), key->second.c_str());
    }
    flush_log();
}

uint64_t hle_address_or(const char* name, HleFn fallback) {
    static std::mutex lock;  // NVN hands out procs by name at run time, from any thread
    std::lock_guard lk(lock);
    // Other threads index g_thunks while entries are added: it never reallocates (one entry per 16 bytes).
    if (g_thunks.capacity() < kThunkSize / 16) g_thunks.reserve(kThunkSize / 16);
    if (auto it = g_thunk_by_name.find(name); it != g_thunk_by_name.end()) return it->second;
    if (g_thunks.size() == kThunkSize / 16) fatal("out of HLE thunks");
    HleFn fn = hle_lookup(name);
    const uint64_t addr = kThunkBase + g_thunks.size() * 16;
    g_thunks.push_back({name, fn ? fn : fallback});
    g_thunk_by_name[name] = addr;
    return addr;
}

uint64_t hle_address(const char* name) { return hle_address_or(name, missing_stub); }

const char* hle_current_name() { return t_hle_name; }

// ---- describing addresses -----------------------------------------------------------------------------------------

const LoadedModule* module_at(uint64_t addr) {
    for (auto& m : g_modules)
        if (addr - m.base < m.size) return &m;
    return nullptr;
}

std::string describe(uint64_t addr) {
    char buf[512];
    if (addr - kThunkBase < kThunkSize) {
        const size_t i = (addr - kThunkBase) / 16;
        std::snprintf(buf, sizeof buf, "hle:%s", i < g_thunks.size() ? g_thunks[i].name.c_str() : "?");
        return buf;
    }
    const LoadedModule* m = module_at(addr);
    if (!m) {
        std::snprintf(buf, sizeof buf, "%llx", (unsigned long long)addr);
        return buf;
    }
    const uint64_t off = addr - m->base;
    const Symbol* best = nullptr;  // nearest preceding function symbol
    for (size_t k = 0; k < m->info->symbol_count; k++) {
        const Symbol& s = m->info->symbols[k];
        if (s.imported || s.type != 2 || s.value > off) continue;
        if (!best || s.value > best->value) best = &s;
    }
    if (best && off - best->value < 0x10000)
        std::snprintf(buf, sizeof buf, "%s+%llx (%s+%llx)", m->info->name, (unsigned long long)off, best->name,
                      (unsigned long long)(off - best->value));
    else
        std::snprintf(buf, sizeof buf, "%s+%llx", m->info->name, (unsigned long long)off);
    return buf;
}

// The guest's frame-pointer chain: every function of the game keeps x29 as a frame pointer.
void backtrace(CPU& c) {
    log("  lr  %s", describe(c.x[30]).c_str());
    uint64_t fp = c.x[29];
    for (int k = 0; k < 24 && fp && (fp & 7) == 0; ++k) {
        if (!vm_query(fp).perm) break;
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
    std::unordered_map<uint64_t, std::string> names;  // by target: the symbol, or empty if it doesn't match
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
        if (n) t.parts.emplace_back(p, n);
        p += n + (end ? 1 : 0);
    }
    const char* from = std::getenv("TOAD_CALL_TRACE_FROM");
    const char* max = std::getenv("TOAD_CALL_TRACE_MAX");
    t.from = from ? std::strtoull(from, nullptr, 10) : 0;
    t.left = max ? std::strtoll(max, nullptr, 10) : 4000;
    t.on = !t.parts.empty();
    return t.on;
}();

// The symbol of a call that is traced (and logged here), or null.
const std::string* trace_call(const CPU& c, uint64_t target, const LoadedModule& m) {
    CallTrace& t = call_trace();
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (frame < t.from || t.left.load(std::memory_order_relaxed) <= 0) return nullptr;
    const std::string* name = nullptr;
    {
        std::lock_guard lk(t.lock);
        auto it = t.names.find(target);
        if (it == t.names.end()) {
            std::string sym;
            for (size_t k = 0; k < m.info->symbol_count; k++) {
                const Symbol& s = m.info->symbols[k];
                if (!s.imported && s.type == 2 && m.base + s.value == target) {
                    sym = s.name;
                    break;
                }
            }
            bool match = false;
            for (const std::string& p : t.parts) match = match || sym.find(p) != std::string::npos;
            it = t.names.emplace(target, match ? sym : std::string()).first;
        }
        name = &it->second;  // the map's nodes stay put
    }
    if (name->empty() || t.left.fetch_sub(1, std::memory_order_relaxed) <= 0) return nullptr;
    log("call @%llu %s x0 %llx x1 %llx x2 %llx s0 %g s1 %g s2 %g", static_cast<unsigned long long>(frame), name->c_str(),
        static_cast<unsigned long long>(c.x[0]), static_cast<unsigned long long>(c.x[1]),
        static_cast<unsigned long long>(c.x[2]), double(c.v[0].f32[0]), double(c.v[1].f32[0]),
        double(c.v[2].f32[0]));
    return name;
}

void trace_return(const CPU& c, const std::string& name) {
    const uint64_t x0 = c.x[0];
    float at[3] = {};
    const bool readable = (x0 & 3) == 0 && x0 >= 0x1000 && vm_query(x0).perm && vm_query(x0 + 11).perm;
    if (readable)
        for (int k = 0; k < 3; k++) at[k] = ld<float>(x0 + 4 * uint64_t(k));
    log("ret @%llu %s x0 %llx s0 %g%s %g %g %g", static_cast<unsigned long long>(g_frame.load(std::memory_order_relaxed)),
        name.c_str(), static_cast<unsigned long long>(x0), double(c.v[0].f32[0]), readable ? " at" : " -",
        double(at[0]), double(at[1]), double(at[2]));
}

void dispatch(CPU& c, uint64_t t);

}  // namespace

void call(CPU& c, uint64_t t) {
    if (g_call_trace) [[unlikely]] {
        const LoadedModule* m = module_at(t);
        if (const std::string* name = m && m->info ? trace_call(c, t, *m) : nullptr) {
            dispatch(c, t);
            trace_return(c, *name);
            return;
        }
    }
    dispatch(c, t);
}

namespace {

void dispatch(CPU& c, uint64_t t) {
    for (size_t k = 0; k < g_fast_count; k++) {
        const FastModule& m = g_fast[k];
        const uint64_t off = t - m.base;
        if (off < m.text_size) [[likely]] {
            const Fn fn = m.table[off >> 2];
            if (!fn) [[unlikely]] {
                dump_registers(c);
                backtrace(c);
                fatal("call into the middle of a function: %s (lr %s)", describe(t).c_str(),
                      describe(c.x[30]).c_str());
            }
            fn(c);
            return;
        }
    }
    const uint64_t off = t - kThunkBase;
    if (off < kThunkSize && off / 16 < g_thunks.size()) {
        const Thunk& th = g_thunks[off / 16];
        if (g_trace) log("hle %s", th.name.c_str());
        const char* prev = t_hle_name;
        t_hle_name = th.name.c_str();
        if (KThread* const self = self_thread()) self->host_fn.store(t_hle_name, std::memory_order_relaxed);
        th.fn(c);
        t_hle_name = prev;
        return;
    }
    dump_registers(c);
    backtrace(c);
    fatal("call to %llx (%s), lr %s", (unsigned long long)t, describe(t).c_str(), describe(c.x[30]).c_str());
}

}  // namespace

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
    auto it = g_exports.find(name);
    return it == g_exports.end() ? 0 : it->second;
}

static std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* f = plat::fopen_utf8(path, "rb");
    if (!f) return data;
    const int64_t size = plat::file_size(f);
    if (size > 0) {
        data.resize(size_t(size));
        data.resize(plat::read_at(f, 0, data.data(), data.size()));
    }
    std::fclose(f);
    return data;
}

void load_modules(const ModuleInfo* const* mods, size_t count, const std::string& exefs_dir) {
    // Map every module first, so the symbols of all of them are known before relocating.
    for (size_t i = 0; i < count; i++) {
        const ModuleInfo* mi = mods[i];
        const uint64_t image = mi->data + mi->data_size;
        const uint64_t size = ((mi->bss + mi->bss_size) + 0xFFF) & ~0xFFFull;
        if (!commit(mi->base, size)) fatal("cannot commit module %s", mi->name);
        const std::string path = exefs_dir + "/" + mi->name;
        const std::vector<uint8_t> file = read_file(path);
        if (file.empty()) fatal("cannot read %s", path.c_str());
        nso::Header h;
        if (!nso::parse_header(file, h) || h.text.memory_offset != mi->text || h.ro.memory_offset != mi->ro ||
            h.data.memory_offset != mi->data || h.data.size != mi->data_size)
            fatal("%s is not the module the code was generated from: another version of the game? This build runs "
                  "the 1.3.0 update's exefs, extracted from its NSP (README, \"Game files\")",
                  path.c_str());
        const std::string err = nso::load(file, std::span(reinterpret_cast<uint8_t*>(mi->base), image));
        if (!err.empty()) fatal("%s: %s", path.c_str(), err.c_str());

        vm_set(mi->base + mi->text, mi->text_size, kMemCode, 5);
        vm_set(mi->base + mi->ro, mi->ro_size, kMemCode, 1);
        vm_set(mi->base + mi->data, size - mi->data, kMemCodeData, 3);

        LoadedModule lm{mi, mi->base, size, new Fn[mi->text_size / 4]()};
        for (size_t k = 0; k < mi->func_count; k++) lm.table[mi->funcs[k].offset / 4] = mi->funcs[k].fn;
        g_modules.push_back(lm);
        if (g_fast_count < std::size(g_fast)) g_fast[g_fast_count++] = {lm.base, mi->text_size, lm.table};

        for (size_t k = 0; k < mi->symbol_count; k++) {
            const Symbol& s = mi->symbols[k];
            if (s.imported || !s.name[0] || s.bind == 0) continue;  // locals
            g_exports.try_emplace(s.name, mi->base + s.value);       // the first definition wins
        }
        log("loaded %s at %llx (%zu functions, %zu relocations)", mi->name, (unsigned long long)mi->base,
            mi->func_count, mi->reloc_count);
    }

    size_t hle = 0, missing = 0, linked = 0;
    for (auto& lm : g_modules) {
        const ModuleInfo* mi = lm.info;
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
            uint64_t target = 0;
            // A host function registered under the symbol's name takes the place of the guest's own definition.
            if ((s.type == 2 || s.imported) && hle_lookup(s.name)) {
                target = hle_address(s.name);
                hle++;
            }
            if (!target && (target = find_symbol(s.name))) linked++;
            if (!target && !s.imported) target = lm.base + s.value;
            if (!target) {
                // Unresolved: functions get a logging stub; data stays null.
                if (s.type == 2 || s.type == 0) target = hle_address(s.name);
                missing++;
                if (g_trace) log("unresolved: %s", s.name);
            }
            st<uint64_t>(slot, target + uint64_t(r.addend));
        }
    }
    log("linked: %zu to host functions, %zu across modules, %zu unresolved", hle, linked, missing);
}

}  // namespace nx
