// The program's main thread with the host layer: the window, the renderer's replay and the controllers. The game's
// threads never touch the Display: input is read here after each poll and handed over under a lock, and rumble
// goes the other way.
#include "host_loop.hpp"

#include <algorithm>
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
#include <SDL3/SDL_hints.h>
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

bool fs_wait_idle(int ms);  // hle_fs.cpp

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
        const bool focused = d.focused();
        if (idle || !focused) wait_control_release_ = true;
        const bool blocked = wait_control_release_;
        const uint32_t held = d.buttons();
        bool active = held || (blocked && keys && std::any_of(keys, keys + key_count, [](bool down) { return down; }));
        const auto moved = [](float x, float y) { return x * x + y * y > 0.10f * 0.10f; };
        for (int k = 0; k < kPlayers; k++) {
            const auto raw = d.pad_state(k);
            pads[k] = blocked ? qilin::host::PadState{} : k == 0 && remap ? remap(raw, keys, key_count) : raw;
            connected[k] = k == 0 || d.pad_connected(k);
            motion[k] = d.take_motion(k);
            if (blocked) {
                active |= raw.buttons || moved(raw.left_x, raw.left_y) || moved(raw.right_x, raw.right_y) ||
                          raw.left_trigger > 0.10f || raw.right_trigger > 0.10f;
            }
        }
        // For two players with one controller: the keyboard alone and that controller alone (hid::Config::
        // keyboard_player; the bindings need the settings).
        qilin::host::PadState keyboard, controller;
        if (!idle && focused && !active) wait_control_release_ = false;
        const bool can_split = remap && d.pad_connected(0) && !d.pad_connected(1);
        if (can_split && !blocked) keyboard = remap(qilin::host::PadState{}, keys, key_count), controller = remap(d.pad_state(0), nullptr, 0);
        float mx = 0, my = 0;
        const bool has_mouse = !blocked && d.mouse_moved(mx, my);
        const bool left = !blocked && (held & qilin::host::kPadClick) != 0;
        const bool right = !blocked && (held & qilin::host::kPadMouseRight) != 0;
#if TOAD_GAME
        // The mouse already has a system cursor. Only the gamepad's stick pointer needs the game ring.
        if (!blocked && d.pad_connected(0) && hid::stick_pointer_on()) nx::game::note_pointer_activity();
