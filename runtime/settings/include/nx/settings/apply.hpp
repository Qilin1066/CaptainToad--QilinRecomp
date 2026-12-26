// The settings put to work: the engine hooks (nx::game::set_settings), the input library (nx::hid::set_config), the
// audio renderer's output channels (nx::audio::api::set_output_channels), and through hooks the program sets once,
// what lives in the program itself (the sound's volume, the console's mode as nn::oe and apm answer it, the
// window's picture and full screen).
//
// The program calls apply_settings(effective settings, Apply::startup) once at start, before the game's boot (the
// engine reads the frame buffer's size and shape when the game sets up its graphics, the game asks for the mode and
// the channel count as it starts), and apply_settings(..., Apply::change) whenever the menu changes them. A change
// leaves the console's language and the channel count as the game started with (restart_needed says so); a change
// of the console's mode docks or undocks it (the operation_mode hook, the game told as a Switch tells it).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "nx/settings/settings.hpp"

namespace nx::settings {

struct Hooks {
    std::function<void(bool allowed)> vr_mode;                // whether the game may enter its VR mode
    std::function<void(bool handheld)> operation_mode;         // the core's nn::oe and apm modes (and messages)
    std::function<void(unsigned percent, bool muted)> volume;  // qilin::host::AudioOut::set_volume
    std::function<void(bool mono, int balance, bool night)> sound_shape;  // qilin::host::AudioOut::set_shape
    std::function<void(const Settings&)> host;                 // the window: picture_of, fullscreen, controllers, ...
    std::function<void(const std::string& code)> language;     // nx::set_language ("auto": the computer's)
    // The sound's device (empty: the system's default) and latency changed (not at the start: the program opens
    // its output with the settings it starts with).
    std::function<void(const std::string& device, unsigned latency_ms)> sound_output;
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
// The graphics card's largest image side (maxImageDimension2D), before apply_settings(startup): the internal
// resolution is kept to frame buffers it can make.
void set_largest_image(unsigned pixels);
// The window gained or lost the focus: the volume again, muted while it's away with mute_unfocused.
void set_focused(bool focused);
// The device is hot, or saves its battery (host/heat.hpp): no more pictures than the game's own 60 a second until that is over.
void set_hot(bool hot);
// The settings last applied.
Settings applied();
// Of them what each reading of the controllers needs, without a copy of the rest.
struct StickReading {
    bool circular = false;
    float press = 0.5f;
};
StickReading applied_sticks();
// And what each pass of the main loop asks (any thread, no lock).
bool applied_switch_held();
bool applied_adaptive_resolution();

// What differs between what the game started with and `edited` that only the next start takes, by the menu's
// words ("Console mode", ...).
std::vector<std::string> restart_needed(const Settings& started, const Settings& edited);

}  // namespace nx::settings
