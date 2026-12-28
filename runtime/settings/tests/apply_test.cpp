// apply_settings (src/apply.cpp, compiled into this test) against stand-ins for what it drives: the engine's
// nx::game::set_settings and settings, the input library's nx::hid::set_config, and the audio renderer's
// nx::audio::api::set_output_channels, defined here; the program's hooks are the test's own.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "nx/audio/client.h"
#include "nx/game/overrides.h"
#include "nx/hid/hid.hpp"
#include "nx/settings/apply.hpp"
#include "qilin/host/heat.hpp"

// ---- the stand-ins -----------------------------------------------------------------------------------------------

namespace {
nx::game::Settings g_game;
int g_game_sets = 0;
nx::hid::Config g_hid;
int g_hid_sets = 0;
int g_channels = 0, g_channel_sets = 0;
}  // namespace

namespace nx::game {
void set_settings(const Settings& s) {
    g_game = s;
    ++g_game_sets;
}
Settings settings() { return g_game; }
}  // namespace nx::game
namespace nx::hid {
void set_config(const Config& c) {
    g_hid = c;
    ++g_hid_sets;
}
}  // namespace nx::hid
namespace nx::audio::api {
void set_output_channels(int channels) {
    g_channels = channels;
    ++g_channel_sets;
}
}  // namespace nx::audio::api

// ---- the test ----------------------------------------------------------------------------------------------------

using namespace nx::settings;
namespace host = qilin::host;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
static bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

