// The settings put to work: the engine hooks (nx::game::set_settings), the input library (nx::hid::set_config), the
// audio renderer's output channels (nx::audio::api::set_output_channels), and through hooks the program sets once,
// what lives in the program itself (the sound's volume, the console's mode as nn::oe and apm answer it, the
// window's picture and full screen).
//
// The program calls apply_settings(effective settings, Apply::startup) once at start, before the game's boot (the
// engine reads the frame buffer's size and shape when the game sets up its graphics, the game asks for the mode and
// the channel count as it starts), and apply_settings(..., Apply::change) whenever the menu changes them. A change
// leaves the console's mode, its language and the channel count as the game started with (restart_needed says so).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "nx/settings/settings.hpp"

namespace nx::settings {

struct Hooks {
    std::function<void(bool handheld)> operation_mode;         // the core's nn::oe::GetOperationMode, apm's answer
    std::function<void(unsigned percent, bool muted)> volume;  // qilin::host::AudioOut::set_volume
    std::function<void(const Settings&)> host;                 // the window: picture_of, fullscreen, controllers, ...
    std::function<void(const std::string& code)> language;     // nx::set_language ("auto": the computer's)
};
// Once, before apply_settings (main thread). Hooks left empty are skipped.
void set_hooks(Hooks hooks);

enum class Apply { startup, change };
// Any thread. The window's shape and height (for aspect auto and internal resolution auto) as set_window last
// said; unknown before it.
void apply_settings(const Settings& s, Apply when = Apply::change);
// The window's size in pixels changed (main thread, on its events). With aspect or internal resolution on auto the
// engine is told again (it takes them at its next frame buffer set-up).
void set_window(unsigned width, unsigned height);
// The window gained or lost the focus: the volume again, muted while it's away with mute_unfocused.
void set_focused(bool focused);
// The settings last applied.
Settings applied();

// What differs between what the game started with and `edited` that only the next start takes, by the menu's
// words ("Console mode", ...).
std::vector<std::string> restart_needed(const Settings& started, const Settings& edited);

}  // namespace nx::settings
