// The runtime core's functions the hid library uses, for its tests: an HLE registry, thunk addresses that are
// just numbers, calls recorded instead of run, and memory from the host's heap.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include <nx/runtime.h>

#include "runtime_stub.hpp"

namespace stub {
std::map<std::string, nx::HleFn>& registry() {
    static std::map<std::string, nx::HleFn> r;
    return r;
}
std::map<uint64_t, std::string>& thunks() {
    static std::map<uint64_t, std::string> t;
    return t;
}
std::vector<Call>& calls() {
    static std::vector<Call> c;
    return c;
}
uint64_t& tick() {
    static uint64_t t = 0;
    return t;
}
}  // namespace stub

namespace nx {

HleRegistrar::HleRegistrar(const char* name, HleFn fn) { stub::registry()[name] = fn; }

HleFn hle_lookup(const char* name) {
    auto it = stub::registry().find(name);
    return it == stub::registry().end() ? nullptr : it->second;
}

uint64_t hle_address(const char* name) {
    for (const auto& [addr, n] : stub::thunks())
        if (n == name) return addr;
    const uint64_t addr = 0x6F00000000ull + 0x10 * stub::thunks().size();
    stub::thunks()[addr] = name;
    return addr;
}

uint64_t hle_address_or(const char* name, HleFn) { return hle_address(name); }
const char* hle_current_name() { return ""; }
uint64_t find_symbol(const char*) { return 0; }
uint64_t system_tick() { return stub::tick(); }

void call(CPU& c, uint64_t target) {
    auto it = stub::thunks().find(target);
    stub::calls().push_back({it == stub::thunks().end() ? std::string() : it->second, c.x[0], c.x[1], c.x[2]});
    c.x[0] = 0;
}

uint64_t kernel_alloc(uint64_t size, uint64_t align) {
    const uint64_t p = reinterpret_cast<uint64_t>(std::calloc(1, size_t(size + align)));  // never freed
    return (p + align - 1) / align * align;
}

void log(const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::printf("\n");
}

}  // namespace nx
