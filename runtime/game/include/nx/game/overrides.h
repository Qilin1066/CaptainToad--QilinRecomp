// The host functions that take over engine sites of the game (hooks.h), and what the runtime tells them.
//
// The runtime calls install_hooks() once main and sdk are loaded and linked (nx::load_modules), before the game's
// static constructors run; each Override site of the version's table then calls into here first. With the default
// Settings every override calls the game's own function once with its own arguments: the game runs as on the console.
#pragma once

#include <cstdint>

#include "nx/game/hooks.h"
#include "nx/game/pacing.h"
#include "nx/game/view.h"

namespace nx::game {

struct Settings {
    // Host frames a second the presenter aims for (30, 60, 120, 144, 240, or nx::pacing::kUnlockedFps). At any rate
    // but 60 the game's logic still steps at 60 Hz (nx::pacing::Stepper): above 60 the frames between steps only
    // draw, at 30 each frame runs two steps. nx::pacing paces the vsync event and the presents at this rate.
    int frame_rate = 60;
    bool interpolate = true;  // with frame_rate > 60: cameras drawn between the last two steps
    bool fast_forward = false;
    // Read once, when the game sets up its frame buffers (al::GameFrameworkNx::initAgl).
    float display_aspect = 0.0f;  // the window's width / height; 0: the game's 16:9
    float render_scale = 1.0f;    // the docked frame buffer's height / 1080
    float fov_scale = 1.0f;       // the 3D cameras' vertical field of view
    // Wider than 16:9: the HUD's sides at the screen's edges, or the whole HUD in the 16:9 middle. Any time.
    HudPlace hud = HudPlace::edges;
    int shadow_scale = 1;         // the shadow maps' size, times the game's own (1, 2 or 4). Any time.
    bool mouse_camera = false;    // mouse motion turns the camera, as the right stick
    float mouse_counts_full = 40.0f;  // counts in one logic step that make a full stick deflection
};
void set_settings(const Settings& s);  // any thread, any time
Settings settings();

struct InstallReport {
    const GameVersion* version = nullptr;  // nullptr: not a build with a table; nothing installed
    int installed = 0;                     // overrides in place
    int missing = 0;                       // symbol not found
    int moved = 0;                         // symbol somewhere other than the table says: left alone
};
// Monotonic nanoseconds; steady_clock unless a test gives its own.
using Clock = uint64_t (*)();
InstallReport install_hooks(Clock clock = nullptr);

// Mouse motion in counts (the platform layer's relative motion), taken by the next logic step.
void add_mouse_motion(float dx, float dy);
// What the last frame was given (for an overlay or a log).
StepPlan last_step();

}  // namespace nx::game
