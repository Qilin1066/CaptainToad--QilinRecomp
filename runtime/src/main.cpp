// Boot: read the game folder, map and link the recompiled modules (what rtld does), create the main thread and
// enter nn::init::Start(main thread handle, main module base, init, fini) as rtld's _start does.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <nx/runtime.h>

#include <qilin/command_line.hpp>
#include <qilin/host/crash_report.hpp>
#include <qilin/host/start_again.hpp>
#include <qilin/host/short_memory.hpp>
#include <qilin/host/writes_under_way.hpp>
#include <qilin/path.hpp>
#include <qilin/rt/fault_text.hpp>
#include <qilin/rt/file.hpp>
#include <qilin/rt/options.hpp>
#include <qilin/rt/report.hpp>
#include <qilin/rt/text.hpp>
#include "layout_inventory.hpp"
#if TOAD_HAS_HOST
#include <qilin/host/audio.hpp>
#include <qilin/host/display.hpp>
#include <qilin/host/paths.hpp>
#include <qilin/host/vulkan.hpp>  // set_fatal_handler
#if defined(QILIN_IOS)
#include <SDL3/SDL_main.h>  // (main becomes SDL's, which starts UIKit)

#include <qilin/host/ios.hpp>
#endif

#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_keyboard.h>

#include "host_loop.hpp"
#endif

#if TOAD_GAME
#include <nx/game/overrides.h>
#include <nx/fsr3_config.hpp>
#include "nvn/scene_capture.hpp"
#endif
#include "nvn/nvn.hpp"
#if TOAD_GPU
#include <nx/gpu/shader.hpp>
#endif
#if TOAD_RENDER
#include <nx/render/pipelines.hpp>
#endif
#if TOAD_REPLAY
#include <nx/replay/script.hpp>
#if TOAD_HAS_HOST
#include <nx/replay/replay.hpp>
#endif
#endif
#if TOAD_SAVE
#include <nx/save/commit.hpp>
#include <nx/save/import.hpp>
#include <nx/save/players.hpp>
#endif
#if TOAD_SETTINGS
#include <nx/settings/settings.hpp>
#include <qilin/host/settings_storage.hpp>
#endif
#if TOAD_FONT
#include <nx/font/hle.h>
#include <nx/font/shared_font.h>
#endif
#if TOAD_AUDIO
#include <nx/audio/hle.h>
#endif

#include "before_end.hpp"
#include "guest_sched.h"
#include "kernel.h"
#include "nso_image.hpp"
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
bool fs_hold_for_exit(int ms);  // hle_fs.cpp
void fs_read_ahead();
const char* fs_last_files();
#if !defined(_WIN32)
const char* fault_log_path();
void flush_log_for_fault();  // loader.cpp
#endif

Process& process() {
    static Process p;
    return p;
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

// The game's own end (svcExitProcess, nn::init::Start returning), before exit_process: what the window's close
// does on its way out (host_loop.cpp), which this path used to skip, losing the pipelines made since the last save
// and cutting short a save being committed.
void guest_exit_cleanup() {
#if TOAD_AUDIO
    audio::hle::finish_capture();
#endif
    if (!fs_hold_for_exit(3000)) log("exit: a file call of the game's was still going after 3 s: leaving without it");
#if TOAD_RENDER
    render::save_pipelines();
#endif
}

void process_return(CPU&) {
    log("nn::init::Start returned");
    flush_log();
    plat::exit_guest();
}

NX_HLE("nnMain", nn_main);
NX_HLE("longjmp", long_jmp);
NX_HLE("_longjmp", long_jmp);
NX_HLE("__rtld_init", rtld_init);
NX_HLE("__rtld_fini", rtld_fini);
NX_HLE("__process_return", process_return);

void load_the_modules() {
    const ModuleInfo* mods[] = {&main_module(), &sdk_module()};
    load_modules(mods, std::size(mods), process().exefs, process().game);
    // (Here, not before the window: nine folders to look into are nine waits for a slow disk.)
    if (const std::string problem = romfs_problem(process().romfs); !problem.empty()) fatal("%s", problem.c_str());
}

// What the game needs before its first instruction and at its first picture, read while the window and the graphics
// device are made: some 0.1 s of the start, and far more from a disk that has to be asked for it.
std::thread* g_loading = nullptr;  // (never destroyed: a start that fails ends the program while it runs)
void prepare() {
    kernel_init();
    fs_read_ahead();
    try {
        g_loading = new std::thread([] {
            plat::set_thread_name("modules");
            load_the_modules();
            nvn::preload_shaders();  // (after them, not beside them: the same disk)
        });
    } catch (const std::system_error&) {  // (no thread to be had: boot does it)
    }
#if TOAD_FONT
    font::read_ahead();
#endif
}

void boot(void*) {
    plat::set_thread_name("game");  // the guest's main thread (its other threads are g<id>): named for profilers
    plat::game_thread();
    kernel_init();
    if (g_loading) g_loading->join();
    else load_the_modules();
#if TOAD_GAME
    // The engine's sites (runtime/game): in the dispatch table before any of the game's code runs.
    game::set_viewport_fit(nvn::fit_viewports);
    game::install_hooks();
    const Fsr3Config fsr = fsr3_config();
    if (fsr.enabled() || fsr.trace) game::set_scene_capture(nvn::capture_scene);
#endif
    seal_functions();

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

constexpr const char* kTitle = "Captain Toad: Treasure Tracker";

// A crash (platform.hpp's FaultFn): what it was, and what the guest was doing, as far as its registers in memory tell.
void on_fault(const char* what) {
#if defined(_WIN32)
    log("FAULT: %s", what);
    flush_log();
    if (const char* callers = qilin::host::crash_callers(); *callers) log("  called from %s", callers);
    if (const char* line = qilin::rt::build()) log("  build: %s", line);
    if (const char* files = fs_last_files(); *files) log("  the game's files opened last: %s", files);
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
    before_end();
    qilin::host::settle_writes();  // (a save or the settings another thread is writing: two seconds at most)
    if (qilin::rt::env_switch("TOAD_CRASH_DUMP"))
        log("  a dump of every thread: %s", qilin::host::write_crash_dump((process().data + "/captaintoad.dmp").c_str())
                                                 ? "captaintoad.dmp in the data folder" : "couldn't be written");
    flush_log();
    static char box[1400];
    std::snprintf(box, sizeof box, "The game crashed: %s.\n\nThe log, captaintoad.log in the data folder, has more.%s", what,
                  out_of_memory_advice());
    qilin::host::show_stop_reason(kTitle, box);
    plat::exit_process(3);
#else
    qilin::rt::FaultText text;
    text.append("FAULT: ");
    text.append(what);
    text.append("\n");
    if (const char* line = qilin::rt::build()) {
        text.append("  build: ");
        text.append(line);
        text.append("\n");
    }
    if (const char* files = fs_last_files(); *files) {
        text.append("  the game's files opened last: ");
        text.append(files);
        text.append("\n");
    }
    if (const KThread* t = self_thread()) {
        text.append("  guest thread 0x");
        text.hex(t->id);
        text.append("\n");
        for (unsigned reg = 0; reg < 32; ++reg) {
            if (reg % 4 == 0) text.append("  ");
            const char label[] = {'x', char('0' + reg / 10), char('0' + reg % 10), '='};
            text.append(std::string_view(label, sizeof label));
            text.hex(t->ctx.x[reg], 16);
            text.append(reg % 4 == 3 ? "\n" : " ");
        }
    }
    flush_log_for_fault();  // the lines queued before the fault, first
    qilin::rt::write_fault_text(text.view(), fault_log_path());
    before_end(true);
    qilin::host::settle_writes();  // (a save or the settings another thread is writing: two seconds at most)
    // (Last: with the stack broken too, looking for the callers may be what ends the program.)
    if (const char* callers = qilin::host::crash_callers(); *callers) {
        qilin::rt::FaultText called;
        called.append("  called from "), called.append(callers), called.append("\n");
        qilin::rt::write_fault_text(called.view(), fault_log_path());
    }
    std::_Exit(3);
#endif
}

}  // namespace

void kernel_init() { plat::set_fault_handler(on_fault); }

// An error nothing caught (a C++ exception out of a host function, std::terminate): said in the log with the build,
// as a fault is, instead of the C library's abort, which left nothing in captaintoad.log (on Windows a bare "abnormal
// program termination" a player launching from the launcher never sees).
[[noreturn]] static void on_terminate() {
    const char* what = "an error nothing caught (std::terminate)";
    char exception[1024];
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            std::snprintf(exception, sizeof exception, "an exception nothing caught: %s", x.what());
            what = exception;
        } catch (const LongJmp&) {
            what = "a longjmp with no setjmp to return to";
        } catch (...) {
            what = "an exception nothing caught";
        }
    }
    log("FATAL: %s", what);
    if (KThread* t = self_thread()) log("  guest thread %llx, lr %s", (unsigned long long)t->id, describe(t->ctx.x[30]).c_str());
    if (const char* line = qilin::rt::build()) log("  build: %s", line);
    flush_log();
    before_end();
    qilin::host::settle_writes();  // (a save or the settings another thread is writing: two seconds at most)
    static char box[1400];
    std::snprintf(box, sizeof box, "The game stopped: %s.\n\nThe log, captaintoad.log in the data folder, has more.%s", what,
                  out_of_memory_advice());
    qilin::host::show_stop_reason(kTitle, box);
    plat::exit_process(70);
}

}  // namespace nx

static bool is_help_option(std::string_view arg) {
    return arg == "--help" || arg == "-h" || arg == "-?" || arg == "/?";
}

#if TOAD_HAS_HOST
static std::optional<std::array<unsigned, 2>> parse_window_size(std::string_view text) {
    const size_t separator = text.find_first_of("xX");
    if (separator == text.npos) return std::nullopt;
    const auto width = qilin::rt::parse_integer<unsigned>(text.substr(0, separator));
    const auto height = qilin::rt::parse_integer<unsigned>(text.substr(separator + 1));
    if (!width || !height || *width < 64 || *height < 64 || *width > 16384 || *height > 16384)
        return std::nullopt;
    return std::array{*width, *height};
}
#endif

static std::optional<std::string_view> launch_value(const qilin::CommandLine& args, int& index, std::string_view option) {
    const std::string_view arg = args.values()[index];
    if (arg == option) {
        const std::string_view next = index + 1 < args.count() ? args.values()[index + 1] : "";
        if (next.empty() || next.starts_with('-') || next == "/?") return std::string_view{};
        ++index;
        return next;
    }
    if (arg.starts_with(option) && arg.substr(option.size()).starts_with('=')) return arg.substr(option.size() + 1);
    return std::nullopt;
}

static void print_usage(FILE* to, bool game_without_folder) {
    std::fprintf(to, "%s\n", qilin::rt::build());  // (the build first, as in the log)
    if (game_without_folder) std::fprintf(to, "--game needs the game folder after it\n");
    std::fprintf(to,
                 "usage: captaintoad --game <folder with layout.txt> [--trace] [--headless]\n"
#if !defined(QILIN_IOS)
                 "  --data-dir <folder> selects the data folder for this run.\n"
                 "  --print-data-folder [--data-dir <folder>] [--json] resolves that folder without creating it.\n"
#endif
                 "  for this run only: --fullscreen | --windowed, --docked | --handheld, --fps <30|60|120|144|240|"
                 "unlocked>,\n"
                 "  --interpolate | --no-interpolate, --aspect <16:9|16:10|21:9|32:9|auto|window>, --scale <percent>,\n"
                 "  --volume <0-100>, --stereo | --surround | --channels <2|6>, --hud <edges|centre>, --shadows <100|200|400>,\n"
                 "  --language <auto|en-US|en-GB|fr|fr-CA|de|it|es|es-419|nl|pt|pt-BR|ru|ko|zh-Hans|zh-Hant|ja>\n"
#if TOAD_HAS_HOST
                 "  --window-size <width>x<height> sets the window or headless capture size.\n"
                 "  --list-devices <gpu|monitor|sound|controller> [--json] lists connected devices.\n"
                 "    --require <name>, --require-driver <name>, --require-capability <name>\n"
                 "    --require-rate <Hz> and --require-channels <count> check sound output formats.\n"
#endif
#if TOAD_HAS_HOST && TOAD_SETTINGS_APPLY
                 "  --monitor <name|auto>, --gpu <name|auto>, --sound-device <name|auto> select devices for this run.\n"
                 "  --vsync | --no-vsync, --pause-unfocused | --no-pause-unfocused, --sound-latency <10-200>\n"
                 "  --set <name>=<value>: any setting of the settings file, for this run\n"
                 "  --bindings <file or folder> chooses keyboard and controller bindings for this run.\n"
#endif
#if TOAD_HAS_HOST && TOAD_REPLAY
                 "  --replay <script|1> [--replay-frames <count>] [--picture-hashes <file>] [--shots <folder>]\n"
                 "  --hash-frames <frames> and --shot-frames <frames> select what to capture.\n"
                 "  --shot-index <on|off> records screenshot metadata in the capture folder.\n"
                 "  --shot-limit <count> and --shot-byte-limit <bytes> bound screenshot writes (0 for unlimited).\n"
#endif
#if TOAD_SAVE
                 "  --player <1 to 8> plays that player's save for one run (added in the settings; TOAD_PLAYER too).\n"
#endif
#if TOAD_AUDIO
                 "  --audio-capture <file.wav> records the final audio mix.\n"
#endif
#if TOAD_HAS_HOST && TOAD_RENDER
                 "  --gpu-timing <file.csv|on|off> controls renderer timing.\n"
                 "  --screenshot-dir <folder> sets where F9 saves pictures.\n"
                 "  --check-pipeline-file <file> [--json] checks a cache file or pipeline journal.\n"
                 "  --check-pipeline-manifest <file> [--shader-pack <file>] [--json]\n"
                 "  --merge-pipeline-manifests <new-file> <input>... [--json]\n"
#endif
                 "  --check-layout <folder> [--check-modules] [--check-add-ons] [--require-shaders] [--json]\n"
                 "    --inventory lists file totals. --require-resource <RomFS path> checks a specific file.\n"
#if TOAD_GPU
                 "  --check-shader-pack <file> [--records] [--json] checks a shader pack without opening Vulkan.\n"
#endif
#if TOAD_REPLAY
                 "  --check-replay <script> [--json] checks a replay script without starting the game.\n"
#endif
#if TOAD_SETTINGS
                 "  --check-settings <file or folder> [--json] validates settings without rewriting them.\n"
                 "  --normalize-settings <source> <new-file> [--recover] [--json] writes a current-format copy.\n"
                 "  --merge-settings <base> <new-file> --patch <file> [--patch <file> ...] [--dry-run] [--json]\n"
                 "  --export-bindings <source> <new-file> [--recover] [--json] exports only mappings.\n"
                 "  --compare-settings <left> <right> [--section <name>] [--json] compares loaded values.\n"
                 "  --list-controls [--settings <file or folder>] [--unbound] [--require <control>] [--json]\n"
                 "    --search <words>, --kind <key|pad>, --input <key:name|pad:name>, --shared, --reject-shared\n"
                 "  --show-settings [--settings <file or folder>] [--section <name>] [--changed] [--no-env] [--json|--ini]\n"
                 "    Add -- followed by runtime settings options to preview them.\n"
#endif
#if TOAD_SETTINGS && TOAD_SAVE
                 "  --profile-status <folder> [--json] checks a data profile's settings, save and import queue.\n"
#endif
#if TOAD_SAVE
                 "  --check-save <file or folder> [--json] checks a save without importing it.\n"
                 "  --compare-saves <file or folder> <file or folder> [--details <ranges>] [--json]\n"
                 "  --queue-save <file> --data-dir <folder> [--if-empty] [--json] queues a save for the next start.\n"
                 "  --save-queue-status --data-dir <folder> [--details] [--json] inspects the queue.\n"
                 "  --cancel-queued-save --data-dir <folder> [--json] clears the queue.\n"
                 "  --backup-save --data-dir <folder> [--label <text>] [--json] copies the current save.\n"
                 "  --export-save <file> --data-dir <folder> [--json] copies a validated save to a new file.\n"
                 "  --list-save-backups --data-dir <folder> [--json] lists the saved copies.\n"
                 "  --restore-save-backup <latest|name|label> --data-dir <folder> [--if-empty] [--json]\n"
#endif
                 "  --version prints the build. See README, \"Playing\".\n");
}