int main() {
    int modes = 0;
    bool handheld = false;
    std::vector<std::pair<unsigned, bool>> volumes;
    int host_calls = 0;
    std::vector<std::string> languages;
    Settings host_seen;
    Hooks hooks;
    hooks.operation_mode = [&](bool h) { handheld = h, ++modes; };
    hooks.volume = [&](unsigned percent, bool muted) { volumes.push_back({percent, muted}); };
    hooks.language = [&](const std::string& code) { languages.push_back(code); };
    std::vector<std::pair<std::string, unsigned>> outputs;
    std::vector<std::string> shapes;
    hooks.sound_shape = [&](bool mono, int balance, bool night) {
        shapes.push_back(std::to_string(mono) + std::to_string(balance) + std::to_string(night));
    };
    hooks.sound_output = [&](const std::string& device, unsigned ms) { outputs.push_back({device, ms}); };
    hooks.host = [&](const Settings& s) {
        host_seen = s, ++host_calls;
        check(applied() == s, "a hook may ask for applied() (no deadlock), and sees the new settings");
    };
    set_hooks(hooks);

    // The engine keeps its own fast forward across applies.
    g_game.fast_forward = true;

    // ---- start: everything goes out
    Settings s = default_settings();
    s.frame_rate = FrameCap::fps144;
    s.interpolate = false, s.interpolate_models = true;
    s.aspect = Aspect::r21_9;
    s.internal_scale = 200;
    s.field_of_view = 120;
    s.hud = Hud::centre, s.shadow_resolution = 200;
    s.mouse_camera = true, s.mouse_sensitivity = 200;
    s.camera_stick_sensitivity = 125, s.invert_camera_y = true;
    s.mode = Mode::docked;
    s.stick_pointer = false, s.pointer_toggle = kCtlMinus, s.pointer_touch = kCtlZR, s.pointer_speed = 150;
    s.kept_button = kCtlY, s.camera_shake = false;
    s.mouse_gyro = false, s.gyro_sensitivity = 40;
    s.rumble_strength = 0;
    s.channels = Channels::surround;
    s.volume = 70;
    s.stick_threshold = 30;
    s.language = "de";
    s.gpu = "Integrated graphics";
    apply_settings(s, Apply::startup);
    check(languages.size() == 1 && languages[0] == "de", "the language goes out at the start");

    check(g_game_sets == 1, "the engine is told once");
    check(g_game.frame_rate == 144 && !g_game.interpolate && g_game.interpolate_models, "frame rate and interpolation");
    check(near(g_game.display_aspect, 21.0 / 9.0), "aspect 21:9");
    check(near(g_game.render_scale, 2.0), "internal resolution 200%");
    check(near(g_game.fov_scale, 1.2), "field of view 120%");
    check(!g_game.camera_shake, "no shakes");
    check(g_game.hud == nx::game::HudPlace::centre && g_game.shadow_scale == 2, "HUD centred, shadows twice");
    check(g_game.mouse_camera && near(g_game.mouse_counts_full, 20.0), "mouse camera at 200%");
    check(near(g_game.camera_stick_gain, 1.25) && !g_game.invert_camera_x && g_game.invert_camera_y,
          "camera sensitivity and inversion reach the engine independently");
    check(g_game.fast_forward, "fast forward left as the engine had it");

    check(g_hid_sets == 1, "the input library is told once");
    check(!g_hid.handheld, "docked: not handheld");
    check(g_hid.by_position, "the remapped pad is read by position");
    check(!g_hid.stick_pointer && g_hid.pointer_toggle == host::kPadBack && g_hid.pointer_touch == host::kPadRT,
          "the stick pointer's buttons as runtime/hid reads them");
    check(near(g_hid.stick_pointer_speed, 1.5), "pointer speed");
    check(g_hid.kept_button == host::kPadX && g_hid.camera_button == 0, "the button that stays pressed, and none for the camera");
    check(near(g_hid.stick_press, 0.3), "how far a stick is pressed");
    check(!g_hid.mouse_gyro && near(g_hid.mouse_gyro_turns, 0.4), "mouse gyro");
    check(!g_hid.rumble, "rumble off at 0%");

    check(g_channel_sets == 1 && g_channels == 6, "5.1: six channels");
    check(modes == 1 && !handheld, "the core is told: docked");
    check(volumes.size() == 1 && volumes.back() == std::make_pair(70u, false), "the volume");
    check(host_calls == 1 && host_seen == s, "the window's hook");

    check(outputs.empty(), "the sound output isn't reopened at the start (the program opens it)");
    set_focused(false);
    set_focused(true);
    check(volumes.size() == 1, "without mute-on-focus-loss, focus events leave the volume alone");
    Settings startup_only = s;
    startup_only.channels = Channels::stereo;
    startup_only.language = "ja";
    apply_settings(startup_only, Apply::change);
    check(g_game_sets == 1 && g_hid_sets == 1 && host_calls == 1 && volumes.size() == 1,
          "a change limited to restart-only settings has no live side effects");
    Settings next_gpu = s;
    next_gpu.gpu = "Discrete graphics";
    apply_settings(next_gpu, Apply::change);
    check(g_game_sets == 1 && g_hid_sets == 1 && host_calls == 1 && applied().gpu == s.gpu &&
              restart_needed(s, next_gpu) == std::vector<std::string>{"Graphics device"},
          "a graphics device change waits for the next start without disturbing the live settings");

    // ---- a change: live settings go out (the mode too: the console undocked), the channels wait
    Settings c = s;
    c.frame_rate = FrameCap::unlocked;
    c.mode = Mode::handheld;
    c.channels = Channels::stereo;
    c.volume = 20;
    c.mute_unfocused = true;
    c.language = "ja";
    c.gpu = next_gpu.gpu;
    c.hud = Hud::edges;
    c.sound_device = "Headphones";
    c.sound_latency_ms = 60;
    apply_settings(c, Apply::change);
    check(g_game.hud == nx::game::HudPlace::edges, "a change of HUD goes out");
    check(outputs.size() == 1 && outputs[0].first == "Headphones" && outputs[0].second == 60u,
          "a change of sound device and latency goes out");
    check(languages.size() == 1 && applied().language == "de", "a change of language waits for the next start");
    check(applied().gpu == s.gpu && host_seen.gpu == s.gpu, "live changes leave the startup graphics device in effect");
    check(g_game.frame_rate == kUnlockedFps, "a change of frame rate goes out");
    check(g_hid.handheld, "a change of mode goes out to the input library");
    check(modes == 2 && handheld, "the core is told of a mode change (it tells the game)");
    check(g_channel_sets == 1 && g_channels == 6, "a change of channels waits for the next start");
    check(applied().mode == Mode::handheld && applied().channels == Channels::surround, "applied() says what is in effect");
    check(volumes.back() == std::make_pair(20u, false), "the new volume, focused");
    const std::vector<std::string> later = restart_needed(s, c);
    check(later == std::vector<std::string>{"Language", "Graphics device", "Speakers"}, "the menu is told what waits");
    Settings v = s;
    v.aspect = Aspect::r32_9, v.internal_scale = 300, v.gpu = "Other";
    const std::vector<std::string> later2 = restart_needed(s, v);
    check(later2.size() == 3 && later2[0] == "Aspect ratio" && later2[1] == "Internal resolution" &&
              later2[2] == "Graphics device",
          "the frame buffers' shape and size and the device wait");
    check(restart_needed(s, s).empty(), "nothing waits when nothing changed");
    v = s, v.shadow_resolution = 400;
    check(restart_needed(s, v) == std::vector<std::string>{"Shadow resolution"} && restart_needed(v, s).empty(),
          "larger shadows wait for a pool made for them, smaller ones don't");

    // ---- mono, balance and night mode: at the start, on a change, and to a new output
    check(shapes.size() == 2 && shapes.back() == "000", "the shape is sent at the start and to the new sound device");
    c.mono = true, c.balance = -20;
    apply_settings(c, Apply::change);
    check(shapes.size() == 3 && shapes.back() == "1-200", "a change of shape goes out");
    c.volume = 21;
    apply_settings(c, Apply::change);
    check(shapes.size() == 3, "and only then");
    c.volume = 20;
    apply_settings(c, Apply::change);

    c.muted = true;
    apply_settings(c);
    check(volumes.back() == std::make_pair(20u, true), "the sound off, the volume kept");
    c.muted = false;
    apply_settings(c);
    check(volumes.back() == std::make_pair(20u, false), "and on again");
    // ---- the focus: muted while away, with mute_unfocused
    set_focused(false);
    check(volumes.back() == std::make_pair(20u, true), "muted while unfocused");
    const size_t before = volumes.size();
    set_focused(false);
    check(volumes.size() == before, "the same focus again: nothing sent");
    set_focused(true);
    check(volumes.back() == std::make_pair(20u, false), "back with the focus");

    // ---- a hot device: the game's own 60, and the player's rate again after
    set_hot(true);
    check(g_game.frame_rate == 60, "hot: no pictures between the game's");
    set_hot(false);
    check(g_game.frame_rate == kUnlockedFps, "cooled: the player's rate again");
    static_assert(!qilin::host::hot_after(false, 2) && qilin::host::hot_after(false, 3) && qilin::host::hot_after(true, 2) &&
                  !qilin::host::hot_after(true, 1));

    // ---- the window: auto aspect and auto resolution follow it
    Settings w = c;
    w.mode = Mode::docked;  // (auto resolution from the docked 1080)
    w.aspect = Aspect::window;
    w.internal_scale = 0;
    apply_settings(w, Apply::change);
    check(g_game.display_aspect == 0.0f && near(g_game.render_scale, 1.0), "auto before the window is known");
    const int sets = g_game_sets;
    set_window(3440, 1440);
    check(g_game_sets == sets + 1, "a window change tells the engine again");
    check(near(g_game.display_aspect, 3440.0 / 1440.0), "the window's shape");
    // Known, the frame buffer is the picture's size times the factor: auto is the display's own (x1 of 1440 lines).
    check(g_game.picture_height == 1440 && near(g_game.render_scale, 1.0), "the picture's lines, auto: x1");
    check(g_game.whole_factor == (w.scaling == qilin::host::Scaling::integer), "whole factors for integer scaling");
    set_window(3440, 1440);
    check(g_game_sets == sets + 1, "duplicate window dimensions don't repeat the resize");
    set_window(0, 0);
    check(g_game_sets == sets + 1 && g_game.picture_height == 1440, "a minimised window changes nothing");
    w.aspect = Aspect::r16_9;
    w.internal_scale = 100;
    apply_settings(w, Apply::change);
    set_window(1920, 1080);
    check(g_game.display_aspect == 0.0f && near(g_game.render_scale, 1.0) && g_game.picture_height == 1080,
          "16:9 at 100% on 1920x1080: the display's own");
    w.internal_scale = 300;
    apply_settings(w, Apply::change);
    set_window(2560, 1440);
    check(g_game.picture_height == 1440 && near(g_game.render_scale, 3.0), "300% of a 2560x1440 picture: x3");
    check(g_game.largest_image == 0, "the graphics card's largest image: not known yet");
    const int before_largest = g_game_sets;
    set_largest_image(8192);
    check(g_game_sets == before_largest + 1 && g_game.largest_image == 8192, "the card's largest image reaches the engine");
    set_largest_image(8192);
    check(g_game_sets == before_largest + 1, "the same graphics limit doesn't reapply the settings");
    apply_settings(w, Apply::change);
    check(g_game.largest_image == 8192, "and stays with later settings");
    w.internal_scale = 100;
    apply_settings(w, Apply::change);
    // A wide preset takes the window's exact shape when it is within 3% of it (a 3440x1440 display at 21:9).
    w.aspect = Aspect::r21_9;
    apply_settings(w, Apply::change);
    set_window(3440, 1440);
    check(near(g_game.display_aspect, 3440.0 / 1440.0), "21:9 on a 3440x1440 window: the window's own shape");
    set_window(2560, 1080);
    check(near(g_game.display_aspect, 2560.0 / 1080.0), "21:9 on a 2560x1080 window: the window's own shape");
    set_window(1920, 1080);
    check(near(g_game.display_aspect, 21.0 / 9.0), "21:9 on a 16:9 window: the preset");
    const Settings fit = w;
    w.scaling = host::Scaling::stretch;
    apply_settings(w, Apply::change);
    check(near(g_game.display_aspect, 21.0 / 9.0) && g_game.picture_height == 1080 && !g_game.whole_factor,
          "stretch uses the full window height without changing the selected camera aspect");
    check(restart_needed(fit, w) == std::vector<std::string>{"Internal resolution"},
          "switching to stretch can change the internal resolution on the next start");
    set_window(2560, 1080);
    check(restart_needed(fit, w).empty(), "switching to stretch at matching aspect keeps the same internal resolution");
    w.scaling = host::Scaling::fit;
    w.aspect = Aspect::r32_9;
    apply_settings(w, Apply::change);
    set_window(5120, 1440);
    check(near(g_game.display_aspect, 32.0 / 9.0), "32:9 on a 5120x1440 window");

    // ---- a startup apply again (the game restarted): everything goes out
    apply_settings(c, Apply::startup);
    check(modes == 4 && handheld && g_hid.handheld, "at a start the mode goes out");
    check(g_channels == 2, "at a start the channels go out");
    check(languages.size() == 2 && languages[1] == "ja", "at a start the language goes out");
    check(applied().gpu == next_gpu.gpu && host_seen.gpu == next_gpu.gpu, "at a start the graphics device preference goes out");

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_settings_apply_test: all passed\n");
    return 0;
}
