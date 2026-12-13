// Boot: read the game folder, map and link the recompiled modules (what rtld does), create the main thread and
// enter nn::init::Start(main thread handle, main module base, init, fini) as rtld's _start does.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <nx/runtime.h>

#include <qilin/command_line.hpp>
#include <qilin/path.hpp>
#include <qilin/rt/options.hpp>
#if TOAD_HAS_HOST
#include <qilin/host/paths.hpp>
#if defined(QILIN_IOS)
#include <SDL3/SDL_main.h>  // (main becomes SDL's, which starts UIKit)

#include <qilin/host/ios.hpp>
#endif

#include "host_loop.hpp"
#endif

#if TOAD_GAME
#include <nx/game/overrides.h>
#include <nx/fsr3_config.hpp>
#include "nvn/scene_capture.hpp"
#endif
#if TOAD_FONT
#include <nx/font/hle.h>
#endif
#if TOAD_AUDIO && TOAD_HAS_HOST
#include <nx/audio/hle.h>
#include <qilin/host/audio.hpp>
#endif

#include "guest_sched.h"
#include "kernel.h"
#include "platform.hpp"
#if defined(__APPLE__) && TARGET_OS_OSX
#include <mach-o/dyld.h>  // _NSGetExecutablePath
#include <unistd.h>       // execv
#endif
#include "process.hpp"

// The recompiled modules' tables (generated table.cpp).
extern const nx::ModuleInfo nx_module_main;
extern const nx::ModuleInfo nx_module_sdk;