#if TOAD_REPLAY || TOAD_SAVE || TOAD_HAS_HOST || TOAD_SETTINGS
struct InspectionArgs {
    std::string_view value;
    bool json = false;
    bool valid = true;
};

static InspectionArgs inspection_args(const qilin::CommandLine& args, std::string_view option) {
    InspectionArgs parsed;
    const std::string_view first = args.values()[1];
    bool value_given = first.size() > option.size();
    if (value_given) parsed.value = first.substr(option.size() + 1);
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view arg = args.values()[i];
        if (arg == "--json") {
            if (parsed.json) parsed.valid = false;
            parsed.json = true;
        } else if (!value_given) {
            parsed.value = arg;
            value_given = true;
        } else {
            parsed.valid = false;
        }
    }
    parsed.valid &= !parsed.value.empty();
    return parsed;
}
#endif

static bool wants_json(const qilin::CommandLine& args) {
    for (int i = 2; i < args.count(); ++i)
        if (std::string_view(args.values()[i]) == "--json") return true;
    return false;
}

static std::string json_quote(std::string_view value);

#if TOAD_REPLAY || TOAD_SAVE || TOAD_SETTINGS || TOAD_GPU || !defined(QILIN_IOS)
static int inspection_error(bool json, std::string_view message) {
    if (json) std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(message).c_str());
    else std::fprintf(stderr, "%.*s\n", int(message.size()), message.data());
    return 2;
}
#endif

#if !TOAD_HAS_HOST
static qilin::rt::DataFolderChoice locate_headless_folder(std::filesystem::path argument, std::error_code& error) {
    return qilin::rt::resolve_data_folder(std::move(argument), [] { return std::filesystem::path("captaintoad-data"); }, error);
}
#endif

#if !defined(QILIN_IOS)
static int print_data_folder_command(const qilin::CommandLine& args) {
    constexpr std::string_view usage = "usage: captaintoad --print-data-folder [--data-dir <folder>] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false;
    std::filesystem::path folder;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view arg = args.values()[i];
        if (arg == "--json" && !json_seen) json_seen = true;
        else if (const auto value = launch_value(args, i, "--data-dir"); value && !value->empty() && folder.empty())
            folder = qilin::native_path(*value);
        else return inspection_error(json, usage);
    }
    std::error_code ec;
#if TOAD_HAS_HOST
    qilin::host::set_app("captaintoad", "Captain Toad: Treasure Tracker");
    const auto selection = qilin::host::locate_user_folder(std::move(folder), ec);
#else
    const auto selection = locate_headless_folder(std::move(folder), ec);
#endif
    if (ec) return inspection_error(json, "cannot resolve the data folder (" + ec.message() + ")");
    const auto status = std::filesystem::status(selection.path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory)
        return inspection_error(json, "cannot inspect the data folder (" + ec.message() + ")");
    const bool exists = std::filesystem::exists(status);
    const bool is_folder = std::filesystem::is_directory(status);
    const auto path = qilin::utf8_path(selection.path);
    if (json) {
        using Source = qilin::rt::DataFolderSource;
#if TOAD_HAS_HOST
        const char* source = "platform_default";
#else
        const char* source = "working_directory";
#endif
        switch (selection.source) {
        case Source::argument: source = "--data-dir"; break;
        case Source::toad_environment: source = "TOAD_SAVE_DIR"; break;
        case Source::launcher_environment: source = "QILIN_SAVE_DIR"; break;
        case Source::fallback: break;
        }
        std::printf("{\"ok\":%s,\"path\":%s,\"source\":\"%s\",\"exists\":%s,\"directory\":%s,"
                    "\"files\":{\"settings\":%s,\"save\":%s,\"log\":%s,\"screenshots\":%s,\"pipelines\":%s}}\n",
                    !exists || is_folder ? "true" : "false", json_quote(path).c_str(), source,
                    exists ? "true" : "false", is_folder ? "true" : "false",
                    json_quote(qilin::utf8_path(selection.path / "captaintoad.ini")).c_str(),
                    json_quote(qilin::utf8_path(selection.path / "save" / "GameData.bin")).c_str(),
                    json_quote(qilin::utf8_path(selection.path / "captaintoad.log")).c_str(),
                    json_quote(qilin::utf8_path(selection.path / "screenshots")).c_str(),
                    json_quote(qilin::utf8_path(selection.path / "pipelines")).c_str());
    } else if (exists && !is_folder) {
        return inspection_error(false, "expected a data folder at " + path);
    } else {
        std::puts(path.c_str());
    }
    return exists && !is_folder ? 2 : 0;
}
#endif

#if TOAD_RENDER
static int check_pipeline_file_command(const qilin::CommandLine& args) {
    const auto [requested, json, valid] = inspection_args(args, "--check-pipeline-file");
    if (!valid) return inspection_error(json, "usage: captaintoad --check-pipeline-file <file> [--json]");
    const auto path = qilin::native_path(requested);
    const auto info = nx::render::inspect_pipeline_file(path);
    using Kind = nx::render::PipelineFileInfo::Kind;
    using Status = nx::render::PipelineFileInfo::Status;
    const char* kind = info.kind == Kind::driver_cache ? "driver_cache" : info.kind == Kind::journal ? "journal" : "unknown";
    const char* status = "valid";
    switch (info.status) {
    case Status::valid: break;
    case Status::unreadable: status = "unreadable"; break;
    case Status::old_version: status = "old_version"; break;
    case Status::damaged: status = "damaged"; break;
    }
    if (json) {
        std::printf("{\"ok\":%s,\"path\":%s,\"kind\":\"%s\",\"status\":\"%s\",\"version\":%u,"
                    "\"stored_bytes\":%llu,\"valid_bytes\":%llu,\"payload_bytes\":%llu",
                    info.status == Status::valid ? "true" : "false", json_quote(qilin::utf8_path(path)).c_str(), kind, status,
                    info.version, static_cast<unsigned long long>(info.stored_bytes),
                    static_cast<unsigned long long>(info.valid_bytes), static_cast<unsigned long long>(info.payload_bytes));
        if (info.kind == Kind::driver_cache) {
            std::printf(",\"vendor_id\":%u,\"device_id\":%u,\"driver_version\":%u",
                        info.vendor, info.device, info.driver_version);
        } else if (info.kind == Kind::journal) {
            std::printf(",\"dynamic_caps\":%u,\"valid_records\":%llu,\"rejected_records\":%llu", info.dynamic_caps,
                        static_cast<unsigned long long>(info.valid_records), static_cast<unsigned long long>(info.rejected_records));
        }
        std::puts("}");
    } else {
        std::printf("%s: %s, %s (%llu bytes)\n", qilin::utf8_path(path).c_str(), kind, status,
                    static_cast<unsigned long long>(info.stored_bytes));
        if (info.kind == Kind::journal)
            std::printf("  %llu valid records, %llu rejected; valid prefix %llu bytes\n",
                        static_cast<unsigned long long>(info.valid_records), static_cast<unsigned long long>(info.rejected_records),
                        static_cast<unsigned long long>(info.valid_bytes));
    }
    return info.status == Status::valid ? 0 : 2;
}

static int report_pipeline_manifest(const std::filesystem::path& path, const nx::render::PipelineManifestInfo& info,
                                    bool json, bool checked_pack) {
    const bool ok = info.incomplete_programs == 0;
    if (json) {
        std::printf("{\"ok\":%s,\"path\":%s,\"programs\":%zu,\"states\":%zu,\"draws\":%zu,"
                    "\"duplicate_programs\":%zu,\"duplicate_states\":%zu,\"duplicate_draws\":%zu,"
                    "\"undrawn_programs\":%zu,\"unused_states\":%zu,\"shader_references\":%zu,\"checked_pack\":%s",
                    ok ? "true" : "false", json_quote(qilin::utf8_path(path)).c_str(), info.programs, info.states,
                    info.draws, info.duplicate_programs, info.duplicate_states, info.duplicate_draws, info.undrawn_programs,
                    info.unused_states, info.shader_references, checked_pack ? "true" : "false");
        if (checked_pack) std::printf(",\"missing_shaders\":%zu,\"mismatched_stages\":%zu,\"unreadable_shaders\":%zu,"
                                      "\"incomplete_programs\":%zu", info.missing_shaders, info.mismatched_stages,
                                      info.unreadable_shaders, info.incomplete_programs);
        std::puts("}");
    } else {
        std::printf("%s: %zu programs, %zu states, %zu draws\n", qilin::utf8_path(path).c_str(),
                    info.programs, info.states, info.draws);
        std::printf("  Duplicates: %zu programs, %zu states, %zu draws\n",
                    info.duplicate_programs, info.duplicate_states, info.duplicate_draws);
        std::printf("  Unreferenced: %zu programs, %zu states\n", info.undrawn_programs, info.unused_states);
        if (checked_pack) std::printf("  %zu missing shaders, %zu stage mismatches, %zu unreadable references"
                                     " in %zu incomplete programs\n", info.missing_shaders, info.mismatched_stages,
                                     info.unreadable_shaders, info.incomplete_programs);
    }
    return ok ? 0 : 2;
}

static int check_pipeline_manifest_command(const qilin::CommandLine& args) {
    constexpr std::string_view usage = "usage: captaintoad --check-pipeline-manifest <file> [--shader-pack <file>] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false;
    int at = 1;
    const auto requested = launch_value(args, at, "--check-pipeline-manifest");
    if (!requested || requested->empty()) return inspection_error(json, usage);
    std::string_view shaders;
    for (++at; at < args.count(); ++at) {
        const std::string_view arg = args.values()[at];
        if (arg == "--json" && !json_seen) json_seen = true;
        else if (const auto pack = launch_value(args, at, "--shader-pack"); pack && !pack->empty() && shaders.empty())
            shaders = *pack;
        else return inspection_error(json, usage);
    }
    std::optional<nx::gpu::ShaderPack> pack;
    if (!shaders.empty()) {
        auto opened = nx::gpu::ShaderPack::open(qilin::native_path(shaders));
        if (!opened) return inspection_error(json, opened.error());
        pack = std::move(*opened);
    }
    const auto path = qilin::native_path(*requested);
    const auto report = nx::render::inspect_pipeline_manifest(path, pack ? &*pack : nullptr);
    if (!report) return inspection_error(json, report.error());
    return report_pipeline_manifest(path, *report, json, pack.has_value());
}

static int merge_pipeline_manifests_command(const qilin::CommandLine& args) {
    constexpr std::string_view usage = "usage: captaintoad --merge-pipeline-manifests <new-file> <input>... [--json]";
    const bool json = wants_json(args);
    bool json_seen = false;
    int at = 1;
    const auto target = launch_value(args, at, "--merge-pipeline-manifests");
    if (!target || target->empty()) return inspection_error(json, usage);
    std::vector<std::filesystem::path> sources;
    for (++at; at < args.count(); ++at) {
        const std::string_view arg = args.values()[at];
        if (arg == "--json" && !json_seen) json_seen = true;
        else if (!arg.empty() && !arg.starts_with("--")) sources.push_back(qilin::native_path(arg));
        else return inspection_error(json, usage);
    }
    if (sources.empty()) return inspection_error(json, usage);
    const auto destination = qilin::native_path(*target);
    const auto result = nx::render::combine_pipeline_manifests(sources, destination);
    if (!result) return inspection_error(json, result.error());
    return report_pipeline_manifest(destination, *result, json, false);
}
#endif

#if TOAD_GPU
static int check_shader_pack_command(const qilin::CommandLine& args) {
    const bool json = wants_json(args);
    bool json_seen = false, records = false;
    int at = 1;
    const auto requested = launch_value(args, at, "--check-shader-pack");
    constexpr std::string_view usage = "usage: captaintoad --check-shader-pack <file> [--records] [--json]";
    if (!requested || requested->empty()) return inspection_error(json, usage);
    for (++at; at < args.count(); ++at) {
        const std::string_view arg = args.values()[at];
        if (arg == "--json" && !json_seen) json_seen = true;
        else if (arg == "--records" && !records) records = true;
        else return inspection_error(json, usage);
    }
    const auto path = qilin::native_path(*requested);
    try {
        auto pack = nx::gpu::ShaderPack::open(path);
        if (!pack) return inspection_error(json, pack.error());
        if (!pack->size()) return inspection_error(json, "shader pack contains no records: " + qilin::utf8_path(path));
        std::optional<nx::gpu::ShaderPack::Audit> audit;
        if (records) audit = pack->audit();
        constexpr std::array<const char*, 6> stages{"vertex", "tess_control", "tess_eval", "geometry", "fragment", "compute"};
        const bool ok = !audit || audit->invalid == 0;
        if (json) {
            std::printf("{\"ok\":%s,\"path\":%s,\"entries\":%zu,\"records\":",
                        ok ? "true" : "false", json_quote(qilin::utf8_path(path)).c_str(), pack->size());
            if (!audit) std::fputs("null", stdout);
            else {
                std::printf("{\"valid\":%zu,\"invalid\":%zu,\"unreadable\":%zu,\"record_bytes\":%llu,"
                            "\"spirv_bytes\":%llu,\"largest_record\":%u,\"stages\":{", audit->valid, audit->invalid,
                            audit->unreadable, static_cast<unsigned long long>(audit->record_bytes),
                            static_cast<unsigned long long>(audit->spirv_bytes), audit->largest_record);
                for (size_t i = 0; i < stages.size(); ++i)
                    std::printf("%s\"%s\":%zu", i ? "," : "", stages[i], audit->stages[i]);
                std::fputs("},\"bad_offsets\":[", stdout);
                for (size_t i = 0; i < audit->bad_offsets.size(); ++i)
                    std::printf("%s%llu", i ? "," : "", static_cast<unsigned long long>(audit->bad_offsets[i]));
                std::fputs("]}", stdout);
            }
            std::puts("}");
        } else {
            std::printf("%s\n  %zu shader index entries\n", qilin::utf8_path(path).c_str(), pack->size());
            if (audit) {
                std::printf("  %zu valid, %zu invalid (%zu unreadable)\n", audit->valid, audit->invalid, audit->unreadable);
                for (size_t i = 0; i < stages.size(); ++i)
                    if (audit->stages[i]) std::printf("  %s: %zu\n", stages[i], audit->stages[i]);
                for (uint64_t offset : audit->bad_offsets)
                    std::printf("  Invalid record at file offset %#llx\n", static_cast<unsigned long long>(offset));
            }
        }
        return ok ? 0 : 2;
    } catch (const std::bad_alloc&) {
        return inspection_error(json, "not enough memory to inspect the shader pack");
    }
}
#endif

