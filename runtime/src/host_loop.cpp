// The program's main thread with the host layer: the window, the renderer's replay and the controllers. The game's
// threads never touch the Display: input is read here after each poll and handed over under a lock, and rumble
// goes the other way.
#include "host_loop.hpp"

#include <array>
#include <cmath>
#include <functional>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <nx/fsr3_config.hpp>
#include <nx/pacing/pacing.hpp>
#include <nx/render/render.hpp>
#include <nx/runtime.h>
#include <qilin/host/display.hpp>

#if TOAD_HID
#include <nx/hid/hid.hpp>
#endif
#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif
#if TOAD_GAME
#include <nx/game/overrides.h>
#endif
#if TOAD_AUDIO
#include <memory>

#include <nx/audio/hle.h>
#include <qilin/host/audio.hpp>
#endif
#if TOAD_SETTINGS_APPLY
#include <SDL3/SDL_video.h>

#include <nx/settings/apply.hpp>
#include <qilin/path.hpp>
#endif
#if TOAD_SETTINGS_MENU
#include <nx/settings/menu.hpp>
#endif
#if TOAD_SAVE
#include <nx/save/import.hpp>
#include <qilin/path.hpp>
#if TOAD_SAVE_ASK
#include <nx/save/ask.hpp>
#endif
#endif

#if TOAD_REPLAY && TOAD_RENDER
#include <nx/render/pipelines.hpp>
#endif
#if TOAD_POST && TOAD_RENDER
#include <memory>

#include <nx/post/post.hpp>
#include <nx/render/present.hpp>
#endif

#include "nvn/nvn.hpp"
#include "process.hpp"
#include "guest_sched.h"

namespace nx {

namespace {

#if TOAD_HID
constexpr int kPlayers = 4;
// The settings' bindings: a controller's state and the keyboard (null: none held) to the game's pad.
using RemapFn = std::function<qilin::host::PadState(const qilin::host::PadState& pad, const bool* keys, int key_count)>;

class DisplayPads final : public hid::PadSource {
public:
    // Main thread, after Display::poll. `remap`: the settings' bindings for the first player (null: the host's).
    // `idle`: the game gets no input (the menu is open).
    void sample(qilin::host::Display& d, const RemapFn& remap, bool idle) {
        std::array<qilin::host::PadState, kPlayers> pads;
        std::array<bool, kPlayers> connected{};
        std::array<std::vector<qilin::host::MotionReading>, kPlayers> motion;
        int key_count = 0;
        const bool* keys = d.keys_down(key_count);
        for (int k = 0; k < kPlayers; k++) {
            pads[k] = idle ? qilin::host::PadState{} : k == 0 && remap ? remap(d.pad_state(0), keys, key_count) : d.pad_state(k);
            connected[k] = k == 0 || d.pad_connected(k);
            motion[k] = d.take_motion(k);
        }
        // For two players with one controller: the keyboard alone and that controller alone (hid::Config::
        // keyboard_player; the bindings need the settings).
        qilin::host::PadState keyboard, controller;
        const bool can_split = remap && d.pad_connected(0) && !d.pad_connected(1);
        if (can_split && !idle) keyboard = remap(qilin::host::PadState{}, keys, key_count), controller = remap(d.pad_state(0), nullptr, 0);
        float mx = 0, my = 0;
        const bool has_mouse = d.mouse_moved(mx, my);
        const uint32_t held = d.buttons();
        const bool left = (held & qilin::host::kPadClick) != 0, right = (held & qilin::host::kPadMouseRight) != 0;
        const bool focused = d.focused();
#if TOAD_GAME
        // The mouse already has a system cursor. Only the gamepad's stick pointer needs the game ring.
        if (!idle && focused && d.pad_connected(0) && hid::stick_pointer_on()) nx::game::note_pointer_activity();
#endif
        std::array<bool, kPlayers> rumble;
        {
            std::lock_guard lk(lock_);
            pads_ = pads, connected_ = connected;
            can_split_ = can_split, keyboard_ = keyboard, controller_ = controller;
            for (int k = 0; k < kPlayers; k++)
                motion_[k].insert(motion_[k].end(), motion[k].begin(), motion[k].end());
            if (has_mouse) mouse_x_ = mx, mouse_y_ = my, has_mouse_ = true;
            left_ = left, right_ = right, focused_ = focused;
            rumble = rumble_;
        }
        for (int k = 0; k < kPlayers; k++)
            if (rumble[k] != rumbling_[k]) d.rumble_pad(k, rumbling_[k] = rumble[k]);
    }

