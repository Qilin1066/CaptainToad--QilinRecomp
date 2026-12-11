// The 1.3.0 site table against the player's own main: the lifter's table.cpp for it (TOAD_MAIN_TABLE, or the first
// argument) lists every symbol with its value and size, and main's segment sizes. Every site must be there, at the
// offset and with the size the table says. Without the file (CI, no game) the test skips (77).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>

#include "nx/game/hooks.h"

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : std::getenv("TOAD_MAIN_TABLE");
    if (!path || !*path) {
        std::printf("symbols_test: no TOAD_MAIN_TABLE; skipped\n");
        return 77;
    }
    std::ifstream f(path);
    if (!f) {
        std::printf("symbols_test: %s not readable; skipped\n", path);
        return 77;
    }
    struct Sym {
        unsigned long long value, size;
    };
    std::map<std::string, Sym> syms;
    unsigned long long text_size = 0, ro_size = 0;
    std::string line;
    bool in_info = false;
    while (std::getline(f, line)) {
        const size_t q = line.find("{\"");
        if (q != std::string::npos) {
            const size_t e = line.find('"', q + 2);
            unsigned long long v = 0, s = 0;
            if (e != std::string::npos && std::sscanf(line.c_str() + e + 1, ", %llx, %llu", &v, &s) == 2 && v)
                syms[line.substr(q + 2, e - q - 2)] = {v, s};
            continue;
        }
        if (line.find("nx::ModuleInfo nx_module_main") != std::string::npos) in_info = true;
        else if (in_info && line.find("0x0, 0x") != std::string::npos) {
            unsigned long long text = 0, ro = 0;
            std::sscanf(line.c_str(), " %llx, %llx, %llx, %llx", &text, &text_size, &ro, &ro_size);
            in_info = false;
        }
    }
    const nx::game::GameVersion* v = nx::game::version_for(text_size, ro_size);
    if (!v) {
        std::fprintf(stderr, "FAIL: no table for main with text %#llx, ro %#llx\n", text_size, ro_size);
        return 1;
    }
    int bad = 0;
    for (const nx::game::HookSite& s : v->sites) {
        const auto it = syms.find(s.symbol);
        if (it == syms.end()) {
            std::fprintf(stderr, "FAIL: %s (%s) not in main\n", s.id, s.pretty);
            ++bad;
        } else if (it->second.value != s.offset || it->second.size != s.size) {
            std::fprintf(stderr, "FAIL: %s at %#llx size %llu, table says %#llx size %u\n", s.id, it->second.value,
                         it->second.size, static_cast<unsigned long long>(s.offset), s.size);
            ++bad;
        }
    }
    std::printf("symbols_test: %zu sites of %s checked against %zu symbols, %d wrong\n", v->sites.size(), v->name,
                syms.size(), bad);
    return bad ? 1 : 0;
}