#if TOAD_SETTINGS
struct SettingsInspection {
    nx::settings::Settings settings;
    std::filesystem::path source;
    std::vector<std::string> errors, notes;
    int version = 1;
    bool readable = false;
};

static SettingsInspection inspect_settings(std::string_view requested, const nx::settings::Settings* base = nullptr) {
    SettingsInspection result;
    result.source = qilin::native_path(requested);
    std::error_code ec;
    if (std::filesystem::is_directory(result.source, ec)) result.source = nx::settings::settings_file(result.source);
    std::string text;
    bool missing = false;
    result.readable = qilin::settings_io::read_text(result.source, text, missing);
    if (result.readable)
        result.settings = nx::settings::parse_settings_keeping_going(text, result.errors, &result.notes, &result.version, base);
    else
        result.errors.push_back(missing ? "settings file is missing" : "settings file is unreadable or exceeds the size limit");
    return result;
}

static void print_json_strings(const std::vector<std::string>& strings) {
    std::putchar('[');
    for (size_t i = 0; i < strings.size(); ++i) {
        if (i) std::putchar(',');
        std::fputs(json_quote(strings[i]).c_str(), stdout);
    }
    std::putchar(']');
}

static int report_settings(const SettingsInspection& report, bool json, bool ok,
                           const std::filesystem::path& exported = {}) {
    const auto path = qilin::utf8_path(report.source);
    const bool newer = report.readable && report.version > nx::settings::kFormatVersion;
    if (json) {
        const auto version = report.readable ? std::to_string(report.version) : std::string("null");
        std::printf("{\"ok\":%s,\"path\":%s,\"version\":%s,\"supported_version\":%d,\"newer_format\":%s,\"errors\":",
                    ok ? "true" : "false", json_quote(path).c_str(), version.c_str(), nx::settings::kFormatVersion,
                    newer ? "true" : "false");
        print_json_strings(report.errors);
        std::fputs(",\"notes\":", stdout);
        print_json_strings(report.notes);
        if (!exported.empty()) std::printf(",\"output\":%s", json_quote(qilin::utf8_path(exported)).c_str());
        std::puts("}");
    } else {
        if (!exported.empty()) std::printf("Wrote settings to %s\n", qilin::utf8_path(exported).c_str());
        else if (report.readable) std::printf("%s (settings format %d, supported through %d)\n",
                                            path.c_str(), report.version, nx::settings::kFormatVersion);
        for (const auto& note : report.notes) std::printf("  %s\n", note.c_str());
        for (const auto& error : report.errors) std::fprintf(stderr, "%s: %s\n", path.c_str(), error.c_str());
    }
    return ok ? 0 : 2;
}

static int check_settings_command(const qilin::CommandLine& args) {
    const auto [requested, json, valid] = inspection_args(args, "--check-settings");
    if (!valid) return inspection_error(json, "usage: captaintoad --check-settings <file or folder> [--json]");
    auto report = inspect_settings(requested);
    const bool current_or_older = report.version <= nx::settings::kFormatVersion;
    return report_settings(report, json, report.readable && report.errors.empty() && current_or_older);
}

using SettingValues = std::map<std::pair<std::string_view, std::string_view>, std::string_view>;
static SettingValues canonical_setting_values(std::string_view normalized);

static int normalize_settings_command(const qilin::CommandLine& args, bool bindings_only = false) {
    const std::string usage = std::string("usage: captaintoad ") +
                              (bindings_only ? "--export-bindings" : "--normalize-settings") +
                              " <source> <new-file> [--recover] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false, recover = false;
    std::array<std::string_view, 2> paths;
    size_t count = 0;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view value = args.values()[i];
        if (value == "--json" && !json_seen) json_seen = true;
        else if (value == "--recover" && !recover) recover = true;
        else if (count < paths.size() && !value.empty() && !value.starts_with("--")) paths[count++] = value;
        else return inspection_error(json, usage);
    }
    if (count != paths.size()) return inspection_error(json, usage);
    auto report = inspect_settings(paths[0]);
    if (!report.readable) return report_settings(report, json, false);
    if (report.version > nx::settings::kFormatVersion) {
        report.errors.emplace_back("cannot normalize settings from a newer format");
        return report_settings(report, json, false);
    }
    if (!report.errors.empty() && !recover) return report_settings(report, json, false);
    const auto destination = qilin::native_path(paths[1]);
    std::string text = nx::settings::settings_text(report.settings);
    if (bindings_only) {
        const auto values = canonical_setting_values(text);
        std::string mappings = "version = " + std::to_string(nx::settings::kFormatVersion) + "\n\n[controls]\n";
        for (unsigned c = 0; c < nx::settings::kControlCount; ++c) {
            const std::string_view name = nx::settings::control_name(nx::settings::Control(c));
            const auto value = values.at({"controls", name});
            mappings += name;
            mappings += " =";
            if (!value.empty()) {
                mappings += ' ';
                mappings += value;
            }
            mappings += '\n';
        }
        text = std::move(mappings);
    }
    std::error_code ec;
    if (text.size() > qilin::settings_io::max_settings_bytes) {
        report.errors.emplace_back("normalized settings exceed the size limit");
    } else if (qilin::rt::write_new_file_atomically(destination, text, &ec)) {
        if (recover && !report.errors.empty()) report.notes.emplace_back("recovered with defaults for invalid settings");
        return report_settings(report, json, true, destination);
    } else {
        report.errors.push_back("could not write " + qilin::utf8_path(destination) + " (" + ec.message() + ")");
    }
    return report_settings(report, json, false);
}

static SettingValues canonical_setting_values(std::string_view normalized) {
    SettingValues result;
    std::string_view section;
    while (!normalized.empty()) {
        const auto line = qilin::rt::take_line(normalized);
        if (line.starts_with('[') && line.ends_with(']')) section = line.substr(1, line.size() - 2);
        else if (!section.empty() && !line.starts_with('#')) {
            const size_t eq = line.find(" =");
            if (eq == std::string_view::npos) continue;
            auto value = line.substr(eq + 2);
            if (value.starts_with(' ')) value.remove_prefix(1);
            result.emplace(std::pair{section, line.substr(0, eq)}, value);
        }
    }
    return result;
}

static bool known_settings_section(std::string_view section) {
    return section == "display" || section == "console" || section == "controls" || section == "sound";
}

static int merge_settings_command(const qilin::CommandLine& args) {
    constexpr std::string_view usage = "usage: captaintoad --merge-settings <base> <new-file> "
                                       "--patch <file> [--patch <file> ...] [--dry-run] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false, dry_run = false;
    std::array<std::string_view, 2> paths;
    size_t count = 0;
    std::vector<std::string_view> patches;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view value = args.values()[i];
        if (value == "--json" && !json_seen) json_seen = true;
        else if (value == "--dry-run" && !dry_run) dry_run = true;
        else if (const auto patch = launch_value(args, i, "--patch"); patch && !patch->empty()) patches.push_back(*patch);
        else if (count < paths.size() && !value.empty() && !value.starts_with("--")) paths[count++] = value;
        else return inspection_error(json, usage);
    }
    if (count != paths.size() || patches.empty()) return inspection_error(json, usage);
    auto merged = inspect_settings(paths[0]);
    if (!merged.readable || !merged.errors.empty() || merged.version > nx::settings::kFormatVersion)
        return report_settings(merged, json, false);
    const auto base = nx::settings::settings_text(merged.settings);
    const auto base_values = canonical_setting_values(base);
    std::vector<std::string> checked;
    for (const auto requested : patches) {
        auto patch = inspect_settings(requested, &merged.settings);
        if (!patch.readable || !patch.errors.empty() || patch.version > nx::settings::kFormatVersion)
            return report_settings(patch, json, false);
        checked.push_back(qilin::utf8_path(patch.source));
        merged.settings = std::move(patch.settings);
    }
    const auto text = nx::settings::settings_text(merged.settings);
    if (text.size() > qilin::settings_io::max_settings_bytes)
        return inspection_error(json, "merged settings exceed the size limit");
    const auto output = qilin::native_path(paths[1]);
    const auto output_name = qilin::utf8_path(output);
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(output, ec);
    if (status.type() != std::filesystem::file_type::not_found || !qilin::rt::valid_file_path(output) ||
        (ec && ec != std::errc::no_such_file_or_directory))
        return inspection_error(json, "expected a new file at " + output_name);
    const auto parent = output.has_parent_path() ? output.parent_path() : std::filesystem::path(".");
    if (!std::filesystem::is_directory(parent, ec) || ec)
        return inspection_error(json, "the destination folder does not exist at " + qilin::utf8_path(parent));
    if (!dry_run && !qilin::rt::write_new_file_atomically(output, text, &ec))
        return inspection_error(json, "could not write " + output_name + " (" + ec.message() + ")");
    const auto effective_values = canonical_setting_values(text);
    std::vector<std::string> changed;
    for (const auto& [key, value] : effective_values) {
        if (base_values.at(key) != value) changed.emplace_back(std::string(key.first) + "." + std::string(key.second));
    }
    if (json) {
        std::printf("{\"ok\":true,\"published\":%s,\"base\":%s,\"output\":%s,\"patches\":", dry_run ? "false" : "true",
                    json_quote(qilin::utf8_path(merged.source)).c_str(), json_quote(output_name).c_str());
        print_json_strings(checked);
        std::fputs(",\"changed\":", stdout);
        print_json_strings(changed);
        std::puts("}");
    } else {
        std::printf("%s %zu changed settings to %s\n", dry_run ? "Would write" : "Wrote", changed.size(), output_name.c_str());
        for (const auto& key : changed) std::puts(key.c_str());
    }
    return 0;
}

static int show_settings_command(const qilin::CommandLine& args) {
    using namespace nx::settings;
    constexpr std::string_view usage = "usage: captaintoad --show-settings [--settings <file or folder>] "
                                       "[--section <name>] [--changed] [--no-env] [--json|--ini] [-- <runtime options>]";
    const bool json = wants_json(args);
    bool json_seen = false, changed_only = false, ignore_environment = false, ini = false;
    std::string_view source;
    std::vector<std::string_view> sections;
    std::vector<std::string> overrides_args;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view value = args.values()[i];
        if (value == "--") {
            for (++i; i < args.count(); ++i) overrides_args.emplace_back(args.values()[i]);
            break;
        }
        if (value == "--json" && !json_seen) json_seen = true;
        else if (value == "--ini" && !ini) ini = true;
        else if (value == "--changed" && !changed_only) changed_only = true;
        else if (value == "--no-env" && !ignore_environment) ignore_environment = true;
        else if (const auto file = launch_value(args, i, "--settings"); file && !file->empty() && source.empty())
            source = *file;
        else if (const auto section = launch_value(args, i, "--section")) {
            if (!known_settings_section(*section)) return inspection_error(json, "--section must be display, console, controls or sound");
            sections.push_back(*section);
        } else return inspection_error(json, usage);
    }
    if (ini && (json || changed_only || !sections.empty()))
        return inspection_error(json, "--ini requires a full settings preview without --json, --changed, or --section");
    SettingsInspection report;
    if (source.empty()) report.settings = default_settings();
    else {
        report = inspect_settings(source);
        if (!report.readable || !report.errors.empty() || report.version > kFormatVersion)
            return report_settings(report, json, false);
    }
    std::vector<std::string> issues;
    const auto overrides = ignore_environment ? parse_overrides(overrides_args, nullptr, issues)
                                              : read_run_overrides(overrides_args, issues);
    const auto preview = settings_text(effective(report.settings, overrides));
    if (ini) {
        if (issues.empty()) std::fputs(preview.c_str(), stdout);
        else for (const auto& issue : issues) std::fprintf(stderr, "%s\n", issue.c_str());
        return issues.empty() ? 0 : 2;
    }
    const auto base = settings_text(report.settings);
    const auto base_values = canonical_setting_values(base);
    const auto active_values = canonical_setting_values(preview);
    if (json) std::printf("{\"source\":%s,\"environment\":%s,\"settings\":[",
                          source.empty() ? "null" : json_quote(qilin::utf8_path(report.source)).c_str(),
                          ignore_environment ? "false" : "true");
    bool first = true;
    for (const auto& [key, active] : active_values) {
        const auto& [section, name] = key;
        if (!sections.empty() && std::ranges::find(sections, section) == sections.end()) continue;
        const auto saved = base_values.at(key);
        if (changed_only && saved == active) continue;
        const bool binding = section == "controls" && control_by_name(std::string(name)) != kControlCount;
        const auto* origin = override_source(overrides, binding ? "bindings" : name);
        if (json)
            std::printf("%s{\"section\":%s,\"key\":%s,\"value\":%s,\"base\":%s,\"override\":%s}", first ? "" : ",",
                        json_quote(section).c_str(), json_quote(name).c_str(), json_quote(active).c_str(),
                        json_quote(saved).c_str(), origin ? json_quote(*origin).c_str() : "null");
        else
            std::printf("%s.%s = %s%s%s\n", std::string(section).c_str(), std::string(name).c_str(),
                        std::string(active).c_str(), origin ? "  " : "", origin ? origin->c_str() : "");
        first = false;
    }
    if (json) {
        std::printf("],\"ok\":%s,\"issues\":", issues.empty() ? "true" : "false");
        print_json_strings(issues);
        std::fputs(",\"notes\":", stdout);
        print_json_strings(report.notes);
        std::puts("}");
    } else {
        for (const auto& issue : issues) std::fprintf(stderr, "%s\n", issue.c_str());
    }
    return issues.empty() ? 0 : 2;
}

