// Which of the settings rest on the engine's hooks: every key of captaintoad.ini by its name, with what it needs of the
// engine (nx::game::Option), or nothing. Where a hook isn't installed (another build of the game) the menu greys its
// settings out and says so. The settings' test goes through the file's keys and names one that isn't here.
#pragma once

#include <optional>
#include <string_view>

#include "nx/game/overrides.h"

namespace nx::settings {

struct Need {
    std::string_view key;
    nx::game::Option option = nx::game::Option::count;  // count: none, the program does it by itself
};
inline constexpr Need kNeeds[] = {
    // [display]
    {"fullscreen"}, {"monitor"}, {"pause_unfocused"}, {"pause_on_disconnect"}, {"pause_asleep"},
    {"window_width"}, {"window_height"}, {"window_x"}, {"window_y"}, {"window_maximized"},
    {"aspect", nx::game::Option::resolution}, {"internal_scale", nx::game::Option::resolution},
    {"adaptive_resolution", nx::game::Option::scene_size},
    {"field_of_view", nx::game::Option::view}, {"draw_distance", nx::game::Option::view},
    {"hud", nx::game::Option::hud}, {"shadow_resolution", nx::game::Option::shadows},
    {"frame_rate", nx::game::Option::frame_rate}, {"interpolate", nx::game::Option::interpolation},
    {"interpolate_models", nx::game::Option::models},
    {"scaling"}, {"smooth"}, {"look"}, {"scanlines"}, {"mask"}, {"brightness"}, {"contrast"}, {"gamma"}, {"saturation"},
    {"colour_aid"}, {"anti_aliasing"}, {"anisotropic_filtering"}, {"area_downscale"}, {"read_in_place"}, {"one_step"}, {"fsr"}, {"sharpness"},
    {"fsr3_mode", nx::game::Option::scene_capture}, {"fsr3_frame_generation", nx::game::Option::scene_capture},
    {"vsync"}, {"low_latency"}, {"late_start"}, {"match_refresh"}, {"variable_refresh"}, {"follow_display"}, {"prepare_all"}, {"game_first"}, {"gpu"},
    {"performance_overlay"}, {"overlay_simple"}, {"menu_scale"}, {"menu_contrast"},
    {"camera_shake", nx::game::Option::camera_shake},
    // [console]
    {"mode"}, {"vr_mode"}, {"short_course_card", nx::game::Option::course_card}, {"language"}, {"mods_off"}, {"mods_order"},
    // [controls]
    {"controller1"}, {"controller2"}, {"stick_threshold"}, {"trigger_threshold"}, {"stick_deadzone"}, {"circular_sticks"},
    {"stick_curve"}, {"swap_sticks"}, {"touch_controls"}, {"touch_size"}, {"touch_opacity"}, {"rumble_strength"},
    {"battery_warning"}, {"motion_controls"}, {"stick_motion"}, {"keyboard_player"}, {"stick_pointer"},
    {"pointer_toggle"}, {"pointer_touch"}, {"pointer_speed"}, {"pointer_size"}, {"kept_button"}, {"camera_button"}, {"mouse_gyro"}, {"gyro_sensitivity"},
    {"mouse_camera", nx::game::Option::camera}, {"mouse_camera_hold_middle", nx::game::Option::camera},
    {"mouse_sensitivity", nx::game::Option::camera}, {"camera_stick_sensitivity", nx::game::Option::camera},
    {"invert_camera_x", nx::game::Option::camera}, {"invert_camera_y", nx::game::Option::camera},
    {"fast_speed", nx::game::Option::frame_rate}, {"switch_held"},
    // (Two of the program's own controls.)
    {"fast_forward", nx::game::Option::frame_rate}, {"hide_hud", nx::game::Option::hide_hud},
    {"photo_mode", nx::game::Option::photo},  // (the menu's button)
    // [sound]
    {"volume"}, {"muted"}, {"music_volume", nx::game::Option::sound}, {"effects_volume", nx::game::Option::sound},
    {"mute_unfocused"}, {"mono"}, {"balance"}, {"night_mode"}, {"channels"}, {"sound_device"}, {"sound_latency"},
};
// What the setting `key` needs; nothing said (nullopt): a key that isn't in the table.
constexpr std::optional<nx::game::Option> need_of(std::string_view key) {
    for (const Need& n : kNeeds)
        if (n.key == key) return n.option;
    return std::nullopt;
}
// Does it do something in this build of the game?
inline bool setting_works(std::string_view key) {
    const auto need = need_of(key);
    return !need || *need == nx::game::Option::count || nx::game::option_works(*need);
}

}  // namespace nx::settings
