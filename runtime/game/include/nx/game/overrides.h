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

namespace nx {
struct LoadedModule;
}

namespace nx::game {

struct Settings {
    // Host frames a second the presenter aims for (30, 60, 120, 144, 240, or nx::pacing::kUnlockedFps). At any rate
    // but 60 the game's logic still steps at 60 Hz (nx::pacing::Stepper): above 60 the frames between steps only
    // draw, at 30 each frame runs two steps. nx::pacing paces the vsync event and the presents at this rate.
    int frame_rate = 60;
    bool interpolate = true;  // with frame_rate > 60: cameras drawn between the last two steps
    bool interpolate_models = false;  // with interpolate: the models' bones too, not only the cameras
    bool fast_forward = false;
    int fast_speed = 4;       // 2 to 4 times the game's own speed
    bool late_start = false;  // each frame begun as late as it can be (nx::pacing::LateStart). Any time.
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
    // The card with a course's name, before a course: the game shows it for 150 frames (210 before hide-and-seek) and
    // longer only when loading does. On: for kShortCardFrames, or as long as loading lasts. Any time.
    bool short_course_card = false;
    bool camera_shake = true;  // off: the picture doesn't shake with a blow or a fall. Any time.
    float music_gain = 1.0f, effects_gain = 1.0f;  // 0 to 1, on the game's own levels. Any time.
};
void set_settings(const Settings& s);  // any thread, any time
// The effect textures' pool as made (its heap and bytes; 0, 0: the game's own), without the game's heaps: for the test.
void set_texture_pool(uint64_t heap, uint64_t bytes);
void set_scene_share(float share);     // the 3D scene drawn smaller by this (view.h: SceneShare), 1: as it is
void set_fast_forward(bool on);        // that one alone (a key held)
// The HUD and every other layout of the screen's shape not drawn while on (a key held, for a picture without them).
void hide_hud(bool on);  // any thread
Settings settings();

struct InstallReport {
    const GameVersion* version = nullptr;  // nullptr: not a build with a table; nothing installed
    int installed = 0;                     // overrides in place
    int missing = 0;                       // symbol not found
    int moved = 0;                         // symbol somewhere other than the table says: left alone
};
inline constexpr int32_t kShortCardFrames = 30, kCourseCardFrames = 210;
// Monotonic nanoseconds; steady_clock unless a test gives its own.
using Clock = uint64_t (*)();
InstallReport install_hooks(Clock clock = nullptr);
// Part of it: Settings::short_course_card's place in main 1.3.0. False: main isn't as expected there, nothing is changed.
bool install_course_card(const LoadedModule& main);
// What a player can choose that rests on the game's own functions being taken over. In another build of the game, or where
// one of its functions isn't where the table says, that choice does nothing: the menu says so (nx/settings/needs.hpp: which
// setting needs which of these).
enum class Option : uint8_t { frame_rate, interpolation, models, hud, view, shadows, camera, resolution, scene_size, scene_capture, hide_hud, sound,
                              course_card, camera_shake, photo,
                              count };
bool option_works(Option o);  // any thread; before install_hooks: true
void set_scene_capture(SceneCaptureFn capture);  // set on the game thread before boot
// From now on this thread's viewports and scissors are made `scale` as large and moved `side` pixels to the right (1, 0:
// as they are).
using ViewportFitFn = void (*)(float scale, float side);
void set_viewport_fit(ViewportFitFn fit);  // set before boot

// Mouse motion in counts (the platform layer's relative motion), taken by the next logic step.
void add_mouse_motion(float dx, float dy);
void clear_mouse_motion();

// Park the game at its next frame boundary until the host releases it.
void pause_frames(bool pause);
bool frames_parked();

// Photo mode: the game stands still, drawn on without its layouts, and the player moves the scene's camera. The frames go
// the way of those between two steps (a frame that only draws). It ends by itself where there is no scene to look at, and
// in the goggles, whose picture turns with the head. What the game had left out as outside its own picture stays out.
void set_photo(bool on);  // any thread; on: from the game's own camera
bool photo();
void photo_input(const PhotoInput& in);  // held until the next call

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