static int compare_settings_command(const qilin::CommandLine& args) {
    constexpr std::string_view usage = "usage: captaintoad --compare-settings <left> <right> [--section <name>] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false;
    std::array<std::string_view, 2> paths;
    size_t count = 0;
    std::vector<std::string_view> sections;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view value = args.values()[i];
        if (value == "--json" && !json_seen) json_seen = true;
        else if (const auto section = launch_value(args, i, "--section")) {
            if (!known_settings_section(*section))
                return inspection_error(json, "--section must be display, console, controls or sound");
            sections.push_back(*section);
        } else if (count < paths.size() && !value.empty() && !value.starts_with("--")) paths[count++] = value;
        else return inspection_error(json, usage);
    }
    if (count != paths.size()) return inspection_error(json, usage);
    const auto left = inspect_settings(paths[0]);
    const auto right = inspect_settings(paths[1]);
    for (const auto* report : {&left, &right}) {
        if (!report->readable || !report->errors.empty() || report->version > nx::settings::kFormatVersion) {
            const auto why = report->errors.empty() ? std::string("settings use a newer format") : report->errors.front();
            return inspection_error(json, qilin::utf8_path(report->source) + ": " + why);
        }
    }
    const auto before = nx::settings::settings_text(left.settings);
    const auto after = nx::settings::settings_text(right.settings);
    const auto left_values = canonical_setting_values(before);
    const auto right_values = canonical_setting_values(after);
    bool different = false;
    if (json)
        std::printf("{\"ok\":true,\"left_version\":%d,\"right_version\":%d,\"differences\":[",
                    left.version, right.version);
    for (const auto& [key, old_value] : left_values) {
        const auto& [section, name] = key;
        if (!sections.empty() && std::ranges::find(sections, section) == sections.end()) continue;
        const auto new_value = right_values.at(key);  // Both use the same canonical writer and key set.
        if (old_value == new_value) continue;
        if (json) {
            std::printf("%s{\"section\":%s,\"key\":%s,\"left\":%s,\"right\":%s}",
                        different ? "," : "", json_quote(section).c_str(), json_quote(name).c_str(),
                        json_quote(old_value).c_str(), json_quote(new_value).c_str());
        } else {
            std::printf("%s.%s  %s -> %s\n", std::string(section).c_str(), std::string(name).c_str(),
                        json_quote(old_value).c_str(), json_quote(new_value).c_str());
        }
        different = true;
    }
    if (json) std::printf("],\"same_settings\":%s}\n", different ? "false" : "true");
    else if (!different) std::puts("The selected settings match.");
    return different ? 1 : 0;
}

static bool known_keyboard_input(const nx::settings::Binding& input) {
#if TOAD_HAS_HOST
    return qilin::host::key_code_of(input.key) >= 0;
#else
    (void)input;
    return true;  // The hostless runtime has no SDL key-name table.
#endif
}

static bool equivalent_control_input(const nx::settings::Binding& a, const nx::settings::Binding& b) {
#if TOAD_HAS_HOST
    if (a.kind == nx::settings::Binding::kKey && b.kind == nx::settings::Binding::kKey) {
        const int code = qilin::host::key_code_of(a.key);
        if (code >= 0) return code == qilin::host::key_code_of(b.key);
    }
#endif
    return nx::settings::same_input(a, b);
}

static int list_controls_command(const qilin::CommandLine& args) {
    using namespace nx::settings;
    constexpr std::string_view usage = "usage: captaintoad --list-controls [--settings <file or folder>] "
                                       "[--unbound] [--require <control>] [--search <words>] [--kind <key|pad>] "
                                       "[--input <binding>] [--shared] [--reject-shared] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false, unbound = false, shared = false, reject_shared = false;
    std::string_view source, query;
    std::optional<Binding::Kind> kind;
    std::optional<Binding> reverse;
    std::vector<Control> required;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view value = args.values()[i];
        if (value == "--json" && !json_seen) json_seen = true;
        else if (value == "--unbound" && !unbound) unbound = true;
        else if (value == "--shared" && !shared) shared = true;
        else if (value == "--reject-shared" && !reject_shared) reject_shared = true;
        else if (const auto file = launch_value(args, i, "--settings"); file && !file->empty() && source.empty())
            source = *file;
        else if (const auto words = launch_value(args, i, "--search"); words && !words->empty() && query.empty())
            query = *words;
        else if (const auto device = launch_value(args, i, "--kind"); device && !kind) {
            if (*device != "key" && *device != "pad") return inspection_error(json, "--kind takes key or pad");
            kind = *device == "key" ? Binding::kKey : Binding::kPad;
        } else if (const auto filter = launch_value(args, i, "--input"); filter && !reverse) {
            Binding input;
            std::string error;
            if (!parse_binding(std::string(*filter), input, error)) return inspection_error(json, error);
            reverse = std::move(input);
        } else if (const auto name = launch_value(args, i, "--require"); name && !name->empty()) {
            const Control control = control_by_name(std::string(*name));
            if (control == kControlCount) return inspection_error(json, "unknown control " + std::string(*name));
            if (std::ranges::find(required, control) == required.end()) required.push_back(control);
        } else return inspection_error(json, usage);
    }
    if (reverse && kind && reverse->kind != *kind) return inspection_error(json, "--input must match --kind");
    if (reverse && unbound) return inspection_error(json, "--input and --unbound select different controls");
    auto settings = default_settings();
    std::string path;
    if (!source.empty()) {
        auto profile = inspect_settings(source);
        if (!profile.readable || !profile.errors.empty() || profile.version > kFormatVersion)
            return report_settings(profile, json, false);
        settings = std::move(profile.settings);
        path = qilin::utf8_path(profile.source);
    }
    std::vector<std::string> issues;
    struct SharedInput { const Binding* input; std::vector<std::string> controls; };
    std::vector<SharedInput> all_inputs;
    bool printed = false;
    if (json) std::printf("{\"source\":%s,\"controls\":[", path.empty() ? "null" : json_quote(path).c_str());
    for (unsigned c = 0; c < kControlCount; ++c) {
        const Control control = Control(c);
        const auto& inputs = settings.controls[c];
        bool bound = false, matches_input = !reverse;
        std::string searchable = std::string(control_name(control)) + " " + control_label(control);
        size_t visible_inputs = 0;
        for (const auto& input : inputs) {
            if (kind && input.kind != *kind) continue;
            ++visible_inputs;
            searchable += " " + binding_text(input) + " " + binding_label(input);
            if (reverse && equivalent_control_input(*reverse, input)) matches_input = true;
            if (input.kind == Binding::kKey && !known_keyboard_input(input)) continue;
            bound = true;
            if (shared || reject_shared) {
                const auto same = std::ranges::find_if(all_inputs, [&](const auto& entry) {
                    return equivalent_control_input(*entry.input, input);
                });
                if (same == all_inputs.end()) all_inputs.push_back({&input, {control_name(control)}});
                else if (same->controls.back() != control_name(control)) same->controls.emplace_back(control_name(control));
            }
        }
        if (!bound && std::ranges::find(required, control) != required.end())
            issues.push_back(std::string(control_name(control)) + " has no usable input");
        if ((unbound && bound) || !matches_input || !binding_filter_matches(query, searchable)) continue;
        if (json) {
            std::printf("%s{\"name\":%s,\"label\":%s,\"bound\":%s,\"inputs\":[", printed ? "," : "",
                        json_quote(control_name(control)).c_str(), json_quote(control_label(control)).c_str(),
                        bound ? "true" : "false");
        } else {
            std::printf("%s (%s)", control_label(control), control_name(control));
            if (!visible_inputs) std::fputs("  unassigned", stdout);
        }
        bool first_input = true;
        for (const auto& input : inputs) {
            if (kind && input.kind != *kind) continue;
            const auto text = binding_text(input);
            const bool pad = input.kind == Binding::kPad;
#if TOAD_HAS_HOST
            const char* usable = pad || known_keyboard_input(input) ? "true" : "false";
#else
            const char* usable = pad ? "true" : "null";
#endif
            if (json) {
                std::printf("%s{\"value\":%s,\"kind\":\"%s\",\"usable\":%s}", first_input ? "" : ",",
                            json_quote(text).c_str(), pad ? "pad" : "key", usable);
            } else {
                std::printf("  %s%s", text.c_str(), std::string_view(usable) == "false" ? " (unknown key)" : "");
            }
            first_input = false;
        }
        std::puts(json ? "]}" : "");
        printed = true;
    }
    if (shared || reject_shared) {
        if (json) std::fputs("],\"shared\":[", stdout);
        bool first = true;
        for (const auto& entry : all_inputs) {
            if (entry.controls.size() < 2) continue;
            const auto input = binding_text(*entry.input);
            if (reject_shared) issues.push_back(input + " is assigned to multiple controls");
            if (json) {
                std::printf("%s{\"input\":%s,\"controls\":", first ? "" : ",", json_quote(input).c_str());
                print_json_strings(entry.controls);
                std::fputc('}', stdout);
            } else {
                std::printf("%s shared by", input.c_str());
                for (const auto& control : entry.controls) std::printf(" %s", control.c_str());
                std::putchar('\n');
            }
            first = false;
        }
    }
    if (json) {
        std::printf("],\"ok\":%s,\"issues\":", issues.empty() ? "true" : "false");
        print_json_strings(issues);
        std::puts("}");
    } else {
        for (const auto& issue : issues) std::fprintf(stderr, "%s\n", issue.c_str());
    }
    return issues.empty() ? 0 : 1;
}
#endif

#if TOAD_HAS_HOST
static void print_monitor_json(const qilin::host::Display::Monitor& monitor) {
    const auto print_bounds = [](const std::optional<std::array<int, 4>>& bounds) {
        if (!bounds) { std::fputs("null", stdout); return; }
        const auto& [x, y, width, height] = *bounds;
        std::printf("{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}", x, y, width, height);
    };
    const auto print_mode = [](const std::optional<qilin::host::Display::MonitorMode>& mode) {
        if (!mode) { std::fputs("null", stdout); return; }
        std::printf("{\"width\":%d,\"height\":%d,\"refresh_millihertz\":%u}",
                    mode->width, mode->height, mode->refresh_millihertz);
    };
    std::printf("{\"name\":%s,\"primary\":%s,\"content_scale_percent\":%u,\"bounds\":",
                json_quote(monitor.name).c_str(), monitor.primary ? "true" : "false", monitor.content_scale_percent);
    print_bounds(monitor.bounds);
    std::fputs(",\"usable_bounds\":", stdout);
    print_bounds(monitor.usable_bounds);
    std::fputs(",\"desktop\":", stdout);
    print_mode(monitor.desktop);
    std::fputs(",\"current\":", stdout);
    print_mode(monitor.current);
    std::putchar('}');
}

static void print_controller_json(const qilin::host::Display::ControllerDevice& controller) {
    std::printf("{\"name\":%s,\"vendor_id\":%u,\"product_id\":%u,\"mapped\":%s,\"virtual\":%s,"
                "\"mapping\":%s,\"capabilities\":",
                json_quote(controller.name).c_str(), unsigned(controller.vendor), unsigned(controller.product),
                controller.mapped ? "true" : "false", controller.virtual_device ? "true" : "false",
                controller.mapping.empty() ? "null" : json_quote(controller.mapping).c_str());
    if (const auto& caps = controller.capabilities)
        std::printf("{\"touchpads\":%d,\"gyroscope\":%s,\"accelerometer\":%s,\"rumble\":%s}", caps->touchpads,
                    caps->gyroscope ? "true" : "false", caps->accelerometer ? "true" : "false",
                    caps->rumble ? "true" : "false");
    else std::fputs("null", stdout);
    std::printf(",\"problem\":%s}", controller.problem.empty() ? "null" : json_quote(controller.problem).c_str());
}

