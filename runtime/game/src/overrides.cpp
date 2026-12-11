// The host functions for the Override sites of hooks.h (docs/engine-map.md has what each site is and why).
//
// Each takes the guest's CPU as the lifted function would, does its part and calls the game's own function, whose
// lifted code it found in main's dispatch table when it took its place. Everything here runs on the game's main
// thread (the frame loop), apart from set_settings and add_mouse_motion.
#include "nx/game/overrides.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>

#include <nx/cpu.h>
#include <nx/module.h>
#include <nx/runtime.h>

#include "nx/game/start_stage.h"
#include "nx/game/view.h"
#include "nx/pacing/pacing.hpp"

namespace nx::game {

namespace {

// ---- settings and state --------------------------------------------------------------------------------------

std::mutex g_settings_lock;
Settings g_settings;

Clock g_clock = nullptr;
uint64_t steady_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}
uint64_t now_ns() { return g_clock ? g_clock() : steady_ns(); }

enum Hook : int {
    kProcFrame,
    kGameSystemMovement,
    kControllerMgrCalc,
    kCameraDirectorUpdate,
    kKitPreDrawGraphics,
    kInitAgl,
    kPerspectiveSet,
    kGetRightStick,
    kHookCount,
};
std::array<Fn, kHookCount> g_orig{};

Settings g_frame_settings;  // the settings of the frame being made (procFrame_ takes them)
pacing::Stepper g_step;
StepPlan g_plan;
std::atomic<int> g_last_ticks{1};
std::atomic<float> g_last_alpha{1.0f};
bool g_stepping = false;  // the fixed step is in use (any frame rate but 60, or fast forward)
uint64_t g_controller_mgr = 0;  // the sead::ControllerMgr the frame's calc phase sampled

DisplayPlan g_display;  // decided at initAgl
std::atomic<float> g_mouse_dx{0.0f}, g_mouse_dy{0.0f};
float g_stick_x = 0.0f, g_stick_y = 0.0f;  // the mouse's stick deflection for the current logic step

// ---- cameras ---------------------------------------------------------------------------------------------------
// al::CameraDirector (1.3.0): +0x00 a pointer whose first int is the number of views, +0x08 the array of
// al::CameraPoseUpdater*, one per view. Each updater's sead::LookAtCamera is at +0x28 (CameraPoseUpdater::update
// has the poser write it through its vtable's makeLookAtCamera) and its sead::PerspectiveProjection at +0x88.

constexpr uint64_t kUpdaterCamera = 0x28;
constexpr uint64_t kCamMatrix = 0x08, kCamPos = 0x38, kCamAt = 0x44, kCamUp = 0x50, kCamEnd = 0x5c;
constexpr int kMaxViews = 8;

struct CameraSlot {
    uint64_t cam = 0;
    bool valid = false, applied = false;
    LookAt prev{}, curr{};
    std::array<uint8_t, kCamEnd - kCamMatrix> saved{};
};
std::array<CameraSlot, kMaxViews> g_cams{};
uint64_t g_director = 0;  // the director that updated during the last step
uint64_t g_kit = 0;       // the actor kit whose graphics were last prepared

// The director comes from the game's own call, and what it points to is the game's: a plain check is enough.
bool guest_ptr(uint64_t p) { return p != 0 && !(p & 7); }

LookAt read_camera(uint64_t cam) {
    LookAt c;
    std::memcpy(&c.pos, reinterpret_cast<const void*>(cam + kCamPos), sizeof c.pos);
    std::memcpy(&c.at, reinterpret_cast<const void*>(cam + kCamAt), sizeof c.at);
    std::memcpy(&c.up, reinterpret_cast<const void*>(cam + kCamUp), sizeof c.up);
    return c;
}
void write_camera(uint64_t cam, const LookAt& c) {
    const ViewMatrix m = look_at_matrix(c);
    std::memcpy(reinterpret_cast<void*>(cam + kCamMatrix), m.m, sizeof m.m);
    std::memcpy(reinterpret_cast<void*>(cam + kCamPos), &c.pos, sizeof c.pos);
    std::memcpy(reinterpret_cast<void*>(cam + kCamAt), &c.at, sizeof c.at);
    std::memcpy(reinterpret_cast<void*>(cam + kCamUp), &c.up, sizeof c.up);
}

int director_views(uint64_t director, std::array<uint64_t, kMaxViews>& cams) {
    if (!guest_ptr(director)) return 0;
    const uint64_t info = ld<uint64_t>(director);
    const uint64_t updaters = ld<uint64_t>(director + 8);
    if (!guest_ptr(info) || !guest_ptr(updaters)) return 0;
    const int n = std::min(ld<int32_t>(info), kMaxViews);
    int found = 0;
    for (int i = 0; i < n; ++i) {
        const uint64_t u = ld<uint64_t>(updaters + uint64_t(i) * 8);
        if (guest_ptr(u)) cams[size_t(found++)] = u + kUpdaterCamera;
    }
    return found;
}

// The game's own cameras back before it steps or reads them.
void cameras_restore() {
    for (CameraSlot& s : g_cams) {
        if (!s.applied) continue;
        std::memcpy(reinterpret_cast<void*>(s.cam + kCamMatrix), s.saved.data(), s.saved.size());
        s.applied = false;
    }
}
void cameras_reset() {
    cameras_restore();
    g_cams = {};
}

// After the steps of a frame: the newest camera of each view becomes the one to interpolate towards.
void cameras_capture() {
    std::array<uint64_t, kMaxViews> cams{};
    const int n = director_views(g_director, cams);
    for (int i = 0; i < kMaxViews; ++i) {
        CameraSlot& s = g_cams[size_t(i)];
        if (i >= n) {
            s = {};
            continue;
        }
        const LookAt now = read_camera(cams[size_t(i)]);
        s.prev = (s.valid && s.cam == cams[size_t(i)]) ? s.curr : now;
        s.curr = now;
        s.cam = cams[size_t(i)];
        s.valid = true;
    }
}

void cameras_apply(float alpha) {
    if (alpha >= 0.999f) return;
    for (CameraSlot& s : g_cams) {
        if (!s.valid) continue;
        LookAt between;
        if (!lerp_camera(s.prev, s.curr, alpha, between)) continue;
        if (!s.applied) {
            std::memcpy(s.saved.data(), reinterpret_cast<const void*>(s.cam + kCamMatrix), s.saved.size());
            s.applied = true;
        }
        write_camera(s.cam, between);
    }
}

// The view constants the GPU reads come from the cameras when the kit prepares its graphics; after moving the
// cameras that is done again (al::LiveActorKit::preDrawGraphics, the scene's control does it once per step).
void redo_pre_draw(CPU& c) {
    if (!g_kit || !g_orig[kKitPreDrawGraphics]) return;
    const uint64_t x0 = c.x[0];
    c.x[0] = g_kit;
    g_orig[kKitPreDrawGraphics](c);
    c.x[0] = x0;
}

// Only above 60: at 30 every frame lands on a step (alpha 0), and drawing the step before would only add latency.
bool interpolating() {
    return g_stepping && g_frame_settings.interpolate && g_frame_settings.frame_rate > pacing::kGuestHz;
}

// ---- the overrides ---------------------------------------------------------------------------------------------

// al::GameFrameworkNx::procFrame_(): one host frame (the task manager's calc, then the draw, then present).
void hook_proc_frame(CPU& c) {
    {
        std::lock_guard lk(g_settings_lock);
        g_frame_settings = g_settings;
    }
    const bool was_interpolating = interpolating();
    // Every rate but the console's own steps by the clock: 30 is two steps a frame, 144 is 60 steps in 144 frames
    // (nx::pacing paces the frames at the rate and gives the steps; under a replay by the frame grid alone).
    g_stepping = g_frame_settings.frame_rate != pacing::kGuestHz || g_frame_settings.fast_forward;
    if (g_stepping) {
        const pacing::Step s = g_step.advance(now_ns(), pacing::step_config());
        g_plan = {s.ticks, s.alpha};
    } else {
        g_step.reset();
        g_plan = {};
    }
    if (was_interpolating && !interpolating()) cameras_reset();
    g_last_ticks.store(g_plan.ticks, std::memory_order_relaxed);
    g_last_alpha.store(g_plan.alpha, std::memory_order_relaxed);
    g_orig[kProcFrame](c);
}

// sead::ControllerMgr::calc(): the controllers are sampled only on frames that step, so a press is not taken and
// cleared again on a frame the game does not see. On a frame of several steps (30 fps, catching up) movement samples
// them again before each step after the first: a press triggers once, and held-button repeats count 60 a second.
void hook_controller_calc(CPU& c) {
    g_controller_mgr = c.x[0];
    if (g_plan.ticks > 0) g_orig[kControllerMgrCalc](c);
}

// GameSystem::movement(): the game's whole logic step (pads, the sequence and its scene, audio, play time).
void hook_game_system_movement(CPU& c) {
    cameras_restore();
    if (g_plan.ticks <= 0) {  // a frame that only draws
        if (interpolating()) {
            cameras_apply(g_plan.alpha);
            redo_pre_draw(c);
        }
        return;
    }
    const uint64_t self = c.x[0];
    for (int t = 0; t < g_plan.ticks; ++t) {
        const float dx = g_mouse_dx.exchange(0.0f, std::memory_order_relaxed);
        const float dy = g_mouse_dy.exchange(0.0f, std::memory_order_relaxed);
        g_stick_x = g_stick_y = 0.0f;
        if (g_frame_settings.mouse_camera) mouse_to_stick(dx, dy, g_frame_settings.mouse_counts_full, g_stick_x, g_stick_y);
        if (t > 0 && g_controller_mgr) {
            c.x[0] = g_controller_mgr;
            g_orig[kControllerMgrCalc](c);
        }
        c.x[0] = self;
        g_orig[kGameSystemMovement](c);
    }
    if (interpolating()) {
        cameras_capture();
        cameras_apply(g_plan.alpha);
        if (g_plan.alpha < 0.999f) redo_pre_draw(c);
    }
}

// al::CameraDirector::update(): which director the scene steps (one per scene; a new one after a scene change).
void hook_camera_director_update(CPU& c) {
    if (c.x[0] != g_director) {
        cameras_reset();
        g_director = c.x[0];
    }
    g_orig[kCameraDirectorUpdate](c);
}

// al::LiveActorKit::preDrawGraphics(): remembered, to be done again after the cameras move.
void hook_kit_pre_draw(CPU& c) {
    g_kit = c.x[0];
    g_orig[kKitPreDrawGraphics](c);
}

// al::GameFrameworkNx::initAgl(heap, virtual w, h, docked w, h, handheld w, h): the docked and handheld frame buffers
// sized for the display, each by the same scale of its own height (render_scale: 2 is 3840x2160 docked, 2560x1440
// handheld) and the same shape. The 1920x1080 virtual screen the layouts are made for stays.
void hook_init_agl(CPU& c) {
    Settings s;
    {
        std::lock_guard lk(g_settings_lock);
        s = g_settings;
    }
    g_display = plan_display(s.display_aspect, s.render_scale);
    const uint32_t w = uint32_t(c.x[4]), h = uint32_t(c.x[5]);
    if (w == 1920 && h == 1080 && (g_display.width != w || g_display.height != h)) {
        c.x[4] = g_display.width;
        c.x[5] = g_display.height;
        log("game: frame buffer %ux%u for the display (game's own %ux%u), aspect %.4f", g_display.width,
            g_display.height, w, h, double(g_display.aspect));
    }
    const DisplayPlan handheld = plan_display(s.display_aspect, s.render_scale, kHandheldHeight);
    const uint32_t hw = uint32_t(c.x[6]), hh = uint32_t(c.x[7]);
    if (hw == 1280 && hh == 720 && (handheld.width != hw || handheld.height != hh)) {
        c.x[6] = handheld.width;
        c.x[7] = handheld.height;
        log("game: handheld frame buffer %ux%u for the display (game's own %ux%u)", handheld.width, handheld.height, hw,
            hh);
    }
    g_orig[kInitAgl](c);
}

// sead::PerspectiveProjection::set(near, far, fovy, aspect): the 3D cameras' projections (al::CameraPoseUpdater and
// the shooter camera are its only callers in 1.3.0).
void hook_perspective_set(CPU& c) {
    const Perspective in{c.v[0].f32[0], c.v[1].f32[0], c.v[2].f32[0], c.v[3].f32[0]};
    const Perspective out = adjust_perspective(in, g_display, g_frame_settings.fov_scale);
    c.v[2].f32[0] = out.fovy;
    c.v[3].f32[0] = out.aspect;
    g_orig[kPerspectiveSet](c);
}

// kp::getRightStick(int port) -> sead::Vector2f in s0, s1: what turns the camera; the mouse adds to it.
void hook_get_right_stick(CPU& c) {
    g_orig[kGetRightStick](c);
    if (g_stick_x == 0.0f && g_stick_y == 0.0f) return;
    float x = c.v[0].f32[0], y = c.v[1].f32[0];
    x = std::clamp(x + g_stick_x, -1.0f, 1.0f);
    y = std::clamp(y + g_stick_y, -1.0f, 1.0f);
    c.v[0].f32[0] = x;
    c.v[1].f32[0] = y;
}

struct OverrideSpec {
    const char* id;
    Hook slot;
    Fn fn;
};
constexpr OverrideSpec kOverrides[] = {
    {"procFrame", kProcFrame, &hook_proc_frame},
    {"gameSystemMovement", kGameSystemMovement, &hook_game_system_movement},
    {"controllerMgrCalc", kControllerMgrCalc, &hook_controller_calc},
    {"cameraDirectorUpdate", kCameraDirectorUpdate, &hook_camera_director_update},
    {"kitPreDrawGraphics", kKitPreDrawGraphics, &hook_kit_pre_draw},
    {"initAgl", kInitAgl, &hook_init_agl},
    {"perspectiveSet", kPerspectiveSet, &hook_perspective_set},
    {"getRightStick", kGetRightStick, &hook_get_right_stick},
};

}  // namespace