namespace nx {

void set_log_file(const std::string& path);

Process& process() {
    static Process p;
    return p;
}

std::string read_layout(const std::string& game_dir, Process& out) {
    const std::filesystem::path dir = qilin::native_path(game_dir);
    std::ifstream f(dir / "layout.txt");
    if (!f)
        return "no layout.txt in " + game_dir +
               ": give --game the folder qilin extract wrote, or one with a layout.txt naming the extracted exefs and "
               "romfs (README, \"Playing\")";
    auto resolve = [&](const std::string& v) {
        std::filesystem::path p = qilin::native_path(v);
        return qilin::utf8_path(p.is_absolute() ? p : dir / p);
    };
    std::string line;
    int number = 0;
    while (std::getline(f, line)) {
        number++;
        if (number == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        const std::string prefix = "layout.txt line " + std::to_string(number) + ": ";
        if (line.find('\0') != std::string::npos) return prefix + "embedded NUL byte";
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return prefix + "no '='";
        auto trim = [](std::string s) {
            const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        };
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (key != "exefs" && key != "romfs" && !key.starts_with("aoc.")) continue;  // for other tools
        if (value.empty()) return prefix + "missing path for " + key;
        try {
            if (key == "exefs") {
                out.exefs = resolve(value);
            } else if (key == "romfs") {
                out.romfs = resolve(value);
            } else {
                std::string_view title = qilin::rt::trim_number(std::string_view(key).substr(4));
                if (title.starts_with("0x") || title.starts_with("0X")) title.remove_prefix(2);
                const auto id = qilin::rt::parse_integer<uint64_t>(title, 16);
                if (!id || *id == 0) return prefix + "bad title id";
                out.aoc[*id] = resolve(value);
            }
        } catch (const std::system_error& e) {
            return prefix + "cannot read path for " + key + " (" + e.code().message() + ")";
        }
    }
    if (!f.eof() || f.bad()) return "couldn't finish reading layout.txt in " + game_dir;
    if (out.exefs.empty()) return "layout.txt names no exefs";
    if (out.romfs.empty()) return "layout.txt names no romfs";
    std::error_code ec;
    for (const char* module : {"main", "sdk"})
        if (!std::filesystem::is_regular_file(qilin::native_path(out.exefs) / module, ec))
            return "no " + std::string(module) + " in " + out.exefs +
                   " (layout.txt's exefs): extract the 1.3.0 update's exefs there (README, \"Game files\")";
    if (!std::filesystem::is_directory(qilin::native_path(out.romfs), ec))
        return "no folder " + out.romfs + " (layout.txt's romfs): extract the 1.3.0 update's RomFS there (README)";
    return "";
}

// ---- system registers the recompiled code reads ---------------------------------------------------------------

uint64_t mrs(CPU& c, uint32_t sysreg) {
    switch (sysreg) {
        case 0xDF02:  // CNTVCT_EL0
        case 0xDF01: {  // CNTPCT_EL0
            const uint64_t tick = system_tick();
            if (KThread* t = self_thread()) sched::tick_read(*t);  // a replay: a loop reading it lets others run
            return tick;
        }
        case 0xDF00:  // CNTFRQ_EL0
            return 19200000;
        case 0xD807:  // DCZID_EL0: DC ZVA allowed, 64-byte blocks
            return 4;
        case 0xC000:  // MIDR_EL1 (Cortex-A57)
            return 0x411FD071;
        case 0xD801:  // CTR_EL0 (Cortex-A57: 64-byte lines, PIPT instruction cache)
            return 0x8444C004;
        default:
            log("mrs %#x at lr %s", sysreg, describe(c.x[30]).c_str());
            return 0;
    }
}

void msr(CPU& c, uint32_t sysreg, uint64_t value) {
    log("msr %#x = %llx at lr %s", sysreg, (unsigned long long)value, describe(c.x[30]).c_str());
}

// ---- module initializers --------------------------------------------------------------------------------------
// Each module's DT_INIT (at +0x30, see .dynamic) registers the module with the libc (__nnmusl_init_dso: TLS, unwind
// info) and runs its init_array, unless the registration reports 1: then the constructors are left to the loader.
// Registration needs the TLS allocator the program gives nn::os in nninitStartup, so rtld's initializer callback
// does nothing and the modules are initialized right before nnMain, SDK first.
constexpr uint64_t kDtInit = 0x30;

namespace {

const ModuleInfo& main_module() { return nx_module_main; }
const ModuleInfo& sdk_module() { return nx_module_sdk; }

void call_preserving(CPU& c, uint64_t target) {
    uint64_t saved[13];
    for (int r = 19; r <= 31; r++) saved[r - 19] = c.x[r];
    call(c, target);
    for (int r = 19; r <= 31; r++) c.x[r] = saved[r - 19];
}

int64_t adrp_offset(uint32_t w) {
    const uint64_t imm = uint64_t(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3));
    return int64_t(imm << 43) >> 31;  // sign-extended, << 12
}

// DT_INIT loads the word where it keeps __nnmusl_init_dso's result with `adrp xN, page` ... `ldr w8, [xN, #off]`
// in its first instructions. Follow the adrp targets until that load.
uint64_t init_status_addr(const ModuleInfo& m) {
    uint64_t page[32] = {};
    for (uint64_t pc = m.base + kDtInit; pc < m.base + kDtInit + 0x40; pc += 4) {
        const uint32_t w = ld<uint32_t>(pc);
        if ((w & 0x9F000000) == 0x90000000)  // adrp
            page[w & 31] = (pc & ~0xFFFull) + uint64_t(adrp_offset(w));
        else if ((w & 0xFFC0001F) == 0xB9400008 && page[(w >> 5) & 31])  // ldr w8, [xN, #imm]
            return page[(w >> 5) & 31] + ((w >> 10) & 0xFFF) * 4;
    }
    fatal("%s: DT_INIT does not load its init status as expected", m.name);
}

// DT_INIT hands __nnmusl_init_dso the module's layout: consecutive GOT slots it loads with adrp + ldr. Slots 13
// and 14 are the start and end of the module's .tdata. False when the pattern is not there.
bool tdata_range(const ModuleInfo& m, uint64_t& start, uint64_t& end) {
    uint64_t page[32] = {}, lo = ~0ull, hi = 0;
    for (uint64_t pc = m.base + kDtInit; pc < m.base + kDtInit + 0x100; pc += 4) {
        const uint32_t w = ld<uint32_t>(pc);
        if ((w & 0x9F000000) == 0x90000000) {  // adrp
            page[w & 31] = (pc & ~0xFFFull) + uint64_t(adrp_offset(w));
        } else if ((w & 0xFFC00000) == 0xF9400000 && page[(w >> 5) & 31]) {  // ldr xT, [xN, #imm]
            const uint64_t slot = page[(w >> 5) & 31] + ((w >> 10) & 0xFFF) * 8;
            lo = std::min(lo, slot), hi = std::max(hi, slot);
        }
    }
    if (hi < lo || (hi - lo) / 8 + 1 < 15) return false;
    start = ld<uint64_t>(lo + 13 * 8), end = ld<uint64_t>(lo + 14 * 8);
    return start <= end && end - start <= 0x1000 && start >= m.base && end <= m.base + 0x10000000;
}

void init_module(CPU& c, const ModuleInfo& m) {
    call_preserving(c, m.base + kDtInit);
    const uint32_t status = ld<uint32_t>(init_status_addr(m));
    if (status == 1)
        for (size_t k = 0; k < m.init_count; k++)
            if (m.init_array[k]) call_preserving(c, m.base + m.init_array[k]);
    log("%s constructors: %zu", m.name, status == 1 ? m.init_count : size_t(0));
}

void rtld_init(CPU&) {}
void rtld_fini(CPU&) {}

// nnMain, as nn::init::Start calls it: the constructors need the program's allocator, which nninitStartup has set
// up by now, so they run here, right before the game's own nnMain.
void nn_main(CPU& c) {
    init_module(c, sdk_module());
    init_module(c, main_module());
    uint64_t real = 0;
    for (size_t k = 0; k < main_module().symbol_count; k++) {
        const Symbol& s = main_module().symbols[k];
        if (!s.imported && std::strcmp(s.name, "nnMain") == 0) real = main_module().base + s.value;
    }
    if (!real) fatal("main has no nnMain");
    log("entering nnMain");
    call(c, real);
}

// longjmp(buf, val): unwinds the host stack to the recompiled function that called setjmp on buf.
void long_jmp(CPU& c) { throw LongJmp{c.x[0], uint32_t(c.x[1])}; }

void process_return(CPU&) {
    log("nn::init::Start returned");
    flush_log();
    plat::exit_process(0);
}

NX_HLE("nnMain", nn_main);
NX_HLE("longjmp", long_jmp);
NX_HLE("_longjmp", long_jmp);
NX_HLE("__rtld_init", rtld_init);
NX_HLE("__rtld_fini", rtld_fini);
NX_HLE("__process_return", process_return);

void boot(void*) {
    plat::set_thread_name("game");  // the guest's main thread (its other threads are g<id>): named for profilers
    kernel_init();
    const ModuleInfo* mods[] = {&main_module(), &sdk_module()};
    load_modules(mods, std::size(mods), process().exefs);
#if TOAD_GAME
    // The engine's sites (runtime/game): in the dispatch table before any of the game's code runs.
    game::install_hooks();
    const Fsr3Config fsr = fsr3_config();
    if (fsr.enabled() || fsr.trace) game::set_scene_capture(nvn::capture_scene);
#endif

    uint64_t tdata = 0, tdata_end = 0;
    if (tdata_range(main_module(), tdata, tdata_end) && tdata_end > tdata) {
        set_tls_template(tdata, tdata_end);
        log("main .tdata: %llu bytes", (unsigned long long)(tdata_end - tdata));
    }
    const uint32_t main_thread = create_main_thread(process().main_stack_size);
    CPU& c = current_cpu();
    c.x[0] = main_thread;
    c.x[1] = main_module().base;
    const uint64_t start = find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) fatal("nn::init::Start not found");
    c.x[2] = hle_address("__rtld_init");
    c.x[3] = hle_address("__rtld_fini");
    c.x[30] = hle_address("__process_return");
    log("entering nn::init::Start at %s", describe(start).c_str());
    call(c, start);
    process_return(c);
}

// A host fault inside the guest's code: what the guest was doing, as far as its registers in memory tell.
void on_fault(uint64_t address, uint64_t host_pc) {
    log("FAULT: access to %llx at host pc %llx", (unsigned long long)address, (unsigned long long)host_pc);
    if (KThread* t = self_thread()) {
        const CPU& c = t->ctx;
        log("  guest thread %llx, lr %s, sp %llx", (unsigned long long)t->id, describe(c.x[30]).c_str(),
            (unsigned long long)c.x[31]);
        for (int k = 0; k < 32; k += 4)
            log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k],
                (unsigned long long)c.x[k + 1], (unsigned long long)c.x[k + 2], (unsigned long long)c.x[k + 3]);
        backtrace(t->ctx);
    }
    flush_log();
    plat::exit_process(3);
}

}  // namespace