static int list_devices_command(const qilin::CommandLine& args) {
    const bool json = wants_json(args);
    const auto fail = [json](int code, std::string message) {
        if (json) std::printf("{\"ok\":false,\"devices\":[],\"error\":%s}\n", json_quote(message).c_str());
        else std::fprintf(stderr, "%s\n", message.c_str());
        return code;
    };
    constexpr std::string_view usage = "usage: captaintoad --list-devices <gpu|monitor|sound|controller> "
                                       "[--require <name>] [--require-driver <name>] [--require-capability <name>] "
                                       "[--require-rate <Hz>] [--require-channels <count>] [--json]";
    constexpr std::string_view attached = "--list-devices=";
    const std::string_view option = args.values()[1];
    std::string_view kind = option.starts_with(attached) ? option.substr(attached.size()) : "";
    bool json_seen = false;
    std::vector<std::string_view> required, capabilities;
    std::string_view driver;
    std::optional<int> rate, channels;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view value = args.values()[i];
        if (value == "--json" && !json_seen) json_seen = true;
        else if (const auto name = launch_value(args, i, "--require"); name && !name->empty()) required.push_back(*name);
        else if (const auto capability = launch_value(args, i, "--require-capability"); capability && !capability->empty())
            capabilities.push_back(*capability);
        else if (const auto backend = launch_value(args, i, "--require-driver"); backend && !backend->empty() && driver.empty())
            driver = *backend;
        else if (const auto frequency = launch_value(args, i, "--require-rate"); frequency && !rate) {
            rate = qilin::rt::parse_integer<int>(*frequency);
            if (!rate || *rate <= 0) return fail(2, "--require-rate takes a positive sample rate");
        } else if (const auto count = launch_value(args, i, "--require-channels"); count && !channels) {
            channels = qilin::rt::parse_integer<int>(*count);
            if (!channels || *channels <= 0) return fail(2, "--require-channels takes a positive channel count");
        } else if (kind.empty() && !option.starts_with(attached) && !value.starts_with('-')) kind = value;
        else return fail(2, std::string(usage));
    }
    if (!driver.empty() && kind != "monitor" && kind != "sound")
        return fail(2, "--require-driver needs a monitor or sound inventory");
    if ((rate || channels) && kind != "sound")
        return fail(2, "sample rate and channel checks need a sound inventory");
    if (!capabilities.empty() && kind != "controller")
        return fail(2, "--require-capability needs a controller inventory");
    for (const auto value : capabilities)
        if (value != "mapped" && value != "rumble" && value != "gyroscope" && value != "accelerometer" && value != "touchpad")
            return fail(2, "unknown controller capability " + std::string(value));
    std::vector<std::string> names;
    std::string automatic_gpu;
    uint32_t api_version = 0;
    qilin::host::AudioOut::PlaybackInventory audio;
    qilin::host::Display::MonitorInventory monitors;
    std::vector<qilin::host::Display::ControllerDevice> controllers;
    if (kind == "gpu") {
        if (json) qilin::host::set_fatal_handler([](const char* message) {
            std::printf("{\"ok\":false,\"devices\":[],\"error\":%s}\n", json_quote(message).c_str());
            std::fflush(stdout);
            std::_Exit(70);
        });
        auto gpu = qilin::host::Gpu::create({}, false);
        names = std::move(gpu.usable);
        automatic_gpu = std::move(gpu.name);
        api_version = gpu.properties.apiVersion;
        gpu.destroy();
    } else if (kind == "monitor") {
        monitors = qilin::host::Display::monitor_inventory();
        if (!monitors.error.empty()) return fail(1, "captaintoad: could not list displays: " + monitors.error);
        names.reserve(monitors.devices.size());
        for (const auto& monitor : monitors.devices) names.push_back(monitor.name);
    } else if (kind == "sound") {
        audio = qilin::host::AudioOut::playback_inventory();
        if (!audio.error.empty()) return fail(1, "captaintoad: could not list sound devices: " + audio.error);
        names.reserve(audio.devices.size());
        for (const auto& device : audio.devices) names.push_back(device.name);
    } else if (kind == "controller") {
        std::string error;
        controllers = qilin::host::Display::controller_inventory(error);
        if (!error.empty()) return fail(1, "captaintoad: could not list controllers: " + error);
        names.reserve(controllers.size());
        for (const auto& device : controllers) names.push_back(device.name);
        if (!json && names.empty()) std::puts("No controllers connected.");
    } else {
        return fail(2, std::string(usage));
    }
    if (names.empty() && kind != "controller") return fail(1, "captaintoad: no " + std::string(kind) + " devices found");
    std::vector<std::string> problems;
    const auto wanted = [&](std::string_view name) {
        return required.empty() || std::ranges::find(required, name) != required.end();
    };
    for (const auto name : required)
        if (std::ranges::find(names, name) == names.end())
            problems.emplace_back("required device is unavailable (" + std::string(name) + ")");
    if (!driver.empty() && driver != (kind == "sound" ? audio.driver : monitors.driver))
        problems.emplace_back("required driver is inactive (" + std::string(driver) + ")");
    if (rate || channels) {
        const auto matches = [&](const auto& device) {
            return (!rate || device.sample_rate == *rate) && (!channels || device.channels == *channels);
        };
        if (required.empty()) {
            if (!std::ranges::any_of(audio.devices, matches))
                problems.emplace_back("no sound output reports the requested format");
        } else {
            for (const auto& device : audio.devices)
                if (wanted(device.name) && !matches(device))
                    problems.emplace_back("sound output does not report the requested format (" + device.name + ")");
        }
    }
    if (!capabilities.empty()) {
        const auto matches = [&](const auto& device) {
            return std::ranges::all_of(capabilities, [&](std::string_view capability) {
                if (capability == "mapped") return device.mapped;
                if (!device.capabilities) return false;
                if (capability == "rumble") return device.capabilities->rumble;
                if (capability == "gyroscope") return device.capabilities->gyroscope;
                if (capability == "accelerometer") return device.capabilities->accelerometer;
                return device.capabilities->touchpads > 0;
            });
        };
        if (required.empty()) {
            if (!std::ranges::any_of(controllers, matches))
                problems.emplace_back("no controller has all requested capabilities");
        } else {
            for (const auto& device : controllers)
                if (wanted(device.name) && !matches(device))
                    problems.emplace_back("controller does not have all requested capabilities (" + device.name + ")");
        }
    }
    if (json) {
        std::printf("{\"ok\":%s,\"kind\":%s,", problems.empty() ? "true" : "false", json_quote(kind).c_str());
        if (kind == "gpu") {
            std::printf("\"automatic\":{\"name\":%s,\"api_version\":\"%u.%u.%u\"},",
                        json_quote(automatic_gpu).c_str(), VK_API_VERSION_MAJOR(api_version),
                        VK_API_VERSION_MINOR(api_version), VK_API_VERSION_PATCH(api_version));
        } else if (kind == "monitor") {
            std::printf("\"driver\":%s,\"displays\":[", json_quote(monitors.driver).c_str());
            for (size_t i = 0; i < monitors.devices.size(); ++i) {
                if (i) std::putchar(',');
                print_monitor_json(monitors.devices[i]);
            }
            std::fputs("],", stdout);
        } else if (kind == "sound") {
            const auto print_audio = [](const qilin::host::AudioOut::PlaybackDevice& device) {
                std::printf("{\"name\":%s,\"sample_rate\":%d,\"channels\":%d,\"period_frames\":%d}",
                            json_quote(device.name).c_str(), device.sample_rate, device.channels, device.period_frames);
            };
            std::printf("\"driver\":%s,\"automatic\":", json_quote(audio.driver).c_str());
            if (audio.automatic.name.empty()) std::fputs("null", stdout);
            else print_audio(audio.automatic);
            std::fputs(",\"formats\":[", stdout);
            for (size_t i = 0; i < audio.devices.size(); ++i) {
                if (i) std::putchar(',');
                print_audio(audio.devices[i]);
            }
            std::fputs("],", stdout);
        } else if (kind == "controller") {
            std::fputs("\"controllers\":[", stdout);
            for (size_t i = 0; i < controllers.size(); ++i) {
                if (i) std::putchar(',');
                print_controller_json(controllers[i]);
            }
            std::fputs("],", stdout);
        }
        std::fputs("\"devices\":[", stdout);
    }
    bool printed = false;
    for (auto it = names.begin(); it != names.end(); ++it) {
        if (std::find(names.begin(), it, *it) != it) continue;
        if (json) std::printf("%s%s", printed ? "," : "", json_quote(*it).c_str());
        else std::puts(it->c_str());
        printed = true;
    }
    if (json) {
        std::fputs("],\"problems\":[", stdout);
        for (size_t i = 0; i < problems.size(); ++i)
            std::printf("%s%s", i ? "," : "", json_quote(problems[i]).c_str());
        std::puts("]}");
    } else for (const auto& problem : problems) std::fprintf(stderr, "%s\n", problem.c_str());
    return problems.empty() ? 0 : 1;
}
#endif

#if TOAD_REPLAY
static int check_replay_command(const qilin::CommandLine& args) {
    const auto [file, json, valid] = inspection_args(args, "--check-replay");
    if (!valid) return inspection_error(json, "usage: captaintoad --check-replay <script> [--json]");
    nx::replay::Script script;
    std::string error;
    if (!nx::replay::load_script(qilin::native_path(file), script, error))
        return inspection_error(json, "captaintoad: " + std::string(file) + ": " + error);
    if (json)
        std::printf("{\"ok\":true,\"path\":%s,\"instructions\":%zu}\n", json_quote(file).c_str(), script.lines.size());
    else
        std::printf("Replay script OK: %.*s (%zu instructions)\n", int(file.size()), file.data(), script.lines.size());
    return 0;
}
#endif

#if TOAD_SAVE
static std::filesystem::path save_file_path(std::string_view requested) {
    auto file = qilin::native_path(requested);
    std::error_code ec;
    if (std::filesystem::is_directory(file, ec)) file /= nx::save::kSaveFile;
    return file;
}

static const char* queue_state(nx::save::ImportQueue queue) {
    switch (queue) {
    case nx::save::ImportQueue::ready: return "ready";
    case nx::save::ImportQueue::incomplete: return "incomplete";
    case nx::save::ImportQueue::empty: return "empty";
    }
    return "unknown";
}

static int save_validation_error(bool json, const std::filesystem::path& file, const nx::save::SaveFileCheck& check,
                                 const char* side = nullptr) {
    const auto path = qilin::utf8_path(file);
    const auto message = "captaintoad: " + std::string(nx::save::save_issue_text(check.issue)) + " (" + path + ")";
    if (!json) return inspection_error(false, message);
    std::printf("{\"ok\":false,\"path\":%s,\"reason\":%s,\"error\":%s", json_quote(path).c_str(),
                json_quote(nx::save::save_issue_code(check.issue)).c_str(), json_quote(message).c_str());
    if (side) std::printf(",\"side\":\"%s\"", side);
    if (check.stored_size) std::printf(",\"stored_size\":%ju", *check.stored_size);
    if (check.header)
        std::printf(",\"version\":%u,\"data_size\":%zu", check.header->version, check.header->data_size);
    std::puts("}");
    return 2;
}

#if TOAD_SETTINGS
static const char* recovery_action(nx::save::RecoveryPreview::Action action) {
    using Action = nx::save::RecoveryPreview::Action;
    switch (action) {
    case Action::none: return "none";
    case Action::promote_next: return "promote_next";
    case Action::restore_old: return "restore_old";
    case Action::blocked: return "blocked";
    }
    return "blocked";
}

static int profile_status_command(const qilin::CommandLine& args) {
    const auto [requested, json, valid] = inspection_args(args, "--profile-status");
    if (!valid) return inspection_error(json, "usage: captaintoad --profile-status <folder> [--json]");
    std::error_code ec;
    const auto folder = std::filesystem::absolute(qilin::native_path(requested), ec);
    if (ec || !std::filesystem::is_directory(folder, ec))
        return inspection_error(json, "captaintoad: expected a readable data folder (" + std::string(requested) + ")");
    const auto path = qilin::utf8_path(folder);
    const auto ini = inspect_settings(path);
    const auto is_missing = [](const std::filesystem::path& file) {
        std::error_code error;
        const auto entry = std::filesystem::symlink_status(file, error);
        return error == std::errc::no_such_file_or_directory || (!error && !std::filesystem::exists(entry));
    };
    const bool missing_ini = !ini.readable && is_missing(ini.source);
    const bool newer_ini = ini.readable && ini.version > nx::settings::kFormatVersion;
    const char* settings_state = "valid";
    if (!ini.readable) settings_state = missing_ini ? "missing" : "unreadable";
    else if (newer_ini) settings_state = "newer";
    else if (!ini.errors.empty()) settings_state = "invalid";
    const auto save = nx::save::committed_folder(folder) / nx::save::kSaveFile;
    const auto save_check = nx::save::check_save_file(save);
    const bool has_save = save_check.issue != nx::save::SaveIssue::missing;
    const char* save_state = save_check.ok() ? "valid" : has_save ? "invalid" : "missing";
    const auto import = nx::save::import_queue(folder);
    const auto recovery = nx::save::preview_recovery(folder);
    const auto backups = nx::save::find_save_backups(folder, ec);
    const auto invalid_backups = std::ranges::count_if(backups, [](const auto& backup) { return !backup.valid; });
    std::vector<std::string> issues;
    if (!ini.readable && !missing_ini) issues.emplace_back("settings file is unreadable");
    if (newer_ini) issues.emplace_back("settings use a newer format");
    if (ini.readable) issues.insert(issues.end(), ini.errors.begin(), ini.errors.end());
    if (has_save && !save_check.ok())
        issues.emplace_back("committed " + std::string(nx::save::save_issue_text(save_check.issue)));
    if (import == nx::save::ImportQueue::incomplete) issues.emplace_back("save import queue is incomplete");
    if (!recovery.error.empty()) issues.emplace_back("save recovery is blocked (" + recovery.error + ")");
    if (ec) issues.push_back("could not list save backups (" + ec.message() + ")");
    if (json) {
        std::printf("{\"ok\":%s,\"folder\":%s,\"settings\":{\"state\":\"%s\",\"path\":%s,\"version\":%s},"
                    "\"save\":{\"state\":\"%s\",\"path\":%s",
                    issues.empty() ? "true" : "false", json_quote(path).c_str(), settings_state,
                    json_quote(qilin::utf8_path(ini.source)).c_str(),
                    ini.readable ? std::to_string(ini.version).c_str() : "null",
                    save_state, json_quote(qilin::utf8_path(save)).c_str());
        if (const auto& save_info = save_check.header; save_check.ok())
            std::printf(",\"version\":%u,\"data_size\":%zu,\"stored_size\":%zu", save_info->version,
                        save_info->data_size, save_info->stored_size);
        else if (has_save)
            std::printf(",\"reason\":%s", json_quote(nx::save::save_issue_code(save_check.issue)).c_str());
        std::printf("},\"import_queue\":\"%s\",\"save_recovery\":{\"action\":\"%s\",\"source\":%s,"
                    "\"temporary_copy\":%s,\"previous_copy\":%s},\"backups\":",
                    queue_state(import), recovery_action(recovery.action),
                    recovery.source.empty() ? "null" : json_quote(qilin::utf8_path(recovery.source)).c_str(),
                    recovery.temporary_copy ? "true" : "false", recovery.previous_copy ? "true" : "false");
        if (ec) std::fputs("null", stdout);
        else std::printf("{\"total\":%zu,\"invalid\":%zu}", backups.size(), static_cast<size_t>(invalid_backups));
        std::fputs(",\"issues\":", stdout);
        print_json_strings(issues);
        std::puts("}");
    } else {
        std::printf("%s\n  Settings: %s\n  Committed save: %s\n  Import queue: %s\n",
                    path.c_str(), settings_state, save_state, queue_state(import));
        if (!recovery.source.empty())
            std::printf("  Save recovery source: %s\n", qilin::utf8_path(recovery.source).c_str());
        if (recovery.temporary_copy) std::puts("  An unfinished save copy is present.");
        if (!ec) std::printf("  Backups: %zu (%zu invalid)\n", backups.size(), static_cast<size_t>(invalid_backups));
        for (const auto& issue : issues) std::fprintf(stderr, "%s\n", issue.c_str());
    }
    return issues.empty() ? 0 : 2;
}
#endif

static int check_save_command(const qilin::CommandLine& args) {
    const auto [requested, json, valid] = inspection_args(args, "--check-save");
    if (!valid) return inspection_error(json, "usage: captaintoad --check-save <file or folder> [--json]");
    const auto file = save_file_path(requested);
    const auto path = qilin::utf8_path(file);
    const auto checked = nx::save::check_save_file(file);
    if (!checked.ok()) return save_validation_error(json, file, checked);
    const auto& info = checked.header;
    if (json)
        std::printf("{\"ok\":true,\"path\":%s,\"version\":%u,\"data_size\":%zu,\"stored_size\":%zu}\n",
                    json_quote(path).c_str(), info->version, info->data_size, info->stored_size);
    else
        std::printf("Save file OK: %s\n"
                    "  Version: %u\n  Declared size: %zu bytes\n  Stored size: %zu bytes\n",
                    path.c_str(), info->version, info->data_size, info->stored_size);
    return 0;
}

