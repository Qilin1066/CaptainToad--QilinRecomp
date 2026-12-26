// NVN entry points: nvnBootstrapLoader, nvnDeviceGetProcAddress, the driver's own procs and the call trace.
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>

#include "../kernel.h"
#include "../platform.hpp"
#include "../process.hpp"
#include "nvn.hpp"
#include "../../../tools/player-kit/launcher/profile_redaction.hpp"

namespace nx::nvn {

namespace {

constexpr uint32_t kFullCalls = 16;  // calls of one proc traced with their arguments

std::mutex g_lock;
FILE* g_file = nullptr;
std::map<std::string, uint64_t> g_calls;  // proc -> calls
std::atomic<uint64_t> g_seq{0};

std::string guest_str(uint64_t addr) {
    if (!addr) return "(null)";
    const char* s = reinterpret_cast<const char*>(addr);
    return std::string(s, strnlen(s, 256));
}

void write_line(const char* line) {  // g_lock held
    if (!g_file) {
        g_file = plat::fopen_utf8(process().data + "/nvn_trace.txt", "w");
        if (!g_file) return;
    }
    static const qilin::ProfileRedaction privacy;
    std::string safe_line = line;
    privacy.redact(safe_line);
    std::fputs(safe_line.c_str(), g_file);
    std::fputc('\n', g_file);
    std::fflush(g_file);
}

// A proc not implemented yet: recorded, and a neutral result. Initialize functions return NVNboolean, and false
// would make the engine give up at its first object.
void trace_stub(CPU& c) {
    const char* name = hle_current_name();
    const uint64_t seq = g_seq++;
    uint64_t n;
    {
        std::lock_guard lk(g_lock);
        n = ++g_calls[name];
        if (n <= kFullCalls) {
            char line[512];
            std::snprintf(line, sizeof line, "%8llu %s(%llx, %llx, %llx, %llx, %llx) lr %s", (unsigned long long)seq,
                          name, (unsigned long long)c.x[0], (unsigned long long)c.x[1], (unsigned long long)c.x[2],
                          (unsigned long long)c.x[3], (unsigned long long)c.x[4], describe(c.x[30]).c_str());
            write_line(line);
        }
    }
    if (n == 1) log("nvn: first call of %s (lr %s)", name, describe(c.x[30]).c_str());
    stub_hit("nvn", name);
    c.x[0] = std::strstr(name, "Initialize") ? 1 : 0;
}

// Builders, state objects and texture views only store and return fields: the driver's own code serves them.
bool driver_serves(std::string_view name) {
    if (!name.starts_with("nvn")) return false;
    name.remove_prefix(3);
    for (std::string_view state : {"BlendState", "ColorState", "DepthStencilState", "MultisampleState",
                                   "PolygonState", "VertexAttribState", "VertexStreamState", "ChannelMaskState",
                                   "TextureView"})
        if (name.starts_with(state) && name.size() > state.size()) return true;
    const size_t builder = name.find("Builder");
    return builder != std::string_view::npos && builder > 0 && name.size() > builder + 7;
}

uint64_t proc_address(CPU& c, const std::string& name) {
    if (name.empty()) return 0;
    if (hle_lookup(name.c_str())) return hle_address(name.c_str());
    if (driver_serves(name))
        if (const uint64_t real = real_proc(c, name.c_str())) return real;
    return hle_address_or(name.c_str(), trace_stub);
}

// PFNNVNGENERICFUNCPROC nvnBootstrapLoader(const char* name)
void bootstrap_loader(CPU& c) {
    const std::string name = guest_str(c.x[0]);
    log("nvnBootstrapLoader(%s)", name.c_str());
    c.x[0] = proc_address(c, name);
}
NX_HLE("nvnBootstrapLoader", bootstrap_loader);

// PFNNVNGENERICFUNCPROC nvnDeviceGetProcAddress(const NVNdevice*, const char* name)
void device_get_proc_address(CPU& c) {
    const std::string name = guest_str(c.x[1]);
    if (g_trace) log("nvnDeviceGetProcAddress(%s)", name.c_str());
    c.x[0] = proc_address(c, name);
}
NX_HLE("nvnDeviceGetProcAddress", device_get_proc_address);

}  // namespace

void trace_line(const char* line) {
    std::lock_guard lk(g_lock);
    write_line(line);
}

uint64_t literal_proc(CPU& c, const char* literal) {
    struct Entry {
        const char* literal = nullptr;
        uint64_t proc = 0;
    };
    // (Two names that fell on one place took it from each other at every call, each time looked up by its letters.)
    static thread_local std::array<Entry, 256> known;
    uint64_t at = uint64_t(reinterpret_cast<uintptr_t>(literal)) * 0x9E3779B97F4A7C15ull >> 56;
    for (int k = 0; k < 8 && known[at].literal && known[at].literal != literal; ++k) at = (at + 1) & 255;
    Entry& e = known[at];
    if (e.literal != literal) {
        const uint64_t proc = real_proc(c, literal);
        if (!proc) return 0;  // (asked again: the driver may not be loaded yet)
        e = {literal, proc};
    }
    return e.proc;
}

uint64_t guest_call(CPU& c, uint64_t fn, std::initializer_list<uint64_t> args) {
    uint64_t saved[31];
    std::memcpy(saved, c.x, sizeof saved);
    size_t k = 0;
    for (uint64_t a : args) c.x[k++] = a;
    call(c, fn);
    const uint64_t r = c.x[0];
    std::memcpy(c.x, saved, sizeof saved);
    return r;
}

namespace {
constexpr size_t kScratchPage = 0x1000;
constexpr size_t kResultScratch = 64;

uint64_t scratch_page() {
    thread_local const uint64_t page = kernel_alloc(kScratchPage);
    return page;
}
}  // namespace

uint64_t scratch(size_t size) {
    if (size > kResultScratch) fatal("nvn scratch: %zu bytes asked", size);
    return scratch_page();
}

uint64_t real_proc(CPU& c, const char* name) {
    static std::shared_mutex lock;
    static std::map<std::string, uint64_t, std::less<>> cache;
    {
        std::shared_lock lk(lock);
        if (auto it = cache.find(name); it != cache.end()) return it->second;
    }

    static const uint64_t loader = find_symbol("nvnBootstrapLoader");  // the SDK's own export
    const size_t len = std::strlen(name);
    if (!loader || len >= kScratchPage - kResultScratch) return 0;
    thread_local bool resolving = false;
    if (resolving) return 0;
    struct Resolution {
        bool& active;
        explicit Resolution(bool& flag) : active(flag) { active = true; }
        ~Resolution() { active = false; }
    } resolution(resolving);
    // The caller may already have placed out-parameters at the start of this page.
    const uint64_t text = scratch_page() + kResultScratch;
    std::memcpy(reinterpret_cast<void*>(text), name, len + 1);
    const uint64_t real = guest_call(c, loader, {text});

    std::unique_lock lk(lock);
    return cache.try_emplace(name, real).first->second;
}

}  // namespace nx::nvn