void kernel_init() { plat::set_fault_handler(on_fault); }

}  // namespace nx

#if defined(QILIN_IOS) && TOAD_HAS_HOST
namespace {
// The game on iPadOS: the one folder in the app's Documents with an exefs (the player copies the extracted game
// there). Empty, with `problem` saying why, when there is none or more than one.
std::string find_ios_game(std::string& problem) {
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(qilin::host::ios::documents(), ec))
        if (e.is_directory(ec) && e.path().filename() != "qilin" && std::filesystem::is_directory(e.path() / "exefs", ec))
            found.push_back(e.path());
    if (found.size() == 1) return qilin::utf8_path(found[0]);
    problem = found.empty() ? "no game folder in Documents: copy the extracted game (exefs, romfs) there"
                            : "more than one game folder in Documents: keep one";
    return {};
}
}  // namespace
#endif

static int game_main(int argc, char** argv) {
    const qilin::CommandLine args(argc, argv);
    std::string game;
    [[maybe_unused]] bool headless = false;
    for (int k = 1; k < args.count(); k++) {
        const std::string a(args.values()[k]);
        if (a == "--game" && k + 1 < args.count()) game = args.values()[++k];
        else if (a == "--trace") nx::g_trace = true;
        else if (a == "--headless") headless = true;
    }
    if (const char* t = std::getenv("TOAD_TRACE"); t && *t == '1') nx::g_trace = true;
#if defined(QILIN_IOS) && TOAD_HAS_HOST
    while (game.empty()) {  // (the player may copy the game in while the message waits)
        std::string problem;
        game = find_ios_game(problem);
        if (!game.empty()) break;
        if (qilin::host::ios::self_test()) {
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: no game: %s\n", problem.c_str());
            qilin::host::ios::self_test_display();
        }
        if (!qilin::host::ios::ask("Captain Toad: Treasure Tracker", problem.c_str(), "Check again", "Quit")) return 1;
    }
#endif
    if (game.empty()) {
        std::fprintf(stderr, "usage: captaintoad --game <folder with layout.txt> [--trace] [--headless]\n");
        return 2;
    }
    nx::Process& p = nx::process();
    if (std::string err = nx::read_layout(game, p); !err.empty()) {
        std::fprintf(stderr, "captaintoad: %s\n", err.c_str());
        return 2;
    }
#if TOAD_HAS_HOST
    qilin::host::set_app("captaintoad", "Captain Toad: Treasure Tracker");
    p.data = qilin::utf8_path(qilin::host::user_folder());
#else
    const char* env = std::getenv("TOAD_SAVE_DIR");
    p.data = env && *env ? env : qilin::utf8_path(std::filesystem::current_path() / "captaintoad-data");
    std::error_code ec;
    std::filesystem::create_directories(qilin::native_path(p.data), ec);
#endif
    nx::set_log_file(p.data + "/captaintoad.log");
#if TOAD_FONT
    // The system fonts nn::pl shares: the player's own, put in the data folder (runtime/font).
    nx::font::set_font_dirs({qilin::native_path(p.data) / "fonts"});
#endif
    nx::log("game: exefs %s, romfs %s, %zu add-on content, data %s", p.exefs.c_str(), p.romfs.c_str(), p.aoc.size(),
            p.data.c_str());
    {
        // The shader pack is made beside the exefs (nvn_program.cpp opens it there): without it nothing is drawn.
        std::filesystem::path exefs = qilin::native_path(p.exefs);
        if (!exefs.has_filename()) exefs = exefs.parent_path();
        const std::filesystem::path pack = exefs.parent_path() / "shaders.pack";
        std::error_code pack_ec;
        if (!std::filesystem::is_regular_file(pack, pack_ec)) {
            std::fprintf(stderr,
                         "captaintoad: no shader pack at %s: the game runs but draws nothing. Make it with "
                         "tools/gpu/build_shader_cache.py (README, \"Shader pack\").\n",
                         qilin::utf8_path(pack).c_str());
        }
    }
    // The guest runs on a thread of its own with a large stack: recompiled calls nest as deeply as the game's.
    const auto start = [] { nx::plat::start_thread(nx::boot, nullptr, 256ull << 20); };
#if TOAD_HAS_HOST
    std::vector<std::string> host_args;
    for (int k = 1; k < args.count(); k++) host_args.emplace_back(args.values()[k]);
    // TOAD_WINDOW=<w>x<h>: the window's size in pixels (a headless run's pictures are this size too).
    unsigned window_w = 0, window_h = 0;
    if (const char* size = std::getenv("TOAD_WINDOW"); size && std::sscanf(size, "%ux%u", &window_w, &window_h) != 2)
        window_w = window_h = 0;
    nx::host_loop({.headless = headless, .width = window_w, .height = window_h, .data = p.data, .args = host_args,
                   .start = start});
#else
    start();
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
#endif
    return 0;
}