static int compare_saves_command(const qilin::CommandLine& args) {
    constexpr std::string_view usage = "usage: captaintoad --compare-saves <file or folder> <file or folder> "
                                       "[--details <ranges>] [--json]";
    const bool json = wants_json(args);
    bool json_seen = false;
    std::array<std::string_view, 2> paths;
    size_t count = 0;
    std::optional<size_t> details;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view arg = args.values()[i];
        if (arg == "--json" && !json_seen) json_seen = true;
        else if (const auto value = launch_value(args, i, "--details"); value && !details) {
            details = qilin::rt::parse_integer<size_t>(*value);
            if (!details || *details > nx::save::kSaveReadLimit)
                return inspection_error(json, "--details needs a nonnegative number of ranges");
        } else if (count < paths.size() && !arg.empty() && !arg.starts_with("--")) paths[count++] = arg;
        else return inspection_error(json, usage);
    }
    if (count != paths.size()) return inspection_error(json, usage);
    const auto left = save_file_path(paths[0]);
    const auto right = save_file_path(paths[1]);
    const auto comparison = nx::save::compare_save_files(left, right, details.value_or(0));
    using Result = nx::save::SaveComparison::Result;
    if (comparison.result == Result::bad_left || comparison.result == Result::bad_right) {
        const bool bad_left = comparison.result == Result::bad_left;
        return save_validation_error(json, bad_left ? left : right, comparison.invalid_file, bad_left ? "left" : "right");
    }
    if (json) {
        const bool same = comparison.result != Result::different_data;
        const auto offset = same ? std::string("null") : std::to_string(comparison.first_difference);
        std::printf("{\"ok\":true,\"same_data\":%s,\"same_storage\":%s,\"first_difference\":%s,"
                    "\"left\":%s,\"right\":%s,\"changed_bytes\":%zu,\"header_changes\":%zu,\"changed_ranges\":%zu,",
                    same ? "true" : "false", comparison.result == Result::same_file_bytes ? "true" : "false",
                    offset.c_str(), json_quote(qilin::utf8_path(left)).c_str(), json_quote(qilin::utf8_path(right)).c_str(),
                    comparison.changed_bytes, comparison.header_changes, comparison.changed_ranges);
        const auto print_metadata = [](const nx::save::SaveInfo& info) {
            std::printf("{\"version\":%u,\"data_size\":%zu,\"stored_size\":%zu,\"padding\":%zu}",
                        info.version, info.data_size, info.stored_size, info.stored_size - info.data_size);
        };
        std::fputs("\"left_info\":", stdout);
        print_metadata(comparison.left);
        std::fputs(",\"right_info\":", stdout);
        print_metadata(comparison.right);
        std::fputs(",\"ranges\":[", stdout);
        for (size_t i = 0; i < comparison.ranges.size(); ++i) {
            const auto& range = comparison.ranges[i];
            std::printf("%s{\"offset\":%zu,\"length\":%zu}", i ? "," : "", range.offset, range.length);
        }
        std::puts("]}");
        return same ? 0 : 1;
    }
    switch (comparison.result) {
    case Result::same_file_bytes:
        std::puts("The save files are identical.");
        return 0;
    case Result::same_data:
        std::puts("The declared save data matches. Stored padding differs.");
        return 0;
    case Result::different_data:
        std::printf("The declared save data differs at byte offset %#zx.\n", comparison.first_difference);
        if (details) {
            std::printf("%zu changed bytes across %zu ranges, including %zu header bytes.\n",
                        comparison.changed_bytes, comparison.changed_ranges, comparison.header_changes);
            for (const auto& range : comparison.ranges)
                std::printf("  offset %#zx, length %zu\n", range.offset, range.length);
        }
        return 1;
    case Result::bad_left:
    case Result::bad_right:
        break;  // returned above
    }
    return 2;
}

static int save_command_result(bool json, int code, std::string_view message, const std::filesystem::path& path = {}) {
    if (json) {
        std::printf("{\"ok\":%s,\"%s\":%s", code ? "false" : "true", code ? "error" : "message",
                    json_quote(message).c_str());
        if (!path.empty()) std::printf(",\"path\":%s", json_quote(qilin::utf8_path(path)).c_str());
        std::puts("}");
    } else {
        std::fprintf(code ? stderr : stdout, "%.*s\n", int(message.size()), message.data());
    }
    return code;
}

struct SaveTransferArgs {
    std::string_view file, data;
    bool json = false, if_empty = false, valid = false;
};

static SaveTransferArgs transfer_save_args(const qilin::CommandLine& args, std::string_view option, bool can_check_queue) {
    SaveTransferArgs parsed;
    parsed.json = wants_json(args);
    int i = 1;
    const auto file = launch_value(args, i, option);
    if (!file || file->empty()) return parsed;
    parsed.file = *file;
    bool json_seen = false;
    for (++i; i < args.count(); ++i) {
        const std::string_view arg = args.values()[i];
        if (arg == "--json" && !json_seen) json_seen = true;
        else if (arg == "--if-empty" && can_check_queue && !parsed.if_empty) parsed.if_empty = true;
        else if (const auto folder = launch_value(args, i, "--data-dir"); folder && !folder->empty() && parsed.data.empty())
            parsed.data = *folder;
        else return parsed;
    }
    parsed.valid = !parsed.data.empty();
    return parsed;
}

static bool lock_save_data(const std::filesystem::path& data, qilin::rt::FileLock& lock, bool json) {
    std::error_code ec;
    // (Another player's folder, <data>/players/<n>, is the game's while it runs with <data>.)
    const auto parent = data.parent_path();
    const auto locked = lock.acquire((parent.filename() == "players" ? parent.parent_path() : data) / "captaintoad.lock", 0, ec);
    if (locked == qilin::rt::FileLockResult::acquired) return true;
    std::string why = ec ? ec.message() : "the lock path must be a regular file";
    if (locked == qilin::rt::FileLockResult::busy) why = "another process is using the folder";
    save_command_result(json, 3, "captaintoad: could not lock " + qilin::utf8_path(data) + " (" + why + ")");
    return false;
}

static std::string queue_guard_problem(const std::filesystem::path& data, bool if_empty) {
    if (!if_empty) return {};
    const auto state = nx::save::import_queue(data);
    if (state == nx::save::ImportQueue::empty) return {};
    return "save import queue is " + std::string(queue_state(state));
}

static int queue_save_command(const qilin::CommandLine& args) {
    const auto options = transfer_save_args(args, "--queue-save", true);
    if (!options.valid)
        return inspection_error(options.json, "usage: captaintoad --queue-save <file> --data-dir <folder> [--if-empty] [--json]");
    const auto file = qilin::native_path(options.file);
    if (const auto check = nx::save::check_save_file(file); !check.ok())
        return save_validation_error(options.json, file, check);
    std::error_code ec;
    const auto data = std::filesystem::absolute(qilin::native_path(options.data), ec);
    if (!ec) std::filesystem::create_directories(data, ec);
    if (ec) return inspection_error(options.json, "captaintoad: could not prepare the data folder (" + ec.message() + ")");
    qilin::rt::FileLock lock;
    if (!lock_save_data(data, lock, options.json)) return 3;
    if (const auto problem = queue_guard_problem(data, options.if_empty); !problem.empty())
        return save_command_result(options.json, 3, problem);
    const auto staged = nx::save::stage_save_file(file, data);
    return save_command_result(options.json, staged.ok ? 0 : 2, staged.message, staged.ok ? data : std::filesystem::path{});
}

static int export_save_command(const qilin::CommandLine& args) {
    const auto options = transfer_save_args(args, "--export-save", false);
    if (!options.valid)
        return inspection_error(options.json, "usage: captaintoad --export-save <file> --data-dir <folder> [--json]");
    std::error_code ec;
    const auto data = std::filesystem::absolute(qilin::native_path(options.data), ec);
    if (ec || !std::filesystem::is_directory(data, ec))
        return inspection_error(options.json, "captaintoad: expected a readable data folder (" + std::string(options.data) + ")");
    qilin::rt::FileLock lock;
    if (!lock_save_data(data, lock, options.json)) return 3;
    const auto target = qilin::native_path(options.file);
    const auto saved = nx::save::export_current_save(data, target);
    return save_command_result(options.json, saved.ok ? 0 : 2, saved.message, saved.ok ? target : std::filesystem::path{});
}

static int restore_backup_command(const qilin::CommandLine& args) {
    const auto options = transfer_save_args(args, "--restore-save-backup", true);
    if (!options.valid)
        return inspection_error(options.json, "usage: captaintoad --restore-save-backup <latest|name|label> "
                                             "--data-dir <folder> [--if-empty] [--json]");
    std::error_code ec;
    const auto data = std::filesystem::absolute(qilin::native_path(options.data), ec);
    if (ec || !std::filesystem::is_directory(data, ec))
        return inspection_error(options.json, "captaintoad: expected a readable data folder (" + std::string(options.data) + ")");
    qilin::rt::FileLock lock;
    if (!lock_save_data(data, lock, options.json)) return 3;
    if (const auto problem = queue_guard_problem(data, options.if_empty); !problem.empty())
        return save_command_result(options.json, 3, problem);
    const auto backups = nx::save::find_save_backups(data, ec);
    if (ec) return inspection_error(options.json, "captaintoad: could not list the save backups (" + ec.message() + ")");
    auto selected = backups.end();
    if (options.file == "latest") {
        selected = std::ranges::find_if(backups, [](const auto& copy) { return copy.valid; });
    } else {
        selected = std::ranges::find_if(backups, [&](const auto& copy) {
            return qilin::utf8_path(copy.folder.filename()) == options.file;
        });
        if (selected == backups.end()) {
            for (auto it = backups.begin(); it != backups.end(); ++it) {
                if (it->backup_label != options.file) continue;
                if (selected != backups.end())
                    return inspection_error(options.json, "multiple backups share that label; use the backup folder name");
                selected = it;
            }
        }
    }
    if (selected == backups.end())
        return inspection_error(options.json, options.file == "latest" ? "no valid save backup was found" :
                                "no backup matches " + std::string(options.file));
    if (!selected->valid) return inspection_error(options.json, "the selected backup is damaged or unreadable");
    const auto saved = nx::save::stage_import(*selected, data);
    return save_command_result(options.json, saved.ok ? 0 : 2, saved.message,
                               saved.ok ? selected->folder : std::filesystem::path{});
}

static const char* import_entry_name(nx::save::ImportEntry state) {
    using Entry = nx::save::ImportEntry;
    switch (state) {
    case Entry::missing: return "missing";
    case Entry::directory: return "directory";
    case Entry::redirected: return "redirected";
    case Entry::obstructed: return "obstructed";
    case Entry::unreadable: return "unreadable";
    }
    return "unreadable";
}

static void print_save_queue(const nx::save::ImportQueueInfo& info, bool json, bool details) {
    if (json) std::printf("{\"ok\":true,\"state\":\"%s\"", queue_state(info.state));
    else {
        const bool queued = info.state == nx::save::ImportQueue::ready;
        const bool incomplete = info.state == nx::save::ImportQueue::incomplete;
        std::puts(queued ? "Save import is queued." : incomplete ? "Save import is incomplete." : "Save import queue is empty.");
    }
    if (details) {
        if (json)
            std::printf(",\"selected\":%s,\"candidates\":[", info.selected.empty() ? "null" :
                        json_quote(qilin::utf8_path(info.selected)).c_str());
        else if (!info.selected.empty())
            std::printf("Selected: %s\n", qilin::utf8_path(info.selected).c_str());
        static constexpr std::array roles{"queued", "previous", "incoming"};
        for (size_t i = 0; i < roles.size(); ++i) {
            const auto& candidate = info.candidates[i];
            const auto path = qilin::utf8_path(candidate.folder);
            const char* state = import_entry_name(candidate.entry);
            const auto reason = candidate.save ? nx::save::save_issue_code(candidate.save->issue) : std::string_view{};
            if (json)
                std::printf("%s{\"role\":\"%s\",\"path\":%s,\"entry\":\"%s\",\"save\":%s}", i ? "," : "",
                            roles[i], json_quote(path).c_str(), state, reason.empty() ? "null" : json_quote(reason).c_str());
            else
                std::printf("  %s %s: %s%s%s\n", roles[i], path.c_str(), state,
                            reason.empty() ? "" : ", ", std::string(reason).c_str());
        }
        if (json) std::putchar(']');
    }
    if (json) std::puts("}");
}

static int manage_local_saves(const qilin::CommandLine& args) {
    const std::string_view option = args.values()[1];
    const bool can_label = option == "--backup-save";
    const bool can_detail = option == "--save-queue-status";
    bool json_seen = false, directory_seen = false, valid = true, details = false;
    std::string_view destination, label;
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view arg = args.values()[i];
        if (arg == "--json" && !json_seen) {
            json_seen = true;
        } else if (arg == "--details" && can_detail && !details) {
            details = true;
        } else if (const auto folder = launch_value(args, i, "--data-dir"); folder && !directory_seen) {
            destination = *folder;
            directory_seen = true;
        } else if (can_label && label.empty()) {
            const auto value = launch_value(args, i, "--label");
            if (!value || value->empty()) valid = false;
            else label = *value;
        } else {
            valid = false;
        }
    }
    if (!valid || destination.empty())
        return inspection_error(wants_json(args), "usage: captaintoad " + std::string(option) + " --data-dir <folder>" +
            (can_label ? " [--label <text>]" : can_detail ? " [--details]" : "") + " [--json]");
    const bool json = json_seen;
    std::error_code ec;
    const auto data = std::filesystem::absolute(qilin::native_path(destination), ec);
    const auto status = ec ? std::filesystem::file_status{} : std::filesystem::status(data, ec);
    if ((!ec && !std::filesystem::exists(status)) || ec == std::errc::no_such_file_or_directory) {
        if (option == "--backup-save") {
            return inspection_error(json, "captaintoad: no committed save to back up");
        }
        if (option == "--list-save-backups") {
            if (json) std::puts("{\"ok\":true,\"backups\":[]}");
        } else {
            print_save_queue(nx::save::inspect_import_queue(data), json, details);
        }
        return 0;
    }
    if (ec || !std::filesystem::is_directory(status))
        return inspection_error(json, "captaintoad: expected a readable data folder (" + std::string(destination) + ")");
    if (option == "--save-queue-status") {
        print_save_queue(nx::save::inspect_import_queue(data), json, details);
        return 0;
    }
    if (option == "--list-save-backups") {
        if (json) {
            const auto backups = nx::save::find_save_backups(data, ec);
            if (ec) return inspection_error(true, "captaintoad: could not list the save backups (" + ec.message() + ")");
            std::fputs("{\"ok\":true,\"backups\":[", stdout);
            for (size_t i = 0; i < backups.size(); ++i) {
                const auto& backup = backups[i];
                std::printf("%s{\"path\":%s,\"name\":%s,\"valid\":%s,\"stored_size\":%llu,\"label\":%s",
                            i ? "," : "", json_quote(qilin::utf8_path(backup.folder / nx::save::kSaveFile)).c_str(),
                            json_quote(qilin::utf8_path(backup.folder.filename())).c_str(),
                            backup.valid ? "true" : "false", static_cast<unsigned long long>(backup.size),
                            backup.backup_label.empty() ? "null" : json_quote(backup.backup_label).c_str());
                if (!backup.valid)
                    std::printf(",\"reason\":%s", json_quote(nx::save::save_issue_code(backup.issue)).c_str());
                std::fputc('}', stdout);
            }
            std::puts("]}");
            return 0;
        }
        const auto backups = nx::save::list_save_backups(data, ec);
        if (ec) return inspection_error(false, "captaintoad: could not list the save backups (" + ec.message() + ")");
        for (const auto& folder : backups) std::puts(qilin::utf8_path(folder / nx::save::kSaveFile).c_str());
        return 0;
    }
    qilin::rt::FileLock lock;
    if (!lock_save_data(data, lock, json)) return 3;
    if (option == "--backup-save") {
        const auto saved = nx::save::backup_current_save(data, label);
        return save_command_result(json, saved.ok ? 0 : 2, saved.message, saved.backup);
    }
    std::string error;
    if (!nx::save::cancel_staged(data, error)) {
        return inspection_error(json, "captaintoad: could not cancel the queued save import (" + error + ")");
    }
    return save_command_result(json, 0, "Cancelled queued save import.");
}
#endif