#endif
        std::array<std::array<float, 2>, kPlayers> rumble;
        {
            std::lock_guard lk(lock_);
            pads_ = pads, connected_ = connected;
            can_split_ = can_split, keyboard_ = keyboard, controller_ = controller;
            constexpr size_t kMotionBacklog = 200;
            for (int k = 0; k < kPlayers; k++) {
                auto& queue = motion_[k];
                if (blocked) {
                    queue.clear();
                    continue;
                }
                const size_t count = std::min(motion[k].size(), kMotionBacklog);
                const size_t keep = std::min(queue.size(), kMotionBacklog - count);
                queue.erase(queue.begin(), queue.end() - keep);
                queue.insert(queue.end(), motion[k].end() - count, motion[k].end());
            }
            if (blocked) has_mouse_ = false;
            if (has_mouse) mouse_x_ = mx, mouse_y_ = my, has_mouse_ = true;
            left_ = left, right_ = right, focused_ = focused;
            rumble = rumble_;
        }
        // The host renews short vibration commands and paces failed retries.
        for (int k = 0; k < kPlayers; k++)
            d.rumble_pad(k, blocked ? 0.0f : rumble[size_t(k)][0], blocked ? 0.0f : rumble[size_t(k)][1]);
    }

    qilin::host::PadState pad(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers ? pads_[player] : qilin::host::PadState{};
    }
    bool touch(float&, float&) const override { return false; }
    void rumble(int player, float lo, float hi) override {
        std::lock_guard lk(lock_);
        // As strong as the game asks (it was on, at full strength, above 0.2 and off below: every faint effect lost).
        if (player >= 0 && player < kPlayers) rumble_[size_t(player)] = {lo, hi};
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
    std::array<std::array<float, 2>, kPlayers> rumble_{};
    bool wait_control_release_ = false;  // main thread only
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
        for (const std::string& line : loaded.log) log("%s", line.c_str());  // (each says settings: itself)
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
    if (!o.headless) {
        o.fullscreen = started.fullscreen, o.monitor = started.monitor;
        if (!replaying && writable) o.controller_history = qilin::native_path(options.data) / "controller-paths";
    }
    // The settings' graphics device (the menu's choice, from the next start): nothing passed it on, so every start
    // took the best-scored device whatever was chosen. (A replay keeps the defaults: the best one.)
    qilin::host::Gpu::prefer(started.gpu);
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
    // A run with no window (a replay's checks, a test) plays no sound on the computer's speakers: SDL's dummy
    // output, at the same pace. SDL_AUDIO_DRIVER in the environment still chooses (a hint doesn't override it).
    if (o.headless) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
#if TOAD_SETTINGS_APPLY
    static auto audio_out = std::make_unique<qilin::host::AudioOut>(started.sound_device, started.sound_latency_ms);
#else
    static auto audio_out = std::make_unique<qilin::host::AudioOut>();
#endif
    audio::hle::set_output([](const int16_t* pcm, size_t frames, int channels, unsigned rate) {
        // The output takes stereo. With 5.1 chosen (the game then mixes FL FR FC LFE RL RR), folded to the speakers
        // as the console's own downmix does: read as stereo pairs, 5.1 played a third of each frame, garbled.
        static std::vector<int16_t> folded;
        if (channels == 6) {
            folded.resize(frames * 2);
            const auto clamp16 = [](float v) { return int16_t(std::lrint(std::clamp(v, -32768.0f, 32767.0f))); };
            for (size_t k = 0; k < frames; k++) {
                const int16_t* f = pcm + k * 6;
                const float centre = 0.707f * f[2] + 0.251f * f[3];
                folded[k * 2] = clamp16(float(f[0]) + centre + 0.707f * f[4]);
                folded[k * 2 + 1] = clamp16(float(f[1]) + centre + 0.707f * f[5]);
            }
            pcm = folded.data();
        } else if (channels == 1) {
            folded.resize(frames * 2);
            for (size_t k = 0; k < frames; k++) folded[k * 2] = folded[k * 2 + 1] = pcm[k];
            pcm = folded.data();
        }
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
    // The refresh the frame caps were last given, with the settings that went with it: the main loop gives pacing the
    // display's refresh again when it changes (the window dragged to another monitor, F11 to a full screen at another
    // rate, the menu's Display moving it), which only a change of settings did before.
    static std::mutex paced_lock;
    static float paced_hz = 0.0f;
    static bool paced_vsync = true, paced_vrr = false, paced = false;
    hooks.host = [&display](const settings::Settings& edited) {
        settings::Settings s = edited;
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
        {
            std::lock_guard lk(paced_lock);
            paced_hz = hz, paced_vsync = s.vsync, paced_vrr = s.variable_refresh, paced = true;
            pacing::set_display(pacing::Rate{uint32_t(std::lround(double(hz) * 1000.0)), 1000}, s.vsync, s.variable_refresh);
        }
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
    settings::set_largest_image(display.gpu().properties.limits.maxImageDimension2D);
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
    if (window_size(window_w, window_h)) {
        settings::set_window(window_w, window_h);
        log("host: the picture's area %ux%u (aspect %.4f)%s", window_w, window_h, double(window_w) / double(window_h),
            display.fullscreen() ? ", full screen" : "");
    }
    bool focused = display.focused();
    settings::apply_settings(started, settings::Apply::startup);  // before the game boots
    // (apply's focus starts as focused: a window that starts without it, the player clicking elsewhere during the
    // start, was never muted by mute_unfocused until it had gained and lost the focus once.)
    settings::set_focused(focused);
#endif
#if TOAD_SETTINGS_MENU
    std::unique_ptr<settings::Menu> menu;
    if (!o.headless && !replaying) {
        menu = std::make_unique<settings::Menu>(display, base, overrides, qilin::native_path(options.data),
                                                settings::Menu::Game{}, writable);
        // One banner (each notify replaces the last): every mistake said, not only the last one.
        std::string said;
        for (const std::string& e : errors) said += (said.empty() ? "" : "\n") + e;
        if (!said.empty()) menu->notify(said);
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
        // A key's name the keyboard doesn't know (key:Spacebar written by hand for key:Space) binds nothing: said,
        // once a look-up, instead of a button that silently never works from the keyboard.
        for (const auto& list : s.controls)
            for (const settings::Binding& b : list)
                if (b.kind == settings::Binding::kKey && display.key_code(b.key.c_str()) < 0)
                    log("settings: key:%s in captaintoad.ini's [controls] isn't the name of a key: it does nothing "
                        "(bind it again on the menu's Controls page)", b.key.c_str());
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
        if (const float hz = display.refresh_rate(); hz > 0.0f) {
            std::lock_guard lk(paced_lock);
            if (paced && hz != paced_hz) {
                paced_hz = hz;
                pacing::set_display(pacing::Rate{uint32_t(std::lround(double(hz) * 1000.0)), 1000}, paced_vsync, paced_vrr);
                log("host: the display's refresh is now %.2f Hz", double(hz));
            }
        }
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
#if TOAD_SETTINGS_MENU
    if (menu && menu->ok()) menu->save_if_open();
#endif
    // A save the game is committing is let finish first (it takes well under a second), not cut short and dropped.
    if (!fs_wait_idle(3000)) log("host: a file call of the game's was still going after 3 s: leaving without it");
    // The renderer let go of the GPU first: it saves the pipeline cache and waits for its work. Then out, with the
    // game's threads still running: no destructors.
    render::detach();
    stub_report();
    std::_Exit(0);
}

}  // namespace nx