    qilin::host::PadState pad(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers ? pads_[player] : qilin::host::PadState{};
    }
    bool touch(float&, float&) const override { return false; }
    void rumble(int player, float lo, float hi) override {
        std::lock_guard lk(lock_);
        if (player >= 0 && player < kPlayers) rumble_[player] = lo > 0.2f || hi > 0.2f;
    }
    std::vector<qilin::host::MotionReading> take_motion(int player) override {
        std::lock_guard lk(lock_);
        if (player < 0 || player >= kPlayers) return {};
        return std::exchange(motion_[player], {});
    }
    bool connected(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers && connected_[player];
    }
    bool mouse(float& x, float& y, bool& left, bool& right) const override {
        std::lock_guard lk(lock_);
        x = mouse_x_, y = mouse_y_, left = left_, right = right_;
        return has_mouse_;
    }
    bool split(qilin::host::PadState& keyboard, qilin::host::PadState& controller) const override {
        std::lock_guard lk(lock_);
        if (!can_split_) return false;
        keyboard = keyboard_, controller = controller_;
        return true;
    }
    bool focused() const override {
        std::lock_guard lk(lock_);
        return focused_;
    }

private:
    mutable std::mutex lock_;
    std::array<qilin::host::PadState, kPlayers> pads_{};
    std::array<bool, kPlayers> connected_{true};
    std::array<std::vector<qilin::host::MotionReading>, kPlayers> motion_;
    float mouse_x_ = 0, mouse_y_ = 0;
    bool has_mouse_ = false, left_ = false, right_ = false, focused_ = true;
    bool can_split_ = false;
    qilin::host::PadState keyboard_{}, controller_{};
    std::array<bool, kPlayers> rumble_{};
    std::array<bool, kPlayers> rumbling_{};  // main thread only
};
#endif

}  // namespace

void host_loop(const HostOptions& options) {
    // The host's fatal errors (a lost GPU, out of device memory, a surface lost for good) into the game's log, as its
    // own are: without this they went to stderr only, which a player's windowed program has nowhere to show.
    qilin::host::set_fatal_handler([](const char* message) { fatal("%s", message); });
#if TOAD_REPLAY
    replay::set_log([](const char* line) { log("%s", line); });
    if (!replay::start_from_env()) std::_Exit(2);
    const bool replaying = replay::active();
    pacing::set_fixed_time(replaying);  // the engine's steps by the frame grid, not the clock
#else
    const bool replaying = false;
#endif
#if TOAD_SETTINGS_APPLY
    // The settings: <data>/captaintoad.ini, with this run's command line and environment over it. A replay takes
    // the defaults (and its overrides): the same run on every machine.
    static settings::Settings base;
    std::vector<std::string> errors;
    const settings::Overrides overrides = settings::parse_overrides(options.args, [](const char* name) -> const char* { return std::getenv(name); }, errors);
    bool writable = false;
    if (replaying) {
        base = settings::default_settings();
    } else {
        settings::Loaded loaded = settings::load_settings(qilin::native_path(options.data));
        for (const std::string& line : loaded.log) log("settings: %s", line.c_str());
        errors.insert(errors.end(), loaded.problems.begin(), loaded.problems.end());
        base = std::move(loaded.settings);
        writable = loaded.writable;
    }
    for (const std::string& e : errors) log("settings: %s", e.c_str());
    for (const std::string& said : overrides.said) log("settings: this run: %s", said.c_str());
    const settings::Settings started = settings::effective(base, overrides);
#endif
    qilin::host::Display::Options o;
    o.headless = options.headless;
#if TOAD_REPLAY
    o.headless = o.headless || replay::headless();
#endif
    if (options.width && options.height) o.width = options.width, o.height = options.height;
#if TOAD_SETTINGS_APPLY
    // The window made full screen (and on its display) at once, as the settings say: its size, and so a wide
    // preset's exact shape (settings.cpp), is known before the game sets up its frame buffers.
    if (!o.headless) o.fullscreen = started.fullscreen, o.monitor = started.monitor;
    o.picture = settings::picture_of(started);
#endif
    qilin::host::Display display(o);
#if TOAD_SETTINGS_APPLY && TOAD_RENDER
    configure_fsr3(started.fsr3_mode, started.fsr3_frame_generation, display.gpu().fsr3_storage_images);
#elif TOAD_RENDER
    configure_fsr3(Fsr3Mode::off, false, display.gpu().fsr3_storage_images);
#endif
#if TOAD_POST && TOAD_RENDER
    // The passes between the renderer's present copy and the display: FXAA and the area downscale (runtime/post).
    // The program ends with _Exit: the hooks and the passes are never torn down.
    static std::unique_ptr<post::Post> post_passes = std::make_unique<post::Post>(display.gpu());
    static std::mutex post_lock;
    static post::Options post_options;
    render::set_present_filter([&display](VkCommandBuffer cmd, const render::PresentFrame& f) {
        post::Options opts;
        {
            std::lock_guard lk(post_lock);
            opts = post_options;
        }
        const VkExtent2D e = display.shown_extent(float(f.width) / float(f.height), f.height);
        const bool fxaa = post::fxaa_at(opts, false) == post::FxaaAt::present;
        const post::Frame out = post_passes->process(cmd, {f.image, f.view, f.width, f.height, f.format},
                                                     {e.width, e.height}, fxaa, opts.area_downscale);
        return render::PresentFrame{out.image, out.view, out.width, out.height, out.format};
    });
    render::set_view_retired([](VkImageView v) { post_passes->forget(v); });
#endif
#if TOAD_REPLAY && TOAD_RENDER
    if (replaying) {  // every draw drawn, whatever the compile threads have built yet: the same picture every run
        render::PipelineOptions po = render::pipeline_options();
        po.missing = render::MissingPipeline::wait;
        po.progress_bar = false;
        render::set_pipeline_options(po);
    }
#endif
    render::attach(display);
#if TOAD_AUDIO
    // The game's audio renderer (runtime/audio) into the family's output, stereo.
    // The output can be opened again on another device or with another latency (the settings menu) while the pump
    // pushes to it: under audio_lock, which the pump's push holds.
    static std::mutex audio_lock;
#if TOAD_SETTINGS_APPLY
    static auto audio_out = std::make_unique<qilin::host::AudioOut>(started.sound_device, started.sound_latency_ms);
#else
    static auto audio_out = std::make_unique<qilin::host::AudioOut>();
#endif
    audio::hle::set_output([](const int16_t* pcm, size_t frames, int, unsigned rate) {
        std::lock_guard lk(audio_lock);
        audio_out->push(pcm, frames, rate);
        // Every 10 s of sound: how the device was kept fed (the latency it adds is target_ms + a device period).
        static uint64_t pushed = 0;
        pushed += frames;
        if (pushed >= 10u * rate) {
            pushed = 0;
            const qilin::host::AudioOut::Stats st = audio_out->take_stats();
            log("audio out: queued avg %.1f ms max %.1f ms (target %.1f ms, device period %.1f ms), speed %.4f, "
                "ran dry %u, dropped %u (%.1f ms), outage %.1f ms",
                st.average_ms, st.max_ms, audio_out->target_ms(), audio_out->device_period_ms(), st.ratio,
                unsigned(st.empty), unsigned(st.dropped), st.dropped_ms, st.outage_ms);
        }
    });
    // After a hold-up too long to make up, the pump refills the output's queue at once, its target's worth. (Set
    // here, once: the output callback runs under the pump's lock.)
    audio::hle::set_lead(std::chrono::milliseconds(static_cast<long long>(audio_out->target_ms())));
#if TOAD_REPLAY
    // A replay's sound follows its frames (60 a second of guest time), not the host's clock.
    // With its guest threads taking turns (guest_sched.h), the pump sleeps on the guest's clock instead.
    if (replay::active() && sched::on()) audio::hle::set_guest_timed(true);
    else if (replay::active()) audio::hle::set_pace([] { return double(replay::frame()) / 60.0; });
#endif
#endif
#if TOAD_SETTINGS_APPLY
    settings::Hooks hooks;
    hooks.operation_mode = [](bool on) { set_handheld(on); };
    hooks.language = [](const std::string& code) { set_language(code); };
#if TOAD_AUDIO
    static unsigned volume_percent = 100;
    static bool volume_muted = false;
    hooks.volume = [](unsigned percent, bool muted) {
        std::lock_guard lk(audio_lock);
        volume_percent = percent, volume_muted = muted;
        audio_out->set_volume(percent, muted);
    };
    hooks.sound_output = [](const std::string& device, unsigned latency_ms) {
        // Opened first, then swapped: the pump waits only for the swap. (The renderer's lead stays the start's.)
        auto next = std::make_unique<qilin::host::AudioOut>(device, latency_ms);
        std::unique_ptr<qilin::host::AudioOut> old;
        {
            std::lock_guard lk(audio_lock);
            next->set_volume(volume_percent, volume_muted);
            old = std::exchange(audio_out, std::move(next));
        }
        log("audio out: now %s, %u ms ahead", device.empty() ? "the system's default device" : device.c_str(),
            latency_ms);
    };
#endif
    hooks.host = [&display](const settings::Settings& edited) {
        settings::Settings s = edited;
        static int last_cap = -1;
        const int cap = settings::frame_rate_of(s);
        if (cap != last_cap) {
            display.reset_frame_times();
            last_cap = cap;
            if (cap == settings::kUnlockedFps) log("host: render frame cap unlocked");
            else log("host: render frame cap %d FPS", cap);
        }
        const bool wide = s.aspect == settings::Aspect::r21_9 || s.aspect == settings::Aspect::r32_9;
        display.set_aspect_match(wide ? settings::kAspectMatch : 0.0f);
        if (fsr3_config().enabled()) {
            s.fsr = false;
            s.anti_aliasing = settings::AntiAliasing::off;
        }
#if TOAD_SETTINGS_MENU
        settings::apply_to_display(display, s);
#else
        display.set_picture(settings::picture_of(s));
        if (display.fullscreen() != s.fullscreen) display.set_fullscreen(s.fullscreen);
#endif
        // The display's refresh for the frame caps' grid, and how far ahead the game may run of it.
        const float hz = display.refresh_rate();
        pacing::set_display(pacing::Rate{uint32_t(std::lround(double(hz) * 1000.0)), 1000}, s.vsync, s.variable_refresh);
        render::set_frames_ahead(pacing::frames_ahead(s.vsync, s.low_latency));
        render::set_present_at_flip(!s.vsync || s.variable_refresh);  // (FIFO vsync paces the frames itself)
        render::set_anisotropy(float(s.anisotropic_filtering ? s.anisotropic_filtering : 1));
#if TOAD_POST && TOAD_RENDER
        {
            std::lock_guard lk(post_lock);
            post_options = {post::AntiAliasing(s.anti_aliasing), s.aa_ui, s.anisotropic_filtering, s.area_downscale};
        }
#endif
    };
    settings::set_hooks(std::move(hooks));
    const auto window_size = [&display](unsigned& w, unsigned& h) {
        int iw = 0, ih = 0;
        auto* window = static_cast<SDL_Window*>(display.sdl_window());
        if (!window) return false;
        // Full screen, the monitor's own mode (the window may still be at its windowed size while it changes over;
        // a 21:9 preset then takes the monitor's exact shape from the first frame, settings.cpp).
        if (display.fullscreen())
            if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
                m && m->w > 0 && m->h > 0) {
                const float density = m->pixel_density > 0.0f ? m->pixel_density : 1.0f;
                w = unsigned(std::lround(float(m->w) * density)), h = unsigned(std::lround(float(m->h) * density));
                return true;
            }
        if (!SDL_GetWindowSizeInPixels(window, &iw, &ih) || iw <= 0 || ih <= 0) return false;
        w = unsigned(iw), h = unsigned(ih);
        return true;
    };
    unsigned window_w = 0, window_h = 0;
    if (o.headless && options.width && options.height) {
        settings::set_window(options.width, options.height);
    } else if (window_size(window_w, window_h)) {
        settings::set_window(window_w, window_h);
        log("host: the picture's area %ux%u (aspect %.4f)%s", window_w, window_h, double(window_w) / double(window_h),
            display.fullscreen() ? ", full screen" : "");
    }
    bool focused = display.focused();
    settings::apply_settings(started, settings::Apply::startup);  // before the game boots
#endif
#if TOAD_SETTINGS_MENU
    std::unique_ptr<settings::Menu> menu;
    if (!o.headless && !replaying) {
        menu = std::make_unique<settings::Menu>(display, base, overrides, qilin::native_path(options.data),
                                                settings::Menu::Game{}, writable);
        for (const std::string& e : errors) menu->notify(e);
    }
#endif
#if TOAD_HID
    static DisplayPads pads;
    hid::PadSource* source = &pads;
#if TOAD_REPLAY
    if (replaying) {  // the script's controllers, and nothing of the host's mapped on top
        source = replay::pad_source();
        hid::Config config = hid::config();
        config.stick_pointer = false, config.mouse_gyro = false;
        hid::set_config(config);
    }
#endif
    hid::set_pad_source(source);
    RemapFn remap;
#if TOAD_SETTINGS_APPLY
    // The first player's controls as the settings bind them: the keyboard and the controller.
    static settings::Remapper remapper;
    const auto look_up = [&display] {
        const settings::Settings s = settings::applied();
        remapper.look_up(s.controls,
                         [](const char* name, void* d) { return static_cast<qilin::host::Display*>(d)->key_code(name); },
                         &display);
    };
    look_up();
    remap = [](const qilin::host::PadState& pad, const bool* keys, int key_count) {
        return remapper.apply(pad, keys, key_count);
    };
#endif
#endif
#if TOAD_REPLAY
    replay::attach_display();
#endif
#if TOAD_SAVE
    // Before the game mounts its save: a staged import put in place, or on the first start, a save brought in from
    // an emulator if the player wants it (a message box; without a window, TOAD_IMPORT_SAVE says).
    if (!replaying) {
        save::Chooser choose = save::choose_from_environment;
#if TOAD_SAVE_ASK
        if (!o.headless) choose = save::message_box_chooser();
#endif
        const save::Result r = save::at_startup(qilin::native_path(options.data), save::Environment::current(), choose);
        if (!r.message.empty()) log("save: %s", r.message.c_str());
    }
#endif
    nvn::preload_shaders();
    if (options.start) options.start();
    while (display.poll()) {
        bool menu_open = false;
#if TOAD_SETTINGS_MENU
        if (menu && menu->ok()) {
            menu->tick();
            if (menu->quit_requested()) break;
            menu_open = menu->is_open();
#if TOAD_HID && TOAD_SETTINGS_APPLY
            if (menu->take_controls_changed()) look_up();
#endif
        }
#endif
#if TOAD_SETTINGS_APPLY
        if (unsigned w = 0, h = 0; window_size(w, h) && (w != window_w || h != window_h))
            settings::set_window(window_w = w, window_h = h);
        if (const bool f = display.focused(); f != focused) settings::set_focused(focused = f);
#endif
#if TOAD_HID
        if (!replaying) pads.sample(display, remap, menu_open);
#endif
        (void)menu_open;
        render::pump_wait(1000);  // up to 1 ms for the game's next work, then poll the window again
#if TOAD_REPLAY
        replay::shown(render::presented(), [&] { return display.read_back(); }, o.width, o.height);
        if (replay::finished()) break;
#endif
    }
    (void)replaying;
    log("host: the end (the window closed, the menu's quit or the replay's end)");
    // The renderer let go of the GPU first: it saves the pipeline cache and waits for its work. Then out, with the
    // game's threads still running: no destructors.
    render::detach();
    stub_report();
    std::_Exit(0);
}

}  // namespace nx
