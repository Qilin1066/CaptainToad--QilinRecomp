// The loader (runtime/src/loader.cpp) on two small modules made here: what the log says of damaged data, the function
// table once it is sealed, and (toad_loader_test missing / cut) how a start without a whole module ends,
// (left-out / middle) and a call to a function that isn't there.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nx/runtime.h>
#include <qilin/path.hpp>

#include "../gpu/src/sha256.hpp"
#include "kernel.h"
#include "left_out.hpp"
#include "own_folder.hpp"
#include "platform.hpp"

namespace nx {
constinit thread_local KThread* t_self = nullptr;  // (kernel.cpp's: no guest thread here)
}

namespace {

namespace fs = std::filesystem;
int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

int g_called = 0;
template <int kWhich>
void called(nx::CPU&) { g_called = kWhich; }

constexpr uint32_t kLeftOut[] = {0x40, 0x900};
constexpr uint32_t kText = 0x1000, kPart = 0x100;
constexpr nx::FuncEntry kFuncs[] = {{0x0, called<1>}, {0x10, called<2>}, {0x24, called<3>}, {0x800, called<4>}, {0x80c, called<5>}};

nx::ModuleInfo module(const char* name, uint64_t base) {
    nx::ModuleInfo m{};
    m.name = name, m.base = base;
    m.text = 0, m.text_size = kText, m.ro = 0x1000, m.ro_size = kPart, m.data = 0x2000, m.data_size = kPart;
    m.bss = 0x2100, m.bss_size = 0x100;
    m.funcs = kFuncs, m.func_count = std::size(kFuncs);
    m.left_out = kLeftOut, m.left_out_count = std::size(kLeftOut);
    return m;
}

// A module's file, nothing in it packed, with its parts' hashes; `damage`: a byte changed after they were taken.
std::string file_of(size_t damage) {
    std::string b(0x100, '\0');
    const auto put = [&](size_t at, uint32_t v) { std::memcpy(b.data() + at, &v, 4); };
    std::memcpy(b.data(), "NSO0", 4);
    put(0xC, 7u << 3);
    const uint32_t sizes[] = {kText, kPart, kPart};
    for (uint32_t k = 0, at = 0x100; k < 3; at += sizes[k++]) {
        put(0x10 + 0x10 * k, at), put(0x14 + 0x10 * k, 0x1000 * k), put(0x18 + 0x10 * k, sizes[k]), put(0x60 + 4 * k, sizes[k]);
        const std::string part(sizes[k], char('a' + k));
        const auto hash = nx::gpu::sha256({reinterpret_cast<const uint8_t*>(part.data()), part.size()});
        std::memcpy(b.data() + 0xA0 + 0x20 * k, hash.data(), hash.size());
        b += part;
    }
    if (damage) b[damage] = char(b[damage] ^ 4);
    return b;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view how = argc > 1 ? argv[1] : "";
#if defined(_WIN32)
    _putenv_s("QILIN_NO_STOP_BOX", "1");
#else
    setenv("QILIN_NO_STOP_BOX", "1", 1);
#endif
    fs::path folder;
    if (const std::optional<int> answer = test::in_own_folder("toad_loader_test", argc, argv, folder)) return *answer;
    const auto put = [&](const char* name, const std::string& bytes) { std::ofstream(folder / name, std::ios::binary) << bytes; };
    put("main", file_of(0x100 + kText + 5));  // (its constants)
    if (how == "cut") put("sdk", file_of(0).substr(0, 0x100 + kText + 7));
    else if (how != "missing") put("sdk", file_of(0));

    nx::memory_init();
    const std::string log = qilin::utf8_path(folder / "test.log");
    nx::set_log_file(log);
    const nx::ModuleInfo main_module = module("main", nx::kModuleBase), sdk = module("sdk", nx::kModuleBase + 0x10000000);
    const nx::ModuleInfo* const both[] = {&main_module, &sdk};
    if (how == "again") {  // (the launcher's folder after the "left-out" run: the note, and no record of a build)
        fs::create_directories(folder / "game");
        put("build.log", "a build\n");
        put("built-with.txt", "a build\n");
        check(!nx::lift_full_waits(qilin::utf8_path(folder / "game")), "no note, nothing waits");
        check(nx::lift_full_next(qilin::utf8_path(folder / "game"), "main+900"), "noted, and the record is gone");
    }
    nx::load_modules(both, std::size(both), qilin::utf8_path(folder), qilin::utf8_path(folder / "game"));
    if (how == "left-out" || how == "middle") {  // (in the sealed table: as the game runs)
        fs::create_directories(folder / "game");
        put("built-with.txt", "a build\n");
        nx::seal_functions();
        static nx::CPU cpu{};
        cpu.x[30] = nx::kModuleBase + 0x14;
        nx::call(cpu, nx::kModuleBase + (how == "middle" ? 0x44 : 0x900));
    }
    if (!how.empty()) return 0;  // (it wasn't to get here: ctest looks for what the stop says)

    nx::flush_log();
    std::ifstream in(folder / "test.log", std::ios::binary);
    const std::string said(std::istreambuf_iterator<char>(in), {});
    check(said.find("main: its constants aren't what") != said.npos,
          "changed constants are named in the log");
    check(said.find("sdk: its") == said.npos && said.find("main: its variables") == said.npos, "what is whole isn't");

    static nx::CPU cpu{};
    const auto calls_right = [&] {
        for (const nx::ModuleInfo* m : both)
            for (size_t k = 0; k < std::size(kFuncs); ++k) {
                g_called = 0;
                nx::call(cpu, m->base + kFuncs[k].offset);
                if (g_called != int(k) + 1) return false;
                g_called = 0;
                nx::call_at(cpu, m->base + kFuncs[k].offset);
                if (g_called != int(k) + 1) return false;
            }
        return true;
    };
    // As the lifted code calls other modules' functions and the host's: looked up at the first call after the sealing.
    static uint64_t slots[2] = {both[1]->base + kFuncs[3].offset, nx::hle_address_or("loader_test_host", [](nx::CPU& c) {
        g_called = 40 + int(c.x[0]) + (std::string_view(nx::hle_current_name()) == "loader_test_host");
    })};
    static nx::Import imports[2] = {{reinterpret_cast<uint64_t>(&slots[0])}, {reinterpret_cast<uint64_t>(&slots[1])}};
    const auto imports_right = [&](bool kept) {
        for (int k = 0; k < 3; ++k) {
            g_called = 0;
            nx::call_import(cpu, imports[0]);
            if (g_called != 4 || (imports[0].fn != nullptr) != kept || imports[0].host) return false;
            cpu.x[0] = uint64_t(k);
            nx::call_import(cpu, imports[1]);
            if (g_called != 41 + k || imports[1].fn || (imports[1].host != nullptr) != kept) return false;
        }
        return true;
    };
    check(imports_right(false), "imports before the tables are sealed: looked up each time");
    check(calls_right(), "every function is found");
    nx::seal_functions();
    check(calls_right(), "and once the table is let go, those at odd places too");
    check(imports_right(true), "imports after it: kept");
    {
        // Memory by kind: 48 MB used of 64 looked at, and nothing said of what isn't used yet.
        constexpr size_t kMb = 1u << 20;
        const auto before = nx::plat::memory_kinds(0, 0);
        const uint64_t from = 0x10000000000;  // (of its own, as the game's ranges are: a kind counts what begins in the range)
        const bool have = nx::plat::reserve(from, 64 * kMb) && nx::plat::commit(from, 48 * kMb);
        check(!before.rest || have, "room for the pages");
        if (have) std::memset(reinterpret_cast<void*>(from), 1, 48 * kMb);
        const auto kinds = nx::plat::memory_kinds(from, from + 64 * kMb), all = nx::plat::memory_kinds(0, 0);
        check(!before.rest || (kinds.within >= 47 * kMb && kinds.within <= 65 * kMb), "the pages of a range");
        check(!before.rest || (all.within == 0 && all.rest >= before.rest + 40 * kMb && all.files > 0), "and by kind");
        if (have) nx::plat::release(from, 64 * kMb);
    }
    in.close();
    nx::set_log_file("");
    if (failures) return 1;
    std::puts("loader_test: ok");
    return 0;
}