static std::string installed_module_problem(const std::filesystem::path& path, const nx::ModuleInfo& module) {
    const auto close_file = [](FILE* handle) { std::fclose(handle); };
    const std::unique_ptr<FILE, decltype(close_file)> file(qilin::rt::open_file(path, "rb"), close_file);
    const int64_t size = nx::plat::file_size(file.get());
    std::array<uint8_t, nx::nso::kHeaderBytes> bytes{};
    if (size < int64_t(bytes.size()) || std::fread(bytes.data(), 1, bytes.size(), file.get()) != bytes.size())
        return "cannot read the module header";
    nx::nso::Header header;
    if (!nx::nso::parse_header(bytes, header)) return "not an NSO module";
    if (!nx::nso::matches_module(header, module)) return "the module layout differs from the one this build expects";
    if (const char* problem = nx::nso::layout_problem(header, uint64_t(size), module.data + module.data_size))
        return problem;
    return {};
}

static std::string json_quote(std::string_view value) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string json{"\""};
    for (size_t i = 0; i < value.size();) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c >= 0x80) {
            const size_t width = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3
                                : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
            if (width && width <= value.size() - i) {
                const auto tail = value.substr(i + 1, width - 1);
                const auto next = static_cast<unsigned char>(tail.front());
                if (std::ranges::all_of(tail, [](unsigned char b) { return (b & 0xc0) == 0x80; }) &&
                    !(c == 0xe0 && next < 0xa0) && !(c == 0xed && next >= 0xa0) &&
                    !(c == 0xf0 && next < 0x90) && !(c == 0xf4 && next >= 0x90)) {
                    json += value.substr(i, width);
                    i += width;
                    continue;
                }
            }
            json += "\\ufffd";
        } else if (c < 0x20) {
            json += "\\u00";
            json += hex[c >> 4];
            json += hex[c & 0xf];
        } else {
            if (c == '\\' || c == '"') json += '\\';
            json += static_cast<char>(c);
        }
        ++i;
    }
    json += '"';
    return json;
}

static int check_layout_command(const qilin::CommandLine& args) {
    constexpr std::string_view attached = "--check-layout=";
    const std::string_view option = args.count() > 1 ? args.values()[1] : "";
    std::string_view folder = option.starts_with(attached) ? option.substr(attached.size()) : "";
    bool require_shaders = false, check_modules = false, check_add_ons = false, inventory = false;
    std::vector<std::string_view> required_resources;
    bool folder_given = option.starts_with(attached);
    const bool json = wants_json(args);
    bool json_seen = false;
    const auto fail = [json](std::string message) {
        if (json) std::printf("{\"ok\":false,\"errors\":[%s]}\n", json_quote(message).c_str());
        else std::fprintf(stderr, "%s\n", message.c_str());
        return 2;
    };
    for (int i = 2; i < args.count(); ++i) {
        const std::string_view arg = args.values()[i];
        if (arg == "--require-shaders" && !require_shaders) {
            require_shaders = true;
        } else if (arg == "--check-modules" && !check_modules) {
            check_modules = true;
        } else if (arg == "--check-add-ons" && !check_add_ons) {
            check_add_ons = true;
        } else if (arg == "--inventory" && !inventory) {
            inventory = true;
        } else if (const auto resource = launch_value(args, i, "--require-resource"); resource && !resource->empty()) {
            if (std::ranges::find(required_resources, *resource) == required_resources.end())
                required_resources.push_back(*resource);
        } else if (arg == "--json" && !json_seen) {
            json_seen = true;
        } else if (!folder_given && !arg.starts_with('-')) {
            folder = arg;
            folder_given = true;
        } else {
            return fail("captaintoad: unexpected layout check argument: " + std::string(arg));
        }
    }
    if (!folder_given || folder.empty()) {
        return fail("usage: captaintoad --check-layout <folder with layout.txt> "
                    "[--check-modules] [--check-add-ons] [--require-shaders] [--inventory] [--require-resource <path>] [--json]");
    }
    nx::Process layout;
    if (const std::string error = nx::read_layout(std::string(folder), layout); !error.empty())
        return fail("captaintoad: " + error);
    struct LayoutItem {
        std::string id, path, problem;
    };
    std::vector<LayoutItem> modules, add_ons;
    std::vector<std::string> problems;
    std::vector<std::pair<std::string, nx::LayoutInventory>> inventories;
    std::vector<std::pair<std::string_view, nx::LayoutResource>> resources;
    if (inventory) {
        const auto add_inventory = [&](std::string name, std::string_view root) {
            auto counts = nx::inventory_layout_root(qilin::native_path(root));
            if (!counts.problem.empty()) problems.push_back(name + ": " + counts.problem);
            inventories.emplace_back(std::move(name), std::move(counts));
        };
        add_inventory("exefs", layout.exefs);
        add_inventory("romfs", layout.romfs);
        for (const auto& [id, folder_name] : layout.aoc) {
            char name[21];
            std::snprintf(name, sizeof name, "aoc.%016llx", static_cast<unsigned long long>(id));
            add_inventory(name, folder_name);
        }
    }
    if (!required_resources.empty()) {
        const auto romfs = qilin::native_path(layout.romfs);
        for (const auto requested : required_resources) {
            const auto checked = nx::check_layout_resource(romfs, qilin::native_path(requested));
            if (checked.problem) problems.push_back(std::string(requested) + ": " + checked.problem);
            resources.emplace_back(requested, checked);
        }
    }
    if (check_modules || json) {
        const auto exefs = qilin::native_path(layout.exefs);
        for (const nx::ModuleInfo* module : {&nx_module_main, &nx_module_sdk}) {
            const auto path = exefs / module->name;
            LayoutItem item{module->name, qilin::utf8_path(path), {}};
            if (check_modules) item.problem = installed_module_problem(path, *module);
            if (!item.problem.empty()) problems.push_back(item.path + ": " + item.problem);
            if (json) modules.push_back(std::move(item));
        }
    }
    if (check_add_ons || json) {
        for (const auto& [id, add_on] : layout.aoc) {
            char title[17];
            std::snprintf(title, sizeof title, "%016llx", static_cast<unsigned long long>(id));
            LayoutItem item{title, add_on, {}};
            if (check_add_ons) {
                std::error_code ec;
                if (!nx::valid_aoc_title(id)) item.problem = "title ID does not match this game";
                else if (!std::filesystem::is_directory(qilin::native_path(add_on), ec))
                    item.problem = "missing or unreadable add-on folder";
            }
            if (!item.problem.empty()) problems.push_back("add-on " + item.id + ": " + item.problem + " (" + item.path + ")");
            if (json) add_ons.push_back(std::move(item));
        }
    }
    const auto shader_pack = nx::shader_pack_path(layout);
    std::error_code ec;
    const bool found = std::filesystem::is_regular_file(shader_pack, ec);
    std::string status = found ? "present" : "missing or unreadable";
    std::optional<size_t> shader_entries;
    if (require_shaders) {
#if TOAD_GPU
        auto pack = nx::gpu::ShaderPack::open(shader_pack);
        if (!pack || pack->size() == 0) {
            const std::string error = pack ? "no shader entries" : pack.error();
            problems.push_back("shader pack " + qilin::utf8_path(shader_pack) + ": " + error);
            if (found) status = "invalid";
        } else {
            shader_entries = pack->size();
            status = std::to_string(pack->size()) + (pack->size() == 1 ? " shader index entry" : " shader index entries");
        }
#else
        problems.emplace_back("this build cannot read shader packs");
#endif
    }
    if (json) {
        const auto print_items = [](std::span<const LayoutItem> items, const char* id_key, bool checked) {
            for (size_t i = 0; i < items.size(); ++i) {
                const auto& item = items[i];
                std::printf("%s{\"%s\":%s,\"path\":%s,\"valid\":%s,\"problem\":%s}",
                            i ? "," : "", id_key, json_quote(item.id).c_str(), json_quote(item.path).c_str(),
                            checked ? (item.problem.empty() ? "true" : "false") : "null",
                            item.problem.empty() ? "null" : json_quote(item.problem).c_str());
            }
        };
        std::printf("{\"ok\":%s,\"game\":%s,\"exefs\":%s,\"romfs\":%s,\"add_on_entries\":%zu,"
                    "\"checked_modules\":%s,\"checked_add_ons\":%s,\"shader_pack\":{\"path\":%s,"
                    "\"available\":%s,\"required\":%s,\"status\":%s,\"entries\":%s},\"modules\":[",
                    problems.empty() ? "true" : "false", json_quote(layout.game).c_str(),
                    json_quote(layout.exefs).c_str(), json_quote(layout.romfs).c_str(), layout.aoc.size(),
                    check_modules ? "true" : "false", check_add_ons ? "true" : "false",
                    json_quote(qilin::utf8_path(shader_pack)).c_str(), found ? "true" : "false",
                    require_shaders ? "true" : "false", json_quote(shader_entries ? "checked" : status).c_str(),
                    shader_entries ? std::to_string(*shader_entries).c_str() : "null");
        print_items(modules, "name", check_modules);
        std::fputs("],\"add_ons\":[", stdout);
        print_items(add_ons, "title_id", check_add_ons);
        if (inventory) {
            std::fputs("],\"inventory\":[", stdout);
            for (size_t i = 0; i < inventories.size(); ++i) {
                const auto& [name, info] = inventories[i];
                std::printf("%s{\"name\":%s,\"files\":%ju,\"folders\":%ju,\"bytes\":%ju,\"empty_files\":%ju,"
                            "\"redirects\":%ju,\"other\":%ju,\"complete\":%s}", i ? "," : "", json_quote(name).c_str(),
                            info.files, info.folders, info.bytes, info.empty_files, info.redirects, info.other,
                            info.problem.empty() ? "true" : "false");
            }
        }
        if (!resources.empty()) {
            std::fputs("],\"resources\":[", stdout);
            for (size_t i = 0; i < resources.size(); ++i) {
                const auto& [name, info] = resources[i];
                std::printf("%s{\"path\":%s,\"bytes\":%s,\"problem\":%s}", i ? "," : "", json_quote(name).c_str(),
                            info.problem ? "null" : std::to_string(info.bytes).c_str(),
                            info.problem ? json_quote(info.problem).c_str() : "null");
            }
        }
        std::fputs("],\"errors\":[", stdout);
        for (size_t i = 0; i < problems.size(); ++i)
            std::printf("%s%s", i ? "," : "", json_quote(problems[i]).c_str());
        std::puts("]}");
        return problems.empty() ? 0 : 2;
    }
    if (!problems.empty()) {
        for (const std::string& problem : problems) std::fprintf(stderr, "captaintoad: %s\n", problem.c_str());
        return 2;
    }
    std::printf("Game layout OK: %s\n"
                "  ExeFS: %s\n  RomFS: %s\n  Add-on entries: %zu\n  Shader pack: %s (%s)\n",
                layout.game.c_str(), layout.exefs.c_str(), layout.romfs.c_str(), layout.aoc.size(),
                qilin::utf8_path(shader_pack).c_str(), status.c_str());
    if (check_modules) std::puts("  ExeFS module headers and ranges verified");
    if (check_add_ons) std::puts("  Listed add-on folders verified");
    for (const auto& [name, info] : inventories)
        std::printf("  %s: %ju files, %ju folders, %ju bytes, %ju empty, %ju redirected, %ju other\n",
                    name.c_str(), info.files, info.folders, info.bytes, info.empty_files, info.redirects, info.other);
    for (const auto& [name, info] : resources)
        std::printf("  %s: %ju bytes\n", std::string(name).c_str(), info.bytes);
    return 0;
}

