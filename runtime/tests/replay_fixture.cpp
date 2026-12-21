// Synthetic guest entry for the native replay test. No game data or generated game code is used.
#include <chrono>
#include <iterator>
#include <memory>
#include <thread>

#include <nx/module.h>
#include <nx/render/render.hpp>
#include <nx/replay/replay.hpp>
#include <nx/runtime.h>

namespace {

void run_scene(nx::CPU&) {
    using namespace nx::render;
    constexpr TextureId color = 0xABC;
    create_texture(color, {.nvn_format = 0x25, .width = 64, .height = 32, .render_target = true, .window = true});
    set_window_origin(1);
    for (unsigned frame = 1; frame <= 6; ++frame) {
        auto commands = std::make_shared<CommandList>();
        commands->commands = {
            SetRenderTargets{{color}, 0, {}}, SetViewport{0, 0, 64, 32}, SetScissor{{0, 0, 64, 32}},
            ClearColor{0, {float(frame) / 10, 0.25f, 0.5f, 0.75f}, 0xF},
            SetScissor{{8, 8, 8, 8}}, ClearColor{0, {1, 1, 0, 1}, 0xF},
        };
        const std::shared_ptr<const CommandList> submitted[] = {commands};
        submit(submitted);
        present(color);
        nx::replay::on_present();
    }
    // The host waits for the last picture, closes its captures, and ends the process.
    for (;;) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

constexpr nx::FuncEntry kMainFunctions[] = {{0x100, run_scene}};
constexpr nx::Symbol kMainSymbols[] = {{"_ZN2nn4init5StartEmmPFvvES2_", 0x100, 4, 2, 1, 0}};

constexpr nx::ModuleInfo module(const char* name, uint64_t base) {
    nx::ModuleInfo info{};
    info.name = name;
    info.base = base;
    info.text_size = 0x140;
    info.ro = 0x1000;
    info.ro_size = 0x10;
    info.data = 0x2000;
    info.data_size = 0x10;
    info.bss = 0x2010;
    info.bss_size = 0xff0;
    return info;
}

constexpr nx::ModuleInfo main_module() {
    auto info = module("main", NX_BASE);
    info.funcs = kMainFunctions;
    info.func_count = std::size(kMainFunctions);
    info.symbols = kMainSymbols;
    info.symbol_count = std::size(kMainSymbols);
    return info;
}

}  // namespace

extern const nx::ModuleInfo nx_module_main = main_module();
extern const nx::ModuleInfo nx_module_sdk = module("sdk", NX_BASE + 0x10000000);