#if defined(__APPLE__) && TARGET_OS_OSX
// macOS 26's malloc reserves a 12 GiB range at a random place before main (nx/runtime.h): should it cover one of the
// guest's ranges, the game starts again (exec: the same process, a fresh address space) up to kReserveAttempts times,
// each start drawing a new place, and only then stops with memory_init's message. No documented setting turns that
// reservation off.
constexpr int kReserveAttempts = 5;

static void reserve_or_restart(char** argv) {
    char problem[160];
    if (nx::memory_try_init(problem, sizeof problem)) return;
    const int attempt = std::max(1, qilin::rt::env_integer<int>("TOAD_RESERVE_ATTEMPT").value_or(1));
    if (attempt >= kReserveAttempts) nx::fatal("%s (after %d starts)", problem, attempt);
    std::fprintf(stderr, "memory: %s; starting again (start %d of %d): the system's own memory was there\n", problem,
                 attempt + 1, kReserveAttempts);
    std::fflush(stderr);
    char next[16];
    std::snprintf(next, sizeof next, "%d", attempt + 1);
    if (setenv("TOAD_RESERVE_ATTEMPT", next, 1) != 0)
        nx::fatal("%s (cannot record the next restart attempt)", problem);
    char path[4096];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) == 0) execv(path, argv);
    nx::fatal("%s (and starting again failed)", problem);
}
#endif