static int game_main(int argc, char** argv) {
    const qilin::CommandLine args(argc, argv);
    std::string game;
    [[maybe_unused]] bool headless = false;
    bool help = false, game_without_folder = false;
#if !defined(QILIN_IOS)
    std::filesystem::path data_override;
#endif
#if TOAD_HAS_HOST
    std::optional<std::array<unsigned, 2>> window_size;
    std::string timing;
    std::filesystem::path screenshot_directory;
    std::vector<std::string> host_args;
    host_args.reserve(args.count() > 1 ? static_cast<size_t>(args.count() - 1) : 0);
#endif
#if TOAD_AUDIO
    std::filesystem::path capture_path;
#endif
#if TOAD_SAVE
    int player = 0;
    if (const char* number = std::getenv("TOAD_PLAYER"); number && *number) {
        player = qilin::rt::parse_integer<int>(number).value_or(0);
        if (player < 1 || player > nx::save::kMostPlayers) {
            std::fprintf(stderr, "captaintoad: TOAD_PLAYER=%s isn't a number from 1 to %d: left out\n", number, nx::save::kMostPlayers);
            player = 0;
        }
    }
#endif
    for (int k = 1; k < args.count(); k++) {
        const std::string a(args.values()[k]);
#if !defined(QILIN_IOS)
        if (const auto value = launch_value(args, k, "--data-dir")) {
            if (value->empty()) {
                std::fprintf(stderr, "captaintoad: --data-dir needs a folder\n");
                return 2;
            }
            data_override = qilin::native_path(*value);
            continue;
        }
#endif
#if TOAD_SAVE
        if (const auto value = launch_value(args, k, "--player")) {
            const auto number = qilin::rt::parse_integer<int>(*value);
            if (!number || *number < 1 || *number > nx::save::kMostPlayers) {
                std::fprintf(stderr, "captaintoad: --player needs a number from 1 to %d\n", nx::save::kMostPlayers);
                return 2;
            }
            player = *number;
            continue;
        }
#endif
#if TOAD_AUDIO
        if (const auto value = launch_value(args, k, "--audio-capture")) {
            if (value->empty()) {
                std::fprintf(stderr, "captaintoad: --audio-capture needs a WAV output path\n");
                return 2;
            }
            capture_path = qilin::native_path(*value);
            continue;
        }
#endif
#if TOAD_HAS_HOST
        if (const auto value = launch_value(args, k, "--window-size")) {
            window_size = parse_window_size(*value);
            if (!window_size) {
                std::fprintf(stderr, "captaintoad: --window-size needs <width>x<height> (64 to 16384 each)\n");
                return 2;
            }
            continue;
        }
#if TOAD_RENDER
        if (const auto value = launch_value(args, k, "--screenshot-dir")) {
            if (value->empty()) {
                std::fprintf(stderr, "captaintoad: --screenshot-dir needs a folder\n");
                return 2;
            }
            std::error_code ec;
            screenshot_directory = std::filesystem::absolute(qilin::native_path(*value), ec);
            if (ec) {
                std::fprintf(stderr, "captaintoad: could not resolve the screenshots folder (%s)\n", ec.message().c_str());
                return 2;
            }
            continue;
        }
        if (const auto value = launch_value(args, k, "--gpu-timing")) {
            if (value->empty()) {
                std::fprintf(stderr, "captaintoad: --gpu-timing needs a CSV output path, on or off\n");
                return 2;
            }
            timing = *value;
            continue;
        }
#endif
        host_args.push_back(a);
#endif
        if (a == "--game") {
            const std::string_view next = k + 1 < args.count() ? args.values()[k + 1] : "";
            game_without_folder = next.empty() || next.starts_with('-') || next == "/?";
            if (!game_without_folder) {
                game = args.values()[++k];
#if TOAD_HAS_HOST
                host_args.push_back(game);
#endif
            }
        } else if (a.starts_with("--game=")) {
            game = a.substr(7);
            game_without_folder = game.empty();
        } else if (a == "--trace") {
            nx::g_trace = true;
        } else if (a == "--headless") {
            headless = true;
        } else if (is_help_option(a)) {
            help = true;
        }
    }
    if (qilin::rt::env_switch("TOAD_TRACE")) nx::g_trace = true;
#if defined(QILIN_IOS) && TOAD_HAS_HOST
    while (game.empty() && !help && !game_without_folder) {  // (the player may copy the game in while the message waits)
        std::string problem;
        game = qilin::utf8_path(nx::find_game_in_documents(qilin::host::ios::documents(), problem));
        if (!game.empty()) {
            nx::Process candidate;
            problem = nx::read_layout(game, candidate);
            if (problem.empty()) {
                qilin::host::ios::leave_out_of_backup(qilin::native_path(game));
                break;
            }
            game.clear();
        }
        if (qilin::host::ios::self_test()) {
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: no game: %s\n", problem.c_str());
            qilin::host::ios::self_test_display();
        }
        if (!qilin::host::ios::ask("Captain Toad: Treasure Tracker", problem.c_str(), "Check again", "Quit")) return 1;
    }
#endif
    if (game.empty() || help || game_without_folder) {
        print_usage(help ? stdout : stderr, game_without_folder && !help);
        return help ? 0 : 2;
    }
#if TOAD_HAS_HOST && TOAD_REPLAY
    nx::replay::Settings replay;
    std::string replay_error;
    if (!nx::replay::settings_from_environment(replay, replay_error, &host_args)) {
        std::fprintf(stderr, "replay: %s\n", replay_error.c_str());
        return 2;
    }
    headless |= replay.headless;
#endif
    {
        // Nobody sits before a run without a window, or a replay: a stop there says so in the log and opens no box.
        bool unattended = headless;
#if TOAD_HAS_HOST && TOAD_REPLAY
        unattended |= replay.active;
#endif
#if defined(_WIN32)
        if (unattended) _putenv("QILIN_NO_STOP_BOX=1");
#else
        if (unattended) setenv("QILIN_NO_STOP_BOX", "1", 1);
#endif
    }
    nx::Process& p = nx::process();
#if TOAD_SAVE
    p.player = player;
#endif
#if TOAD_HAS_HOST
    qilin::host::set_app("captaintoad", "Captain Toad: Treasure Tracker");
#if !defined(QILIN_IOS)
    qilin::host::set_user_folder_override(std::move(data_override));
    // The host's fatal errors before the log opens (no folder for the saves) as the runtime's are, the build named:
    // host_loop sets the same. (iOS keeps the host's own alert until then: nobody sees an app's stderr.)
    qilin::host::set_fatal_handler([](const char* message) { nx::fatal("%s", message); });
#endif
    p.data = qilin::utf8_path(qilin::host::user_folder());
#if !defined(QILIN_IOS)  // (an app runs once, in a container of its own)
    // One copy of the game to a data folder (paths.hpp), before the log is turned over: a second (the launcher's
    // Play pressed twice, a shortcut beside it) replaced the first's working save copy under it and emptied its log.
    if (bool obstructed = false; !qilin::host::lock_user_folder(3000, &obstructed)) {
        const std::string text = obstructed
            ? "Something other than a file is in the way at " + p.data + "/captaintoad.lock. Move it away and start the game again."
            : "The game is running already, with the data folder " + p.data +
                  ".\n\nIf its window is nowhere to be seen, it hangs: end it in the system's list of running programs, or restart "
                  "the computer.";
        std::fprintf(stderr, "%s\ncaptaintoad: %s\n", qilin::rt::build(), text.c_str());
        bool unattended = headless || qilin::rt::env_switch("TOAD_HEADLESS");
#if TOAD_REPLAY
        unattended |= replay.active;
#endif
        if (!unattended && (obstructed || !qilin::host::show_running_copy("Captain Toad: Treasure Tracker")))
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Captain Toad: Treasure Tracker", text.c_str(), nullptr);
        return 3;
    }
#endif
#else
    std::filesystem::path argument;
#if !defined(QILIN_IOS)
    argument = std::move(data_override);
#endif
    std::error_code ec;
    const auto selected = locate_headless_folder(std::move(argument), ec);
    const auto& data_folder = selected.path;
    if (!ec) std::filesystem::create_directories(data_folder, ec);
    if (ec) {
        std::fprintf(stderr, "captaintoad: can't prepare the data folder %s: %s\n",
                     qilin::utf8_path(data_folder).c_str(), ec.message().c_str());
        return 2;
    }
    static qilin::rt::FileLock data_lock;
    const auto status = data_lock.acquire(data_folder / "captaintoad.lock", 3000, ec);
    if (status != qilin::rt::FileLockResult::acquired) {
        const char* reason = status == qilin::rt::FileLockResult::busy ? "another process has it open"
                             : status == qilin::rt::FileLockResult::invalid ? "captaintoad.lock must be a regular file"
                             : "the lock is unavailable";
        std::fprintf(stderr, "captaintoad: can't lock the data folder %s (%s)\n",
                     qilin::utf8_path(data_folder).c_str(), ec ? ec.message().c_str() : reason);
        return 3;
    }
    p.data = qilin::utf8_path(data_folder);
#endif
    nx::set_log_file(p.data + "/captaintoad.log");
    nx::log("%s", qilin::rt::build());  // (the build, first in the log: a run with no game in --game's folder too)
    {
        const std::time_t now = std::time(nullptr);
        std::tm at{};
#if defined(_WIN32)
        const bool known = localtime_s(&at, &now) == 0;
#else
        const bool known = localtime_r(&now, &at) != nullptr;
#endif
        char when[32];  // (which of several logs is the run a report is about)
        if (known && std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &at)) nx::log("started %s", when);
    }
    nx::log("memory: %s", nx::memory_summary().c_str());  // (the guest's ranges: where memory_init put them)
    if (std::string err = nx::read_layout(game, p); !err.empty()) {
        nx::log("captaintoad: %s", err.c_str());
        nx::flush_log();
        // (Started by a double click with a game folder moved or taken away: a console window that came and went.)
        qilin::host::show_stop_reason("Captain Toad: Treasure Tracker", ("The game can't start: " + err).c_str());
        return 2;
    }
#if TOAD_FONT
    // The system fonts nn::pl shares: the player's own, put in the data folder (runtime/font).
    nx::font::set_font_dirs({qilin::native_path(p.data) / "fonts"}, &nx::language);
    nx::font::set_fonts_needed(nx::font::fonts_needed(qilin::native_path(p.romfs), qilin::native_path(p.data) / "mods"));
#endif
    nx::log("game: exefs %s, romfs %s, %zu add-on content, data %s", p.exefs.c_str(), p.romfs.c_str(), p.aoc.size(),
            p.data.c_str());
    {
        // The shader pack is made beside the exefs (nvn_program.cpp opens it there): without it nothing is drawn.
        const std::filesystem::path pack = nx::shader_pack_path(p);
        std::error_code pack_ec;
        if (!std::filesystem::is_regular_file(pack, pack_ec)) {
            // In the log too (it is what a player sends with a report of a black window), not only on the console.
            nx::log("captaintoad: no shader pack at %s: the game runs but draws nothing. Make it with "
                    "tools/gpu/build_shader_cache.py (README, \"Shader pack\").",
                    qilin::utf8_path(pack).c_str());
#if TOAD_HAS_HOST
            // (Not show_stop_reason, which is a program's last word.)
            if (!headless && !qilin::host::messages_are_seen())
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Captain Toad: Treasure Tracker",
                                         ("The game's shaders are missing (" + qilin::utf8_path(pack) + "): it runs, but its "
                                          "picture stays black. Build the game again to make them.").c_str(), nullptr);
#endif
        }
    }
#if TOAD_AUDIO
    if (!capture_path.empty()) nx::audio::hle::set_capture_path(std::move(capture_path));
#endif
    nx::plat::set_guest_exit_cleanup(nx::guest_exit_cleanup);
    // The guest runs on a thread of its own with a large stack: recompiled calls nest as deeply as the game's.
    const auto start = [] { nx::plat::start_thread(nx::boot, nullptr, 256ull << 20); };
#if TOAD_HAS_HOST
#if TOAD_REPLAY
    nx::replay::set_log([](const char* line) { nx::log("%s", line); });
    if (!nx::replay::start_reported(replay)) return 2;
#endif
    if (!window_size) {
        if (const char* size = std::getenv("TOAD_WINDOW"); size && *size) {
            window_size = parse_window_size(size);
            if (!window_size) nx::log("TOAD_WINDOW=%s isn't <width>x<height> (64 to 16384 each, e.g. 1920x1080): left out", size);
        }
    }
    const auto [window_w, window_h] = window_size.value_or(std::array{0u, 0u});
    nx::host_loop({.headless = headless, .width = window_w, .height = window_h, .data = p.data, .timing = std::move(timing),
                   .screenshot_directory = std::move(screenshot_directory), .args = std::move(host_args),
                   .prepare = nx::prepare, .start = start});
#else
#if TOAD_SAVE
    const auto imported = nx::save::at_startup(nx::save::player_folder(qilin::native_path(p.data), nx::fs_player()), nx::save::Environment::current(),
                                               nx::save::choose_from_environment);
    if (!imported.message.empty()) nx::log("save: %s", imported.message.c_str());
#endif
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
    char problem[2048];
    if (nx::memory_try_init(problem, sizeof problem)) {
        unsetenv("TOAD_RESERVE_ATTEMPT");  // (the menu's "start again" keeps the environment: it had fewer tries each time)
        return;
    }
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
    // The build (the game, its version and the platform): the log's first line, and named in a fatal error's or a
    // fault's report, from here on (memory_init's below included).
    qilin::rt::set_build("Captain Toad: Treasure Tracker QilinRecomp " TOAD_VERSION);
    qilin::host::watch_memory();  // memory refused is tried again for a moment before it stops the game
    if (argc == 2 && is_help_option(argv[1])) {
        print_usage(stdout, false);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::puts(qilin::rt::build());
        return 0;
    }
    std::set_terminate(nx::on_terminate);
    if (argc >= 2) {
        const std::string_view first = argv[1];
#if !defined(QILIN_IOS)
        if (first == "--print-data-folder") return print_data_folder_command(qilin::CommandLine(argc, argv));
#endif
#if TOAD_HAS_HOST
        if (first == "--list-devices" || first.starts_with("--list-devices="))
            return list_devices_command(qilin::CommandLine(argc, argv));
#endif
        if (first == "--check-layout" || first.starts_with("--check-layout="))
            return check_layout_command(qilin::CommandLine(argc, argv));
#if TOAD_RENDER
        if (first == "--check-pipeline-file" || first.starts_with("--check-pipeline-file="))
            return check_pipeline_file_command(qilin::CommandLine(argc, argv));
        if (first == "--check-pipeline-manifest" || first.starts_with("--check-pipeline-manifest="))
            return check_pipeline_manifest_command(qilin::CommandLine(argc, argv));
        if (first == "--merge-pipeline-manifests" || first.starts_with("--merge-pipeline-manifests="))
            return merge_pipeline_manifests_command(qilin::CommandLine(argc, argv));
#endif
#if TOAD_REPLAY
        if (first == "--check-replay" || first.starts_with("--check-replay="))
            return check_replay_command(qilin::CommandLine(argc, argv));
#endif
#if TOAD_GPU
        if (first == "--check-shader-pack" || first.starts_with("--check-shader-pack="))
            return check_shader_pack_command(qilin::CommandLine(argc, argv));
#endif
#if TOAD_SETTINGS
        if (first == "--check-settings" || first.starts_with("--check-settings="))
            return check_settings_command(qilin::CommandLine(argc, argv));
        if (first == "--normalize-settings") return normalize_settings_command(qilin::CommandLine(argc, argv));
        if (first == "--export-bindings") return normalize_settings_command(qilin::CommandLine(argc, argv), true);
        if (first == "--compare-settings") return compare_settings_command(qilin::CommandLine(argc, argv));
        if (first == "--list-controls") return list_controls_command(qilin::CommandLine(argc, argv));
        if (first == "--show-settings") return show_settings_command(qilin::CommandLine(argc, argv));
        if (first == "--merge-settings") return merge_settings_command(qilin::CommandLine(argc, argv));
#endif
#if TOAD_SAVE
#if TOAD_SETTINGS
        if (first == "--profile-status" || first.starts_with("--profile-status="))
            return profile_status_command(qilin::CommandLine(argc, argv));
#endif
        if (first == "--check-save" || first.starts_with("--check-save="))
            return check_save_command(qilin::CommandLine(argc, argv));
        if (first == "--compare-saves") return compare_saves_command(qilin::CommandLine(argc, argv));
        if (first == "--queue-save" || first.starts_with("--queue-save="))
            return queue_save_command(qilin::CommandLine(argc, argv));
        if (first == "--export-save" || first.starts_with("--export-save="))
            return export_save_command(qilin::CommandLine(argc, argv));
        if (first == "--restore-save-backup" || first.starts_with("--restore-save-backup="))
            return restore_backup_command(qilin::CommandLine(argc, argv));
        if (first == "--save-queue-status" || first == "--cancel-queued-save" ||
            first == "--backup-save" || first == "--list-save-backups")
            return manage_local_saves(qilin::CommandLine(argc, argv));
#endif
    }
    nx::plat::fine_timer();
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
