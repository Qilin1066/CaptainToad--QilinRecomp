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
#include "nx/scene_capture.hpp"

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
    // The picture's lines on the display (its area: picture_height x display_aspect), 0 when unknown (no window).
    // Known, the frame buffers are the picture's size times render_scale (1: the display's own resolution), the
    // display buffers as large, and the handheld frame buffer the docked one's size; unknown, render_scale is in
    // units of the game's 1080 lines and the game's own shapes are kept.
    uint32_t picture_height = 0;
    float render_scale = 1.0f;    // the docked frame buffer's height / picture_height (or / 1080)
    bool whole_factor = false;    // integer scaling: render_scale rounded to a whole number
    uint32_t largest_image = 0;   // the graphics card's largest image side (0: not known): the frame buffer's bound
    unsigned draw_distance = 1;  // the 3D cameras' far clipping distance
    float fov_scale = 1.0f;       // the 3D cameras' vertical field of view
    // Wider than 16:9: the HUD's sides at the screen's edges, or the whole HUD in the 16:9 middle. Any time.
    HudPlace hud = HudPlace::edges;
    int shadow_scale = 1;         // the shadow maps' size, times the game's own (1, 2 or 4). Any time.
    bool mouse_camera = false;    // mouse motion turns the camera, as the right stick
    float mouse_counts_full = 40.0f;  // counts in one logic step that make a full stick deflection
    float camera_stick_gain = 1.0f;
    bool invert_camera_x = false, invert_camera_y = false;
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
void set_scene_capture(SceneCaptureFn capture);  // set on the game thread before boot

// Mouse motion in counts (the platform layer's relative motion), taken by the next logic step.
void add_mouse_motion(float dx, float dy);
void clear_mouse_motion();

// Park the game at its next frame boundary until the host releases it.
void pause_frames(bool pause);
bool frames_parked();

// The game's own pointer when docked (DrcAssistDirector's gyro cursor; kp::isGyroCursorAlwaysOn, a flag the game
// sets to 1 and never changes, has it on screen all the time): shown while the player points (the platform layer
// calls this when the mouse moves or a mouse button is held, and while the stick pointer is on) and for
// kPointerLingerNs after, hidden otherwise. The game still shows it while ZR (aiming) or a touch is held.
inline constexpr uint64_t kPointerLingerNs = 2'000'000'000;
void note_pointer_activity();
// Whether the pointer is to be shown at `now` (ns), the last activity at `last` (0: never).
inline bool pointer_shown(uint64_t now, uint64_t last) { return last != 0 && now - last < kPointerLingerNs; }
// The byte a function at `pc` reads when it begins `adrp xN, page; ldrb w0, [xN, #off]` (`first`, `second`: its
// first two instructions), or 0 for other code.
inline uint64_t gyro_cursor_flag_at(uint64_t pc, uint32_t first, uint32_t second) {
    if ((first & 0x9F000000u) != 0x90000000u || (second & 0xFFC00000u) != 0x39400000u) return 0;
    if (((second >> 5) & 31u) != (first & 31u) || (second & 31u) != 0) return 0;
    const uint64_t imm = (uint64_t((first >> 5) & 0x7FFFFu) << 2) | ((first >> 29) & 3u);
    const int64_t pages = int64_t(imm << 43) >> 43;  // 21 bits, signed
    return (pc & ~uint64_t(0xFFF)) + uint64_t(pages * 4096) + ((second >> 10) & 0xFFFu);
}
// What the last frame was given (for an overlay or a log).
StepPlan last_step();

}  // namespace nx::game