#if defined(__ANDROID__)
#include <SDL3/SDL_main.h>
#endif

int main(int argc, char** argv) {
#if defined(QILIN_IOS) && TOAD_HAS_HOST
    // The self test logs what the system had mapped in the guest's 39 bits before the reservations (macOS 26's malloc
    // reserves large ranges at random places there: nx/runtime.h); the log opens only after memory_init.
    const char* self_test = std::getenv("QILIN_IOS_SELFTEST");
    const std::string before =
        self_test && *self_test == '1' ? nx::plat::mappings(0x100000000, 0x8000000000) : std::string();
#endif
    // The guest's fixed address ranges first, before the host's libraries and threads take addresses of their own.
#if defined(__APPLE__) && TARGET_OS_OSX
    reserve_or_restart(argv);
#else
    nx::memory_init();
#endif
#if defined(QILIN_IOS) && TOAD_HAS_HOST
    // The data folder (Documents/qilin/<game>) holds the log; the main thread's 1 MB stack is too small for the
    // host's loop, so the rest runs on a stack of its own.
    qilin::host::set_app("captaintoad", "Captain Toad: Treasure Tracker");
    qilin::host::ios::start("log.txt", "log-old.txt");
    if (self_test && *self_test == '1')
        std::fprintf(stderr, "QILIN_IOS_SELFTEST: mapped before the guest's ranges:\n%s", before.c_str());
    struct Args {
        int argc;
        char** argv;
    } a{argc, argv};
    return qilin::host::ios::run_on_big_stack(
        [](void* p) {
            auto* x = static_cast<Args*>(p);
            return game_main(x->argc, x->argv);
        },
        &a, 64u << 20);
#else
    return game_main(argc, argv);
#endif
}