void set_settings(const Settings& s) {
    std::lock_guard lk(g_settings_lock);
    g_settings = s;
    pacing::set_frame_rate(s.frame_rate, s.fast_forward);  // the vsync event and the presents follow the cap
}

Settings settings() {
    std::lock_guard lk(g_settings_lock);
    return g_settings;
}

void add_mouse_motion(float dx, float dy) {
    // Two relaxed adds: a step may take dx of one motion and dy of the next, which nobody can see.
    float cur = g_mouse_dx.load(std::memory_order_relaxed);
    while (!g_mouse_dx.compare_exchange_weak(cur, cur + dx, std::memory_order_relaxed)) {}
    cur = g_mouse_dy.load(std::memory_order_relaxed);
    while (!g_mouse_dy.compare_exchange_weak(cur, cur + dy, std::memory_order_relaxed)) {}
}

StepPlan last_step() {
    return {g_last_ticks.load(std::memory_order_relaxed), g_last_alpha.load(std::memory_order_relaxed)};
}

InstallReport install_hooks(Clock clock) {
    g_clock = clock;
    InstallReport r;
    const LoadedModule* main_mod = module_at(kModuleBase);
    if (!main_mod || !main_mod->info || !main_mod->table) {
        log("game: no main module; no engine hooks");
        return r;
    }
    r.version = version_for(main_mod->info->text_size, main_mod->info->ro_size);
    if (!r.version) {
        log("game: main (text %#llx, ro %#llx) is not a build with an engine table; no engine hooks",
            static_cast<unsigned long long>(main_mod->info->text_size),
            static_cast<unsigned long long>(main_mod->info->ro_size));
        return r;
    }
    for (const OverrideSpec& o : kOverrides) {
        const HookSite* site = find_site(*r.version, o.id);
        if (!site) continue;
        const Resolved res = resolve(*site, main_mod->base, &find_symbol);
        if (!res.addr) {
            ++r.missing;
            log("game: %s: %s not found", o.id, site->pretty);
            continue;
        }
        if (!res.matches) {
            ++r.moved;
            log("game: %s: %s at %#llx, not main+%#llx: left alone", o.id, site->pretty,
                static_cast<unsigned long long>(res.addr), static_cast<unsigned long long>(site->offset));
            continue;
        }
        const uint64_t index = (res.addr - main_mod->base - main_mod->info->text) / 4;
        Fn& entry = main_mod->table[index];
        if (!entry || entry == o.fn) {
            ++r.missing;
            log("game: %s: no lifted function at main+%#llx", o.id, static_cast<unsigned long long>(site->offset));
            continue;
        }
        g_orig[size_t(o.slot)] = entry;
        entry = o.fn;
        ++r.installed;
    }
    log("game: engine hooks for %s: %d installed, %d missing, %d moved", r.version->name, r.installed, r.missing,
        r.moved);
    install_start_stage(*main_mod);  // TOAD_START_STAGE only
    return r;
}

}  // namespace nx::game
