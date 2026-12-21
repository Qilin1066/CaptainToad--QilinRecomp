// The settings put to work (apply.hpp).
#include "nx/settings/apply.hpp"

#include <algorithm>
#include <mutex>

#include "nx/audio/client.h"
#include "nx/game/overrides.h"
#include "nx/hid/hid.hpp"

namespace nx::settings {

static_assert(kRecentreBit == nx::hid::kPadRecentre, "the recentre control's bit is runtime/hid's");

namespace {

// (Recursive: a hook may ask for applied().)
std::recursive_mutex g_lock;
Hooks g_hooks;
Settings g_applied = default_settings();
bool g_started = false;           // apply_settings(startup) has run
float g_window_aspect = 0.0f, g_window_height = 0.0f;  // 0: not known yet
unsigned g_window_w = 0, g_window_h = 0;
unsigned g_largest_image = 0;  // 0: not known
bool g_focused = true;

// The engine's settings: what it has now (fast forward is the program's, not the file's) with ours over it.
nx::game::Settings game_settings_of(const Settings& s, nx::game::Settings g) {
    g.frame_rate = frame_rate_of(s);
    g.interpolate = s.interpolate;
    g.display_aspect = display_aspect_of(s, g_window_aspect);
    // With a window, the frame buffer from the picture's area on it (picture_area_of): 100% is the display's own
    // resolution, and integer scaling takes whole factors. Without one (headless), the game's 1080 lines.
    if (const PictureArea a = picture_area_of(s, g_window_w, g_window_h); a.height) {
        g.picture_height = a.height;
        g.render_scale = internal_factor_of(s);
        g.whole_factor = s.scaling == qilin::host::Scaling::integer;
    } else {
        g.picture_height = 0;
        g.render_scale = internal_scale_of(s, g_window_height);
        g.whole_factor = false;
    }
    g.largest_image = g_largest_image;
    g.fov_scale = float(s.field_of_view) / 100.0f;
    g.draw_distance = s.draw_distance;
    g.hud = s.hud == Hud::centre ? nx::game::HudPlace::centre : nx::game::HudPlace::edges;
    g.shadow_scale = int(std::max(s.shadow_resolution, 100u) / 100u);
    g.mouse_camera = s.mouse_camera;
    g.mouse_counts_full = mouse_counts_of(s);
    g.camera_stick_gain = float(s.camera_stick_sensitivity) / 100.0f;
    g.invert_camera_x = s.invert_camera_x;
    g.invert_camera_y = s.invert_camera_y;
    return g;
}

nx::hid::Config hid_config_of(const Settings& s, bool handheld) {
    nx::hid::Config c;
    c.handheld = handheld;
    // The remapping (controls.hpp) gives the game's pad in the by-position layout whatever the bindings are.
    c.by_position = true;
    c.stick_pointer = s.stick_pointer;
    c.pointer_toggle = hid_bit(s.pointer_toggle);
    c.pointer_touch = hid_bit(s.pointer_touch);
    c.stick_pointer_speed = float(s.pointer_speed) / 100.0f;
    c.mouse_gyro = s.mouse_gyro;
    c.mouse_gyro_turns = float(s.gyro_sensitivity) / 100.0f;
    c.rumble = s.rumble_strength > 0;
    c.motion = s.motion_controls;
    c.stick_motion = s.stick_motion;
    c.keyboard_player = s.keyboard_player;
    return c;
}

void send_volume_locked() {
    if (g_hooks.volume) g_hooks.volume(g_applied.volume, g_applied.mute_unfocused && !g_focused);
}

}  // namespace

void set_hooks(Hooks hooks) {
    std::lock_guard lock(g_lock);
    g_hooks = std::move(hooks);
}

void apply_settings(const Settings& s, Apply when) {
    std::lock_guard lock(g_lock);
    const bool startup = when == Apply::startup || !g_started;
    // The channel count and the language are the game's from its start: a change waits for the next one. The
    // console's mode changes as the game runs (the game is told, as when a Switch is docked or undocked).
    Settings now = s;
    if (!startup) {
        now.channels = g_applied.channels;
        now.language = g_applied.language;
    }
    if (!startup && now == g_applied) return;
    const bool mode_changed = now.mode != g_applied.mode;
    const bool output_changed = now.sound_device != g_applied.sound_device || now.sound_latency_ms != g_applied.sound_latency_ms;
    const bool volume_changed = now.volume != g_applied.volume ||
                                (!g_focused && now.mute_unfocused != g_applied.mute_unfocused);
    g_applied = now;
    g_started = true;
    const bool handheld = now.mode == Mode::handheld;
    nx::game::set_settings(game_settings_of(now, nx::game::settings()));
    nx::hid::set_config(hid_config_of(now, handheld));
    if (startup) {
        nx::audio::api::set_output_channels(output_channels_of(now));
        if (g_hooks.language) g_hooks.language(now.language);
    }
    if ((startup || mode_changed) && g_hooks.operation_mode) g_hooks.operation_mode(handheld);
    if (!startup && output_changed && g_hooks.sound_output) g_hooks.sound_output(now.sound_device, now.sound_latency_ms);
    if (startup || volume_changed || output_changed) send_volume_locked();
    if (g_hooks.host) g_hooks.host(now);
}

void set_window(unsigned width, unsigned height) {
    std::lock_guard lock(g_lock);
    if (!width || !height || (width == g_window_w && height == g_window_h)) return;
    g_window_aspect = float(width) / float(height);
    g_window_height = float(height);
    g_window_w = width, g_window_h = height;
    // (Any aspect: a preset close to the window's shape takes the window's exact one, settings.cpp.)
    if (g_started) nx::game::set_settings(game_settings_of(g_applied, nx::game::settings()));
}

void set_largest_image(unsigned pixels) {
    std::lock_guard lock(g_lock);
    if (pixels == g_largest_image) return;
    g_largest_image = pixels;
    if (g_started) nx::game::set_settings(game_settings_of(g_applied, nx::game::settings()));
}

void set_focused(bool focused) {
    std::lock_guard lock(g_lock);
    if (focused == g_focused) return;
    g_focused = focused;
    if (g_applied.mute_unfocused) send_volume_locked();
}

Settings applied() {
    std::lock_guard lock(g_lock);
    return g_applied;
}

std::vector<std::string> restart_needed(const Settings& started, const Settings& edited) {
    std::vector<std::string> r;
    // The console's mode, the HUD and the sound device and latency change as the game runs. These stay:
    // - the language: the game loads its text and voices once, at its start;
    // - the aspect ratio and the internal resolution: the game makes its frame buffers and the effect textures'
    //   pool once (al::GameFrameworkNx::initAgl). A mode change switches between its two ready-made buffers; it
    //   never makes them again;
    // - the graphics device: the window's Vulkan device is made once;
    // - the speakers: the game asks for the channel count once and mixes for it.
    if (started.language != edited.language) r.push_back("Language");
    if (started.aspect != edited.aspect) r.push_back("Aspect ratio");
    if (started.internal_scale != edited.internal_scale) r.push_back("Internal resolution");
    if (started.fsr3_mode != edited.fsr3_mode || started.fsr3_frame_generation != edited.fsr3_frame_generation)
        r.push_back("FSR 3");
    // (Integer scaling sizes the frame buffers by whole factors of the picture: a change to or from it is theirs.)
    if ((started.scaling == qilin::host::Scaling::integer) != (edited.scaling == qilin::host::Scaling::integer))
        r.push_back("Scaling (the internal resolution's whole factor)");
    if (started.gpu != edited.gpu) r.push_back("Graphics device");
    if (started.channels != edited.channels) r.push_back("Speakers");
    return r;
}

}  // namespace nx::settings
