// The runtime core's pieces runtime/src/hle_fs.cpp and hle_system.cpp use, for the add-on content test: an HLE
// registry the test looks functions up in, the process (the test fills it), and logging to stdout.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

#include <nx/runtime.h>

#include "kernel.h"
#include "process.hpp"

namespace {
std::map<std::string, nx::HleFn>& registry() {
    static std::map<std::string, nx::HleFn> r;
    return r;
}
}  // namespace

namespace nx {

bool g_trace = false;

Process& process() {
    static Process p;
    return p;
}

HleRegistrar::HleRegistrar(const char* name, HleFn fn) { registry()[name] = fn; }

HleFn hle_lookup(const char* name) {
    auto it = registry().find(name);
    return it == registry().end() ? nullptr : it->second;
}

const char* hle_current_name() { return ""; }

void log(const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::printf("\n");
}

void fatal(const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fprintf(stderr, "\n");
    std::exit(2);
}

void backtrace(CPU&) {}

std::string language() { return "en-US"; }  // (svc_settings.cpp, not in this test)

bool stub_report_enabled() { return false; }  // (loader.cpp, not in this test)
void stub_hit(const char*, std::string_view) {}
void stub_report() {}
void flush_log() {}  // (loader.cpp, not in this test)

}  // namespace nx
