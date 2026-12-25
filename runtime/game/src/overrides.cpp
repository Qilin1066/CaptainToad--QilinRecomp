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
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <nx/cpu.h>
#include <nx/fsr3_config.hpp>
#include <nx/module.h>
#include <nx/runtime.h>

#include "nx/game/start_stage.h"
#include "nx/game/samplers.h"
#include "nx/game/view.h"
#include "nx/pacing/pacing.hpp"
#include "qilin/rt/options.hpp"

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
    kRegisterSampler,
    kInitGraphics,
    kShadowSetSize,
    kAlInitDrawInfo,
    kEuiSetupOrtho,
    kLayoutCalc,
    kEuiLayoutCalc,
    kFrameworkInit,
    kDtaInit,
    kBloomDraw,
    kStressBufferX,
    kStressBufferY,
    kRenderVariables,
    kUpdateViewGpu,
    kHdrComposeDraw,
    kHookCount,
};
std::array<Fn, kHookCount> g_orig{};
SceneCaptureFn g_scene_capture = nullptr;
struct SceneView {
    SceneCapture capture;
    uint64_t projection = 0;
};
std::array<SceneView, 32> g_scene_views;
void samplers_frame();  // (the samplers section)

Settings g_frame_settings;  // the settings of the frame being made (procFrame_ takes them)
pacing::Stepper g_step;
pacing::CatchUp g_catch_up;  // the steps at 60
std::atomic<bool> g_pause_frames{false};
std::atomic<bool> g_frames_parked{false};
std::mutex g_pause_lock;
std::condition_variable g_pause_changed;
StepPlan g_plan;
std::atomic<uint64_t> g_pointer_ns{0};  // the last pointer activity (note_pointer_activity), 0: none yet
uint64_t g_gyro_cursor_flag = 0;          // kp::isGyroCursorAlwaysOn's flag in guest memory (0: not found)
std::atomic<int> g_last_ticks{1};
std::atomic<float> g_last_alpha{1.0f};
bool g_stepping = false;  // the steps come from the frame rate's grid (any frame rate but 60, or fast forward)
uint64_t g_controller_mgr = 0;  // the sead::ControllerMgr the frame's calc phase sampled

DisplayPlan g_display;  // decided at initAgl
DisplayPlan g_handheld;  // the handheld frame buffer, decided at initAgl
std::mutex g_mouse_lock;
std::array<double, 2> g_mouse_delta{};
bool g_mouse_enabled = false;
float g_stick_x = 0.0f, g_stick_y = 0.0f;  // the mouse's stick deflection for the current logic step

std::array<double, 2> take_mouse_motion() {
    const std::lock_guard lock(g_mouse_lock);
    const auto delta = g_mouse_delta;
    g_mouse_delta = {};
    return delta;
}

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
bool g_defer_pre_draw = false;          // the steps' preparations wait for the frame's (hook_kit_pre_draw)
std::vector<uint64_t> g_deferred_kits;  // the kits the last step prepared, prepared once after it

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

// ---- auto exposure (agl::pfx::AutoExposure, 1.3.0) --------------------------------------------------------------
// The adaptation is a GPU pass in AutoExposure::draw (drawHistogramCalc): it reads the last result (the context's
// buffer [+0x1540]) and writes the new one ([+0x1544]), moving towards the histogram's exposure by BlendRateUp or
// BlendRateDown (+0x870, +0x890, which HdrCompose::movement sets every step). AutoExposure::calc swaps the two, when
// a draw has been made since (the byte at +0x1548), and it runs in al::LiveActorKit::preDrawGraphics
// (-> GraphicsSystemInfo::preDrawGraphics -> HdrCompose::preDrawGraphics), once per step. So the exposure moves one
// blend a draw, at most one a step: on the console one a step. Other frame rates keep that:
// - a frame of n steps (30 fps, catching up) draws once, so that draw blends as n steps would:
//   1 - (1 - rate)^n (the same target each time, as the frame has one picture);
// - preDrawGraphics done again for the interpolated cameras must not swap: a frame that only draws then makes the
//   step's blend again from the same last result, with the newer picture.
// The kit's GraphicsSystemInfo is at +0x20, its HdrCompose at +0x100, the AutoExposure at HdrCompose+0xe20.
constexpr uint64_t kKitGraphicsInfo = 0x20, kInfoHdrCompose = 0x100, kHdrAutoExposure = 0xe20;
constexpr uint64_t kAeContextCount = 0x1d8, kAeContexts = 0x1e0, kAeContextSize = 0x1550;
constexpr uint64_t kAeCtxSwap = 0x1540;  // int read, int write, byte drawn (+0x1548)
constexpr uint64_t kAeBlendUp = 0x870, kAeBlendDown = 0x890;
constexpr int kAeMaxContexts = 4;

uint64_t auto_exposure_of(uint64_t kit) {
    if (!guest_ptr(kit)) return 0;
    const uint64_t info = ld<uint64_t>(kit + kKitGraphicsInfo);
    if (!guest_ptr(info)) return 0;
    const uint64_t hdr = ld<uint64_t>(info + kInfoHdrCompose);
    return guest_ptr(hdr) ? hdr + kHdrAutoExposure : 0;
}

// The swap state of each context, kept over a call that must not move it.
struct AeSwapState {
    uint64_t ae = 0;
    int count = 0;
    std::array<std::array<uint8_t, 12>, kAeMaxContexts> saved{};
};
AeSwapState ae_save_swap(uint64_t ae) {
    AeSwapState s;
    if (!ae) return s;
    const uint64_t contexts = ld<uint64_t>(ae + kAeContexts);
    const int n = ld<int32_t>(ae + kAeContextCount);
    if (!guest_ptr(contexts) || n <= 0 || n > kAeMaxContexts) return s;
    s.ae = ae;
    s.count = n;
    for (int i = 0; i < n; ++i)
        std::memcpy(s.saved[size_t(i)].data(),
                    reinterpret_cast<const void*>(contexts + uint64_t(i) * kAeContextSize + kAeCtxSwap), 12);
    return s;
}
void ae_restore_swap(const AeSwapState& s) {
    if (!s.ae) return;
    const uint64_t contexts = ld<uint64_t>(s.ae + kAeContexts);
    if (!guest_ptr(contexts) || ld<int32_t>(s.ae + kAeContextCount) != s.count) return;
    for (int i = 0; i < s.count; ++i)
        std::memcpy(reinterpret_cast<void*>(contexts + uint64_t(i) * kAeContextSize + kAeCtxSwap),
                    s.saved[size_t(i)].data(), 12);
}

// The blend rates of the frame's draw, put back before the next step or draw.
struct AeBlend {
    uint64_t ae = 0;
    float up = 0, down = 0;          // the game's
    float drawn_up = 0, drawn_down = 0;  // written for the draw
};
std::vector<uint64_t> g_ae_stepped;  // the AutoExposures prepared by this frame's last step
std::vector<AeBlend> g_ae_blend;

void ae_blends_restore() {
    for (const AeBlend& b : g_ae_blend) {
        // Only if still what was written (the object is the game's, and a scene change may have replaced it).
        if (ld<float>(b.ae + kAeBlendUp) == b.drawn_up) st<float>(b.ae + kAeBlendUp, b.up);
        if (ld<float>(b.ae + kAeBlendDown) == b.drawn_down) st<float>(b.ae + kAeBlendDown, b.down);
    }
    g_ae_blend.clear();
}

void ae_blends_for_steps(int steps) {
    if (steps <= 1) return;
    for (const uint64_t ae : g_ae_stepped) {
        AeBlend b{ae, ld<float>(ae + kAeBlendUp), ld<float>(ae + kAeBlendDown), 0, 0};
        b.drawn_up = blend_for_steps(b.up, steps);
        b.drawn_down = blend_for_steps(b.down, steps);
        st<float>(ae + kAeBlendUp, b.drawn_up);
        st<float>(ae + kAeBlendDown, b.drawn_down);
        g_ae_blend.push_back(b);
    }
}

// The view constants the GPU reads come from the cameras when the kit prepares its graphics
// (al::LiveActorKit::preDrawGraphics, which the scene's control does once per step); a frame that only draws is
// prepared too, with the cameras between steps when interpolating. Not a step: the auto exposure's swap is kept.
void redo_pre_draw(CPU& c) {
    if (!g_kit || !g_orig[kKitPreDrawGraphics]) return;
    const AeSwapState swap = ae_save_swap(auto_exposure_of(g_kit));
    const uint64_t x0 = c.x[0];
    c.x[0] = g_kit;
    g_orig[kKitPreDrawGraphics](c);
    c.x[0] = x0;
    ae_restore_swap(swap);
}

// Only above 60: at 30 every frame lands on a step (alpha 0), and drawing the step before would only add latency.
bool interpolating() {
    return g_stepping && g_frame_settings.interpolate && g_frame_settings.frame_rate > pacing::kGuestHz;
}

// Calls the game's function with `value` in place of what argument register `reg` points to: a copy on the guest's
// stack, below what the caller uses, gone when the function returns.
template <class T>
void call_with_copy(CPU& c, Hook h, int reg, const T& value) {
    const uint64_t sp = c.x[31];
    const uint64_t at = (sp - sizeof(T)) & ~uint64_t(15);
    std::memcpy(reinterpret_cast<void*>(at), &value, sizeof value);
    c.x[31] = at;
    c.x[reg] = at;
    g_orig[h](c);
    c.x[31] = sp;
}

// ---- the HUD on a wider screen: nn::ui2d's panes (1.3.0) -------------------------------------------------------
// nn::ui2d::Layout: the root pane at +0x18, the layout's size (width, height) at +0x28. nn::ui2d::Pane: its link in
// its parent's list at +0x08 (the next at +0x10), the parent at +0x18, its children's list at +0x20 (the first at
// +0x28), translation +0x30, scale +0x48, size +0x50, and at +0x5b the parent-relative origin (bits 4-5: 0 centre,
// 1 left, 2 right; Pane::CalculateGlobalMatrixSelf adds half the parent's width for them).
constexpr uint64_t kLayoutRoot = 0x18, kLayoutSize = 0x28;
constexpr uint64_t kPaneNext = 0x10, kPaneChildren = 0x20, kPaneFirst = 0x28, kPaneTrans = 0x30, kPaneScale = 0x48,
                   kPaneSize = 0x50, kPaneBasePos = 0x5b;
constexpr int kMaxPaneDepth = 4, kMaxPanes = 4096;

struct Moved {
    uint64_t addr;
    float was;
};
std::vector<Moved> g_moved;  // the translations moved for this calculation, put back after it
std::vector<uint64_t> g_logged_layouts;

struct LayoutWalk {
    float layout_w, layout_h, widen;
    HudPlace place;
    int panes = 0, widened = 0, shifted = 0;
};

// The panes widened for the edges alone (the root, and screen-sized panes with panes of their own): their widths
// go back when the HUD moves to the middle. A pane is put back only if its width is still the one written (the
// layout may be gone, its memory the game's again).
struct Widened {
    uint64_t pane;
    float was, now;
};
std::vector<Widened> g_edges_widened;
constexpr size_t kMaxWidened = 16384;
HudPlace g_hud_laid = HudPlace::edges;  // the placement the layouts were last calculated for

void widen_width(uint64_t pane, float layout_w, float widen, int& count, bool edges_only = false) {
    // Only a width that is still the layout's own (times the pane's scale): the next calculation finds it widened
    // and leaves it.
    const float w = ld<float>(pane + kPaneSize);
    if (std::fabs(w * std::fabs(ld<float>(pane + kPaneScale)) - layout_w) <= layout_w * 0.01f) {
        st<float>(pane + kPaneSize, w * widen);
        ++count;
        if (edges_only) {
            if (g_edges_widened.size() >= kMaxWidened)  // forget the panes no longer as written
                std::erase_if(g_edges_widened, [](const Widened& e) { return ld<float>(e.pane + kPaneSize) != e.now; });
            if (g_edges_widened.size() < kMaxWidened) g_edges_widened.push_back({pane, w, w * widen});
        }
    }
}

// The HUD from the edges to the middle: the edges' widths back (the next calculations lay it out centred).
void hud_to_centre() {
    for (const Widened& e : g_edges_widened)
        if (ld<float>(e.pane + kPaneSize) == e.now) st<float>(e.pane + kPaneSize, e.was);
    g_edges_widened.clear();
}

void walk_panes(uint64_t pane, int depth, LayoutWalk& lw) {
    const uint64_t head = pane + kPaneChildren;
    uint64_t node = ld<uint64_t>(pane + kPaneFirst);
    while (node != head && guest_ptr(node) && lw.panes++ < kMaxPanes) {
        const uint64_t child = node - 8;
        PaneView v;
        v.x = ld<float>(child + kPaneTrans);
        v.width = ld<float>(child + kPaneSize) * std::fabs(ld<float>(child + kPaneScale));
        v.height = ld<float>(child + kPaneSize + 4) * std::fabs(ld<float>(child + kPaneScale + 4));
        v.origin_h = (ld<uint8_t>(child + kPaneBasePos) >> 4) & 3;
        v.has_children = ld<uint64_t>(child + kPaneFirst) != child + kPaneChildren;
        const PaneAction a = layout_pane(v, lw.layout_w, lw.layout_h, lw.widen, lw.place);
        if (a.widen) widen_width(child, lw.layout_w, lw.widen, lw.widened, v.has_children || depth > 0);
        if (a.descend && depth < kMaxPaneDepth) walk_panes(child, depth + 1, lw);
        if (a.shift != 0.0f) {
            g_moved.push_back({child + kPaneTrans, v.x});
            st<float>(child + kPaneTrans, v.x + a.shift);
            ++lw.shifted;
        }
        node = ld<uint64_t>(child + kPaneNext);
    }
}

// nn::ui2d::Layout::CalculateImpl and eui::LayoutEx's (only ever called through the vtable): the panes' global
// matrices for the frame. On a wider screen the screen-sized ones widen and, at the edges, the sides move out, for
// this calculation only (the translations go back after it, so the game and its animations never see them).
void layout_calc(CPU& c, Hook h) {
    const float widen = hud_widen(g_display);
    const uint64_t layout = c.x[0];
    if (g_frame_settings.hud != g_hud_laid) {  // the HUD's placement changed in the menu: from this calculation on
        if (g_frame_settings.hud == HudPlace::centre) hud_to_centre();
        g_hud_laid = g_frame_settings.hud;
        g_logged_layouts.clear();
    }
    if (widen <= 1.0f || !guest_ptr(layout)) return g_orig[h](c);
    const uint64_t root = ld<uint64_t>(layout + kLayoutRoot);
    LayoutWalk lw{ld<float>(layout + kLayoutSize), ld<float>(layout + kLayoutSize + 4), widen, g_frame_settings.hud};
    if (!guest_ptr(root) || lw.layout_h <= 0.0f || std::fabs(lw.layout_w / lw.layout_h - kAspect169) > 0.01f)
        return g_orig[h](c);
    g_moved.clear();
    if (lw.place == HudPlace::edges) widen_width(root, lw.layout_w, widen, lw.widened, true);
    walk_panes(root, 0, lw);
    g_orig[h](c);
    for (auto it = g_moved.rbegin(); it != g_moved.rend(); ++it) st<float>(it->addr, it->was);
    // Each layout said once (the first 64): what its first calculation on the wide screen changed.
    if ((lw.widened || lw.shifted) && g_logged_layouts.size() < 64 &&
        std::find(g_logged_layouts.begin(), g_logged_layouts.end(), layout) == g_logged_layouts.end()) {
        g_logged_layouts.push_back(layout);
        log("game: layout %#llx (%gx%g) on a %.3fx wider screen: %d panes, %d widened, %d moved to the edges",
            static_cast<unsigned long long>(layout), double(lw.layout_w), double(lw.layout_h), double(widen), lw.panes,
            lw.widened, lw.shifted);
    }
}

// ---- the overrides ---------------------------------------------------------------------------------------------

constexpr uint64_t kFrameworkDocked = 0x279;  // al::GameFrameworkNx: the docked frame buffer (+0x220), else +0x230
uint64_t g_framework = 0;  // the framework (initializeGraphicsSystem's)

// agl::pfx::Bloom::draw_(context, view, arg, bool): the glow's mips and Gaussian passes take their working sizes, and so
// the distance between their samples, from the view's viewport scale (bloom+0x588: the per-view contexts, 0xc98 bytes
// each, the scale at +0xc50; bloom+0x580: how many). In a frame buffer of more lines than the console's the same samples
// lie closer together on the screen and the glow shrinks: the scale is measured against the console's lines for the
// call, so the glow spreads as far as on the console.
constexpr uint64_t kBloomViews = 0x580, kBloomContexts = 0x588, kBloomContextSize = 0xc98, kBloomViewportScale = 0xc50;
void hook_bloom_draw(CPU& c) {
    const bool docked = !g_framework || ld<uint8_t>(g_framework + kFrameworkDocked);
    const uint32_t native = docked ? kDockedHeight : kHandheldHeight;
    const uint32_t lines = (docked ? g_display : g_handheld).height;
    const uint64_t bloom = c.x[0];
    const uint64_t contexts = lines > native && guest_ptr(bloom) ? ld<uint64_t>(bloom + kBloomContexts) : 0;
    if (!guest_ptr(contexts)) return g_orig[kBloomDraw](c);
    const uint32_t view = uint32_t(c.x[2]), views = ld<uint32_t>(bloom + kBloomViews);
    const uint64_t at = contexts + uint64_t(view < views ? view : 0) * kBloomContextSize + kBloomViewportScale;
    const float scale = ld<float>(at);
    st<float>(at, scale * float(native) / float(lines));
    static bool said = false;
    if (!said) log("game: the glow drawn as wide as at %u lines (%u here)", native, lines);
    said = true;
    g_orig[kBloomDraw](c);
    st<float>(at, scale);
}

// al::GameFrameworkNx::procFrame_(): one host frame (the task manager's calc, then the draw, then present).
void hook_proc_frame(CPU& c) {
    if (g_pause_frames.load()) {
        std::unique_lock lk(g_pause_lock);
        g_frames_parked.store(true);
        g_pause_changed.wait(lk, [] { return !g_pause_frames.load(); });
        g_frames_parked.store(false);
        g_step.reset();
        g_catch_up.reset();
    }
    if (g_scene_capture) g_scene_views = {};
    const bool was_interpolating = interpolating();
    {
        std::lock_guard lk(g_settings_lock);
        g_frame_settings = g_settings;
    }
    // Every rate but the console's own steps by the clock: 30 is two steps a frame, 144 is 60 steps in 144 frames
    // (nx::pacing paces the frames at the rate and gives the steps; under a replay by the frame grid alone).
    g_stepping = g_frame_settings.frame_rate != pacing::kGuestHz || g_frame_settings.fast_forward;
    if (g_stepping) {
        const pacing::Step s = g_step.advance(now_ns(), pacing::step_config());
        g_plan = {s.ticks, s.alpha};
        g_catch_up.reset();
    } else {
        // At 60 a frame is a step; more only when the frames come slower than that (pacing::CatchUp), and never under a
        // replay.
        g_step.reset();
        g_plan = {};
        const pacing::StepConfig config = pacing::step_config();
        if (!config.fixed_time) g_plan.ticks = g_catch_up.advance(now_ns(), config.grid);
        if (g_plan.ticks > 1) {
            static bool said = false;
            if (!said) log("game: the frames come slower than 60 a second: several steps in one keep the game's speed");
            said = true;
        }
    }
    if (was_interpolating && !interpolating()) cameras_reset();
    samplers_frame();
    g_last_ticks.store(g_plan.ticks, std::memory_order_relaxed);
    g_last_alpha.store(g_plan.alpha, std::memory_order_relaxed);
    if (g_gyro_cursor_flag)
        st<uint8_t>(g_gyro_cursor_flag,
                    pointer_shown(now_ns(), g_pointer_ns.load(std::memory_order_relaxed)) ? uint8_t(1) : uint8_t(0));
    const uint64_t fw = c.x[0];
    g_orig[kProcFrame](c);
    // Which of its frame buffers the game draws to (ProductSequence::update sets it from the console's mode,
    // al::ApplicationMessageReceiver): said when it changes.
    static int drawn_to = -1;
    if (fw && fw == g_framework)
        if (const int docked = ld<uint8_t>(fw + kFrameworkDocked) ? 1 : 0; docked != drawn_to) {
            drawn_to = docked;
            log("game: drawing to the %s frame buffer", docked ? "docked" : "handheld");
        }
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
    ae_blends_restore();
    g_stick_x = g_stick_y = 0.0f;
    if (g_plan.ticks <= 0) {  // a frame that only draws
        // Prepared for its draw all the same, with or without interpolation: a draw takes per-frame textures from
        // agl's dynamic texture allocator, given back as the frames are prepared, so frames drawn unprepared use them
        // up (at 144 fps without interpolation the pool ran out in the first course and the game faulted).
        if (interpolating()) cameras_apply(g_plan.alpha);
        redo_pre_draw(c);
        return;
    }
    const uint64_t self = c.x[0];
    // One preparation per drawn frame, after its last step (and with the cameras between steps when interpolating),
    // as on the console, where each step is drawn: see hook_kit_pre_draw.
    const bool interpolate = interpolating() && g_plan.alpha < 0.999f;
    g_defer_pre_draw = interpolate || g_plan.ticks > 1;
    for (int t = 0; t < g_plan.ticks; ++t) {
        const auto [dx, dy] = take_mouse_motion();
        g_stick_x = g_stick_y = 0.0f;
        if (g_frame_settings.mouse_camera) mouse_to_stick(dx, dy, g_frame_settings.mouse_counts_full, g_stick_x, g_stick_y);
        if (t > 0 && g_controller_mgr) {
            c.x[0] = g_controller_mgr;
            g_orig[kControllerMgrCalc](c);
        }
        c.x[0] = self;
        g_ae_stepped.clear();  // the draw's are the last step's (an earlier step's scene may be gone)
        g_deferred_kits.clear();
        g_orig[kGameSystemMovement](c);
    }
    const bool deferred = g_defer_pre_draw;
    g_defer_pre_draw = false;
    ae_blends_for_steps(g_plan.ticks);
    if (interpolating()) {
        cameras_capture();
        cameras_apply(g_plan.alpha);
    }
    if (deferred) {
        const uint64_t x0 = c.x[0];
        for (const uint64_t kit : g_deferred_kits) {
            c.x[0] = kit;
            g_orig[kKitPreDrawGraphics](c);
        }
        c.x[0] = x0;
        g_deferred_kits.clear();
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

// al::LiveActorKit::preDrawGraphics(): remembered, to be done again after the cameras move; under the fixed step
// its auto exposure too, whose draw blends for every step of the frame (ae_blends_for_steps).
//
// The preparation is the frame's: it swaps the double-buffered per-frame data the draw's GPU work reads
// (al::SimpleModelEnv::swapBuffer, the auto exposure's results, the view constants), and the renderer reads those
// buffers from guest memory when it replays the frame, a frame or two after the game made it (the game's syncs keep
// it from writing the half in use). Prepared twice for one draw (a step, then again for the interpolated cameras; or
// two steps in one frame), the swaps come back to the half the frame before is still being drawn from, and the game
// writes over it: objects and lighting flicker, black for a frame. So on a frame that interpolates or makes several
// steps, the steps' preparations wait and the last step's runs once, after the cameras are placed.
void hook_kit_pre_draw(CPU& c) {
    g_kit = c.x[0];
    if (g_stepping || g_plan.ticks > 1)
        if (const uint64_t ae = auto_exposure_of(g_kit);
            ae && std::find(g_ae_stepped.begin(), g_ae_stepped.end(), ae) == g_ae_stepped.end())
            g_ae_stepped.push_back(ae);
    if (g_defer_pre_draw) {
        if (std::find(g_deferred_kits.begin(), g_deferred_kits.end(), g_kit) == g_deferred_kits.end())
            g_deferred_kits.push_back(g_kit);
        return;
    }
    g_orig[kKitPreDrawGraphics](c);
}

// ---- the effect textures' pool (view.h: texture_pool_for) -------------------------------------------------------
// A frame buffer larger than the game's needs agl::utl::DynamicTextureAllocator's pool larger by its area. The pool
// comes from the game's heaps, which are all made to the console's measure, so three steps make room for it:
// - nn::os::SetMemoryHeapSize (nninitStartup asks for 3 GiB): the memory heap larger by the pool;
// - sead::GameFrameworkNx::initialize: the root heap (Application's InitializeArg) larger by as much, and the pool's
//   own heap made at once at its end, before the game makes its heaps (so the game sees the free space it would);
// - agl::utl::DynamicTextureAllocator::initialize (from agl::Initialize in initAgl): its pool from that heap, at the
//   scaled size, in place of the game's 100 MiB from initAgl's own heap.
// At the game's own size or below nothing changes. The scale the pool was made for limits the frame buffers
// (display_plan); past kMaxTexturePool, the scale is limited at the start.
constexpr uint64_t kGameMemoryHeap = 0xC0000000;  // nninitStartup's nn::os::SetMemoryHeapSize
constexpr uint64_t kRootHeaps = 0x11c88f8;        // sead::HeapMgr::sRootHeaps: int count, int capacity, Heap** (+8)
// Beside the pool, its heap holds the allocator's own tables and agl's management of the pool's memory
// (agl::detail::MemoryPoolHeap: a sead::SeparateHeap of 32 bytes for every 512, a sixteenth of the pool).
inline uint64_t pool_slack(uint64_t pool) { return pool / 16 + (32ull << 20); }

Fn g_set_memory_heap_size = nullptr;  // the SDK's lifted nn::os::SetMemoryHeapSize
uint64_t g_pool_bytes = 0;            // the pool the memory heap was grown for (0: the game's own)
uint64_t g_pool_extra = 0;            // what the memory and root heaps were grown by
uint64_t g_pool_heap = 0;             // the pool's sead::ExpHeap
uint64_t g_exp_heap_create = 0, g_safe_string_vtable = 0;

// The pool for the settings at the start: for the plan's aspect a little wider (3%: the display's exact shape may
// come once the window is full screen, settings.cpp's display_aspect_of), and a scale the largest pool allows.
uint64_t pool_wanted(const Settings& s) {
    const float aspect = s.display_aspect > kAspect169 * 1.01f ? s.display_aspect * 1.03f : s.display_aspect;
    const ScalePick k = pick_scale(aspect, s.picture_height, s.render_scale, s.whole_factor, kMaxTexturePool, s.largest_image);
    const DisplayPlan p = plan_display(aspect, k.scale);
    return texture_pool_for(p.width, p.height);
}

// nn::os::SetMemoryHeapSize(size) -> Result. The SDK's own, reached through main's import (the SDK's table).
void hook_set_memory_heap_size(CPU& c) {
    const uint64_t asked = c.x[0];
    if (asked == kGameMemoryHeap && !g_pool_extra) {
        const uint64_t pool = pool_wanted(settings());
        if (pool > kGameTexturePool) {
            g_pool_bytes = pool;
            g_pool_extra = (pool + pool_slack(pool) + 0x1FFFFF) & ~uint64_t(0x1FFFFF);
            c.x[0] = asked + g_pool_extra;
            log("game: memory heap %llu MiB (the game's %llu MiB and %llu MiB for the effect textures' pool of %llu MiB)",
                static_cast<unsigned long long>(c.x[0] >> 20), static_cast<unsigned long long>(asked >> 20),
                static_cast<unsigned long long>(g_pool_extra >> 20), static_cast<unsigned long long>(pool >> 20));
        }
    }
    g_set_memory_heap_size(c);
    if (g_pool_extra && uint32_t(c.x[0]) != 0) {  // refused: the game's own size after all
        log("game: the memory heap of %llu MiB was refused (%#x): the game's own, at the game's own scale",
            static_cast<unsigned long long>((asked + g_pool_extra) >> 20), unsigned(c.x[0]));
        g_pool_extra = g_pool_bytes = 0;
        c.x[0] = asked;
        g_set_memory_heap_size(c);
    }
}

// A sead::SafeString for a heap's name (the heap copies it), on the guest's stack below `sp`; the new stack top.
uint64_t guest_name(uint64_t sp, const char* text, uint64_t& name) {
    const size_t n = std::strlen(text);
    const uint64_t at = (sp - 0x10 - (n + 1)) & ~uint64_t(15);
    std::memcpy(reinterpret_cast<void*>(at + 0x10), text, n + 1);
    st<uint64_t>(at, g_safe_string_vtable + 0x10);
    st<uint64_t>(at + 8, at + 0x10);
    name = at;
    return at;
}

// sead::GameFrameworkNx::initialize(InitializeArg): the root heap is InitializeArg's first word (Application's
// 0x94b00000). Grown by the pool, then the pool's heap made from its end.
void hook_framework_initialize(CPU& c) {
    if (!g_pool_extra || !guest_ptr(c.x[0])) return g_orig[kFrameworkInit](c);
    const uint64_t arg = c.x[0];
    const uint64_t root_size = ld<uint64_t>(arg);
    st<uint64_t>(arg, root_size + g_pool_extra);
    g_orig[kFrameworkInit](c);
    st<uint64_t>(arg, root_size);
    const uint64_t roots = kModuleBase + kRootHeaps;
    const uint64_t root = ld<int32_t>(roots) > 0 ? ld<uint64_t>(ld<uint64_t>(roots + 8)) : 0;
    if (!guest_ptr(root) || !g_exp_heap_create || !g_safe_string_vtable) {
        log("game: no root heap for the effect textures' pool; the game's own");
        return;
    }
    // sead::ExpHeap::create(size, name, parent, alignment, direction, enable lock): from the root's end (reverse).
    const CPU saved = c;
    c.x[0] = g_pool_extra - (2ull << 20);  // (the heap's own block header within what was added)
    c.x[31] = guest_name(c.x[31], "EffectTexturePool", c.x[1]);
    c.x[2] = root;
    c.x[3] = 0x1000;
    c.x[4] = uint64_t(uint32_t(-1));
    c.x[5] = 1;
    guest_call(c, g_exp_heap_create);
    g_pool_heap = c.x[0];
    c = saved;
    if (g_pool_heap)
        log("game: effect textures' heap of %llu MiB at %#llx", static_cast<unsigned long long>((g_pool_extra >> 20) - 2),
            static_cast<unsigned long long>(g_pool_heap));
    else
        log("game: the effect textures' heap could not be made; the game's own pool");
}

// agl::utl::DynamicTextureAllocator::initialize(contexts, size, debug size, heap, debug heap).
void hook_dta_initialize(CPU& c) {
    if (g_pool_heap && c.x[2] == kGameTexturePool) {
        log("game: effect textures' pool %llu MiB (the game's %llu MiB)", static_cast<unsigned long long>(g_pool_bytes >> 20),
            static_cast<unsigned long long>(c.x[2] >> 20));
        c.x[2] = g_pool_bytes;
        c.x[4] = g_pool_heap;
    }
    g_orig[kDtaInit](c);
}

// The plan for the frame buffers: the settings' scale, limited to what the pool was made for (or, when the pool
// could not be grown, to kMaxTexturePool's: the game's own behaviour otherwise). Said once when it is limited.
DisplayPlan display_plan(const Settings& s) {
    const uint64_t pool = g_pool_heap ? g_pool_bytes : kMaxTexturePool;
    const ScalePick k = pick_scale(s.display_aspect, s.picture_height, s.render_scale, s.whole_factor, pool, s.largest_image);
    const DisplayPlan plan = plan_display(s.display_aspect, k.scale);
    static bool said = false;
    if (!said) {
        said = true;
        const float base = s.picture_height ? float(s.picture_height) / float(kDockedHeight) : 1.0f;
        const DisplayPlan want = plan_display(s.display_aspect, base * k.asked);
        if (s.picture_height)
            log("game: internal resolution x%.2f of the picture's %u lines%s: %ux%u", double(k.factor),
                s.picture_height, s.whole_factor ? " (whole, for integer scaling)" : "", plan.width, plan.height);
        if (k.limited)
            log("game: internal resolution x%.2f limited to x%.2f at this aspect (%.4f): the effect textures' memory "
                "would need %llu MiB, %llu MiB there is; %ux%u, the graphics card's largest image side %u",
                double(k.asked), double(k.factor), double(s.display_aspect > 0.0f ? s.display_aspect : kAspect169),
                static_cast<unsigned long long>(texture_pool_for(want.width, want.height) >> 20),
                static_cast<unsigned long long>(pool >> 20), want.width, want.height, unsigned(s.largest_image));
    }
    return plan;
}

// sead::GameFrameworkNx::initializeGraphicsSystem(heap, virtual size): makes the display buffers (the NVN window's
// textures, which the frame buffer is copied into and the host shows) at the display size of the framework's
// CreateArg (copied to the framework at +0xa0; width and height at +0xb4, +0xb8, 1920x1080 from Application::init).
// They are widened to the display's shape first, so a wide frame buffer is not squeezed back into 16:9. The virtual
// size (the layouts' 1920x1080 canvas) stays.
constexpr uint64_t kFrameworkDisplaySize = 0xb4;
void hook_init_graphics(CPU& c) {
    Settings s;
    {
        std::lock_guard lk(g_settings_lock);
        s = g_settings;
    }
    g_display = display_plan(s);
    const uint64_t fw = c.x[0];
    if (guest_ptr(fw)) {
        g_framework = fw;
        const uint32_t w = ld<uint32_t>(fw + kFrameworkDisplaySize), h = ld<uint32_t>(fw + kFrameworkDisplaySize + 4);
        float wide = float(w);
        if (w == 1920 && h == 1080 && s.picture_height && (g_display.width != w || g_display.height != h)) {
            // Sized for the picture on the display: as large as the frame buffer, so the game's copy into them is
            // one to one and the presenter shrinks the whole picture to the display (by whole pixels when the
            // factor is whole), rather than the game's copy dropping three of every four pixels.
            st<uint32_t>(fw + kFrameworkDisplaySize, g_display.width);
            st<uint32_t>(fw + kFrameworkDisplaySize + 4, g_display.height);
            log("game: display buffers %ux%u, the frame buffer's (game's own %ux%u)", g_display.width, g_display.height,
                w, h);
        } else if (w == 1920 && h == 1080 && widen_display(wide, float(h), g_display)) {
            st<uint32_t>(fw + kFrameworkDisplaySize, uint32_t(wide));
            log("game: display buffers %ux%u for the display (game's own %ux%u)", uint32_t(wide), h, w, h);
        }
    }
    g_orig[kInitGraphics](c);
}

// al::initDrawInfo(draw info, resource, rectangle): a layout's perspective projection, from its extent on screen.
void hook_al_init_draw_info(CPU& c) {
    LayoutRect r;
    std::memcpy(&r, reinterpret_cast<const void*>(c.x[2]), sizeof r);
    if (!widen_layout_rect(r, hud_widen(g_display))) return g_orig[kAlInitDrawInfo](c);
    call_with_copy(c, kAlInitDrawInfo, 2, r);
}

// eui::SetupDrawInfoOrtho(draw info, size): an eui screen's ortho projection, centred on the origin.
void hook_eui_setup_ortho(CPU& c) {
    float size[2];
    std::memcpy(size, reinterpret_cast<const void*>(c.x[1]), sizeof size);
    if (!widen_layout_size(size[0], size[1], hud_widen(g_display))) return g_orig[kEuiSetupOrtho](c);
    call_with_copy(c, kEuiSetupOrtho, 1, size);
}

void hook_layout_calc(CPU& c) { layout_calc(c, kLayoutCalc); }
void hook_eui_layout_calc(CPU& c) { layout_calc(c, kEuiLayoutCalc); }

// agl::sdw::ShadowMap::setSize(size): the shadow map's square for the frame (al::ShadowDirector::movement gives the
// stage's own every step); its depth buffers come from agl's dynamic texture allocator at this size each frame.
void hook_shadow_set_size(CPU& c) {
    int32_t size[2];
    std::memcpy(size, reinterpret_cast<const void*>(c.x[1]), sizeof size);
    static int32_t logged = 0;
    if (size[0] != logged) {
        logged = size[0];
        log("game: shadow map %dx%d (x%d: %dx%d)", size[0], size[1], g_frame_settings.shadow_scale,
            shadow_size(size[0], g_frame_settings.shadow_scale), shadow_size(size[1], g_frame_settings.shadow_scale));
    }
    if (g_frame_settings.shadow_scale <= 1) return g_orig[kShadowSetSize](c);
    size[0] = shadow_size(size[0], g_frame_settings.shadow_scale);
    size[1] = shadow_size(size[1], g_frame_settings.shadow_scale);
    call_with_copy(c, kShadowSetSize, 1, size);
}

// al::GraphicsStressDirector::getBufferSizeX / Y (const): the size of the 3D scene's buffers. Its only caller is
// al::RenderVariables's constructor, which draws the scene at the smaller of the frame buffer and this. The game
// gives a quality level (its dynamic resolution) times 8 pixels, at most 1920x1080 docked (the byte at +0x948 set)
// and 1280x720 handheld, so a larger frame buffer only took the scene's 1080 lines and stretched them. The level is
// kept and measured against the frame buffer instead: the scene is as much larger as the frame buffer.
constexpr uint64_t kStressDocked = 0x948;
void stress_buffer_size(CPU& c, Hook slot, bool x) {
    const bool docked = guest_ptr(c.x[0]) && ld<uint8_t>(c.x[0] + kStressDocked) != 0;
    g_orig[slot](c);
    const DisplayPlan& fb = docked ? g_display : g_handheld;
    const uint32_t native = x ? (docked ? 1920u : 1280u) : (docked ? 1080u : 720u);
    const uint32_t frame = x ? fb.width : fb.height;
    const int32_t game = int32_t(uint32_t(c.x[0]));
    int32_t size = scene_buffer_size(game, native, frame);
    static const float ratio = fsr3_config().ratio;
    if (ratio > 1 && size > 0)
        size = std::min(size, std::max(8, int32_t(float(frame) / ratio) & ~7));
    if (size != game) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 4)
            log("game: 3D scene %s %d for the frame buffer's %u (game's %d of %u)", x ? "width" : "height", size, frame,
                game, native);
        c.x[0] = uint64_t(uint32_t(size));
    }
}
void hook_stress_buffer_x(CPU& c) { stress_buffer_size(c, kStressBufferX, true); }
void hook_stress_buffer_y(CPU& c) { stress_buffer_size(c, kStressBufferY, false); }

// al::RenderVariables::RenderVariables(info, kit, env, view, width, height, ...): al::ViewRenderer::drawView makes one
// for each view every frame, `width` x `height` its viewport, in the game's 1920x1080 screen (1280x720 handheld); the scene is drawn at
// the smaller of that and the stress director's size. A viewport of the whole screen is the frame buffer's size
// here, so the scene can follow the frame buffer (the mirror's views, of other sizes, stay).
void hook_render_variables(CPU& c) {
    const uint64_t variables = c.x[0];
    const uint32_t view = uint32_t(c.x[4]);
    const uint32_t w = uint32_t(c.x[5]), h = uint32_t(c.x[6]);
    const DisplayPlan* fb = w == 1920 && h == 1080 ? &g_display : w == 1280 && h == 720 ? &g_handheld : nullptr;
    if (fb && fb->width > w && fb->height > h) {
        c.x[5] = fb->width;
        c.x[6] = fb->height;
    }
    const uint32_t output_width = uint32_t(c.x[5]), output_height = uint32_t(c.x[6]);
    g_orig[kRenderVariables](c);
    if (g_scene_capture && fb && view < g_scene_views.size()) {
        // allocDepthBuffer saves the allocator's TextureData at +0x3c0.
        const uint64_t texture = ld<uint64_t>(variables + 0x3c0);
        auto& scene = g_scene_views[view].capture;
        scene.depth = guest_ptr(texture) ? texture + 0x58 : 0;
        scene.output_width = output_width;
        scene.output_height = output_height;
        if (view == 0 && scene.depth) g_scene_capture(scene, ScenePhase::depth);
    }
}

void hook_update_view_gpu(CPU& c) {
    const uint32_t view = uint32_t(c.x[1]);
    const uint64_t camera = c.x[2], projection = c.x[3];
    g_orig[kUpdateViewGpu](c);
    if (!g_scene_capture || view >= g_scene_views.size() || !guest_ptr(camera) || !guest_ptr(projection)) return;
    SceneView& s = g_scene_views[view];
    s = {};
    s.capture.view = view;
    std::memcpy(s.capture.camera.data(), reinterpret_cast<const void*>(camera + 8), sizeof s.capture.camera);
    s.projection = projection;
}

void hook_hdr_compose_draw(CPU& c) {
    const uint32_t view = uint32_t(c.x[1]);
    const uint64_t target = c.x[2];
    SceneCapture scene;
    if (g_scene_capture && view < g_scene_views.size() && guest_ptr(target)) {
        SceneView& s = g_scene_views[view];
        const uint64_t color = ld<uint64_t>(target + 0x20);
        if (s.projection && s.capture.depth && guest_ptr(color)) {
            scene = s.capture;
            scene.color = color + 0x58;  // the NVNtexture embedded in the first agl colour attachment
            std::memcpy(scene.projection.data(), reinterpret_cast<const void*>(s.projection + 0x0c),
                        sizeof scene.projection);
            scene.near_plane = ld<float>(s.projection + 0x98);
            scene.far_plane = ld<float>(s.projection + 0x9c);
            scene.fov_y = ld<float>(s.projection + 0xa0);
            s = {};
            g_scene_capture(scene, ScenePhase::begin_composite);
        }
    }
    g_orig[kHdrComposeDraw](c);
    if (scene.color) g_scene_capture(scene, ScenePhase::end_composite);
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
    g_display = display_plan(s);  // (as initializeGraphicsSystem had it)
    const uint32_t w = uint32_t(c.x[4]), h = uint32_t(c.x[5]);
    if (w == 1920 && h == 1080 && (g_display.width != w || g_display.height != h)) {
        c.x[4] = g_display.width;
        c.x[5] = g_display.height;
        log("game: frame buffer %ux%u for the display (game's own %ux%u), aspect %.4f", g_display.width,
            g_display.height, w, h, double(g_display.aspect));
    }
    // Sized for the picture on the display: the docked one's size, so the picture fills the display in either mode.
    const DisplayPlan handheld =
        s.picture_height ? g_display
                         : plan_display(s.display_aspect, float(g_display.height) / float(kDockedHeight), kHandheldHeight);
    g_handheld = handheld;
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
    const Perspective out = adjust_perspective(in, g_display, g_frame_settings.fov_scale, g_frame_settings.draw_distance);
    c.v[1].f32[0] = out.far_z;
    c.v[2].f32[0] = out.fovy;
    c.v[3].f32[0] = out.aspect;
    g_orig[kPerspectiveSet](c);
}

// kp::getRightStick(int port) -> sead::Vector2f in s0, s1: what turns the camera; the mouse adds to it.
void hook_get_right_stick(CPU& c) {
    g_orig[kGetRightStick](c);
    const auto& settings = g_frame_settings;
    if (g_stick_x == 0.0f && g_stick_y == 0.0f && settings.camera_stick_gain == 1.0f &&
        !settings.invert_camera_x && !settings.invert_camera_y) return;
    const float x = std::clamp(c.v[0].f32[0] * settings.camera_stick_gain + g_stick_x, -1.0f, 1.0f);
    const float y = std::clamp(c.v[1].f32[0] * settings.camera_stick_gain + g_stick_y, -1.0f, 1.0f);
    c.v[0].f32[0] = settings.invert_camera_x ? -x : x;
    c.v[1].f32[0] = settings.invert_camera_y ? -y : y;
}

// ---- samplers ----------------------------------------------------------------------------------------------------
// agl::driver::NVNMgr::registerSampler_(int slot, const NVNsampler*, unsigned key): the sampler's pool id, or -1 when
// the slot has users. It copies the sampler into the slot's entry, registers it with the sampler pool through NVN's
// procedure under the device's lock, appends the entry to the list (nx/game/samplers.h) and sorts the whole list
// with a shaker sort, in lifted code: a pass over the whole list (some 3,800 entries in the first level, 110
// registrations a frame). The override takes the same steps natively and puts the one entry it wrote in its place in
// the same stable order by bisection (samplers::place_entry), sorting the whole list only if that entry is not where
// its old key says. TOAD_SAMPLER_HOOK=off runs the game's own,
// =verify runs the game's own and checks each call against what the override would have done (and with
// TOAD_SAMPLER_CASES=<file> writes the lists sorted, for game_test); TOAD_SAMPLER_STATS=1 logs calls, list lengths
// and time per frame.

constexpr uint64_t kDeviceRef = 0x1068718;         // -> the pointer to the device (agl::driver::NVNDevice)
constexpr uint64_t kDeviceSamplerPool = 0x78;      // its NVNsamplerPool
constexpr uint64_t kDeviceLock = 0x198;            // its lock
constexpr uint64_t kRegisterSamplerProc = 0x106c798;  // -> nvnSamplerPoolRegisterSampler
constexpr uint64_t kLock = 0x568c20, kUnlock = 0x568c40;  // sead::CriticalSection::lock / unlock
constexpr uint64_t kReturnLock = 0x5acd84, kReturnRegister = 0x5acda4, kReturnUnlock = 0x5acff0;

enum class SamplerMode { Native, Game, Verify };
SamplerMode sampler_mode() {
    static const SamplerMode m = [] {
        const char* e = std::getenv("TOAD_SAMPLER_HOOK");
        const std::string_view v = e ? e : "";
        if (v == "off" || v == "0") return SamplerMode::Game;
        if (v == "verify") return SamplerMode::Verify;
        return SamplerMode::Native;
    }();
    return m;
}
bool sampler_stats() {
    static const bool on = [] {
        return qilin::rt::env_switch("TOAD_SAMPLER_STATS") || sampler_mode() == SamplerMode::Verify;
    }();
    return on;
}

// Per-frame counts (the game registers from its loading threads too: atomics), summed over 1024 frames.
struct SamplerStats {
    std::atomic<uint64_t> calls{0}, busy{0}, list{0}, list_max{0}, moved{0}, ns{0}, whole{0};
    std::atomic<uint64_t> checked{0}, mismatches{0};
    uint64_t frames = 0, calls_max = 0, last_calls = 0;
};
SamplerStats g_sampler_stats;

void samplers_frame() {
    if (!sampler_stats()) return;
    SamplerStats& s = g_sampler_stats;
    const uint64_t calls = s.calls.load(std::memory_order_relaxed);
    s.calls_max = std::max(s.calls_max, calls - s.last_calls);
    s.last_calls = calls;
    if (++s.frames % 1024) return;
    const double f = double(s.frames), n = double(std::max<uint64_t>(calls, 1));
    log("samplers: %llu frames: %.1f registrations a frame (max %llu), %.1f%% of slots taken, list %.0f long (max "
        "%llu), %.2f places moved a sort, %.1f us a frame (%.2f us a call)%s",
        static_cast<unsigned long long>(s.frames), double(calls) / f, static_cast<unsigned long long>(s.calls_max),
        100.0 * double(s.busy.load()) / n, double(s.list.load()) / n,
        static_cast<unsigned long long>(s.list_max.load()), double(s.moved.load()) / n,
        double(s.ns.load()) / f / 1000.0, double(s.ns.load()) / n / 1000.0,
        sampler_mode() == SamplerMode::Native ? " (override)" : sampler_mode() == SamplerMode::Game ? " (the game's)" : "");
    if (s.whole.load() != 0)
        log("samplers: %llu lists sorted whole (the entry written was not where its old key says)",
            static_cast<unsigned long long>(s.whole.load()));
    if (sampler_mode() == SamplerMode::Verify)
        log("samplers: %llu registrations checked against the game's own, %llu different",
            static_cast<unsigned long long>(s.checked.load()), static_cast<unsigned long long>(s.mismatches.load()));
}

void note_max(std::atomic<uint64_t>& m, uint64_t v) {
    uint64_t cur = m.load(std::memory_order_relaxed);
    while (v > cur && !m.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

uint16_t entry_key(uint64_t e) { return ld<uint16_t>(e + samplers::kKey); }

// The list in registerSampler_'s order after it wrote entry e: e placed by bisection, or the whole list sorted.
template <class Key>
size_t order_list(uint64_t* list, size_t n, uint64_t e, bool appended, uint16_t old_key, Key key) {
    const size_t moved = samplers::place_entry(list, n, e, appended, old_key, key);
    if (moved != SIZE_MAX) return moved;
    g_sampler_stats.whole.fetch_add(1, std::memory_order_relaxed);
    return samplers::sort_stable_by_key(list, n, key);
}

// The entry registerSampler_ writes for `slot` (the first when the slot is past the end, as the game's does).
uint64_t sampler_entry(uint64_t mgr, uint32_t slot) {
    const uint64_t entries = ld<uint64_t>(mgr + samplers::kEntries);
    return ld<uint32_t>(mgr + samplers::kSlots) > slot
               ? entries + uint64_t(int64_t(int32_t(slot)) * int64_t(samplers::kEntrySize))
               : entries;
}

void guest_call(CPU& c, uint64_t target, uint64_t x0, uint64_t ret) {
    c.x[0] = x0;
    c.x[30] = kModuleBase + ret;
    nx::call(c, target);
}

// registerSampler_, natively. `moved`: places the sort moved entries.
uint32_t register_sampler(CPU& c, size_t& moved) {
    using namespace samplers;
    const uint64_t mgr = c.x[0], sampler = c.x[2];
    const uint32_t slot = uint32_t(c.x[1]);
    const uint16_t key = uint16_t(c.x[3]);
    const uint64_t e = sampler_entry(mgr, slot);
    if (ld<uint16_t>(e + kUsers) != 0) return UINT32_MAX;
    const uint16_t old_key = entry_key(e);
    std::memcpy(reinterpret_cast<void*>(e), reinterpret_cast<const void*>(sampler), kSamplerSize);
    st<uint16_t>(e + kKey, key);
    const uint32_t id = uint32_t(ld<uint16_t>(mgr + kFirstId)) + slot;
    const uint64_t device = kModuleBase + kDeviceRef;
    const uint64_t lock = ld<uint64_t>(ld<uint64_t>(device)) + kDeviceLock;
    guest_call(c, kModuleBase + kLock, lock, kReturnLock);
    c.x[1] = id;
    c.x[2] = e;
    guest_call(c, ld<uint64_t>(ld<uint64_t>(kModuleBase + kRegisterSamplerProc)),
               ld<uint64_t>(ld<uint64_t>(device)) + kDeviceSamplerPool, kReturnRegister);
    st<uint16_t>(mgr + kInUse, uint16_t(ld<uint16_t>(mgr + kInUse) + 1));
    st<uint16_t>(e + kUsers, uint16_t(ld<uint16_t>(e + kUsers) + 1));
    uint8_t flags = ld<uint8_t>(e + kFlags);
    bool appended = false;
    if (!(flags & 1)) {
        const int32_t n = ld<int32_t>(mgr + kListLen);
        if (n < ld<int32_t>(mgr + kListCap)) {
            st<uint64_t>(ld<uint64_t>(mgr + kList) + uint64_t(int64_t(n)) * 8, e);
            st<int32_t>(mgr + kListLen, n + 1);
            flags = ld<uint8_t>(e + kFlags);
            appended = true;
        }
        st<uint8_t>(e + kFlags, uint8_t(flags | 1));  // (marked even when the list is full, as the game does)
    }
    const int32_t n = ld<int32_t>(mgr + kListLen);
    if (n >= 2) moved = order_list(reinterpret_cast<uint64_t*>(ld<uint64_t>(mgr + kList)), size_t(n), e, appended, old_key, entry_key);
    guest_call(c, kModuleBase + kUnlock, lock, kReturnUnlock);
    return id;
}

std::mutex g_cases_lock;
FILE* g_cases = nullptr;
uint64_t g_cases_bytes = 0;

// The game's own registerSampler_, checked against what register_sampler would leave: the id, the list's length and
// its order. (The list is the caller's to change: registerSampler holds the NVNMgr's lock around the call.)
void verify_register_sampler(CPU& c) {
    using namespace samplers;
    const uint64_t mgr = c.x[0];
    const uint32_t slot = uint32_t(c.x[1]);
    const uint16_t key = uint16_t(c.x[3]);
    const uint64_t e = sampler_entry(mgr, slot);
    const bool taken = ld<uint16_t>(e + kUsers) != 0;
    const int32_t n0 = ld<int32_t>(mgr + kListLen);
    const uint64_t* list = reinterpret_cast<const uint64_t*>(ld<uint64_t>(mgr + kList));
    std::vector<uint64_t> want(list, list + std::max(n0, 0));
    uint32_t want_id = UINT32_MAX;
    bool appended = false;
    if (!taken) {
        want_id = uint32_t(ld<uint16_t>(mgr + kFirstId)) + slot;
        appended = !(ld<uint8_t>(e + kFlags) & 1) && n0 < ld<int32_t>(mgr + kListCap);
        if (appended) want.push_back(e);
    }
    const uint16_t old_key = entry_key(e);
    const std::vector<uint64_t> before = want;  // what the sort is given
    auto key_of = [&](uint64_t p) { return p == e && !taken ? key : entry_key(p); };
    if (!taken && want.size() >= 2) order_list(want.data(), want.size(), e, appended, old_key, key_of);

    g_orig[kRegisterSampler](c);

    const int32_t n1 = ld<int32_t>(mgr + kListLen);
    list = reinterpret_cast<const uint64_t*>(ld<uint64_t>(mgr + kList));
    const bool same = uint32_t(c.x[0]) == want_id && n1 == int32_t(want.size()) &&
                      std::equal(want.begin(), want.end(), list) && (taken || entry_key(e) == key);
    g_sampler_stats.checked.fetch_add(1, std::memory_order_relaxed);
    if (!same && g_sampler_stats.mismatches.fetch_add(1, std::memory_order_relaxed) < 8)
        log("samplers: registerSampler_(slot %u, key %#x) differs: id %#x (want %#x), list of %d (want %zu)", slot,
            key, unsigned(c.x[0]), want_id, n1, want.size());

    static const char* path = std::getenv("TOAD_SAMPLER_CASES");
    static std::atomic<uint64_t> seen{0};
    // (Every 64th list: the file fills over the whole run, not during the loading alone.)
    if (!path || !*path || taken || before.size() < 2 || seen.fetch_add(1, std::memory_order_relaxed) % 64) return;
    {
        std::lock_guard lk(g_cases_lock);
        if (g_cases_bytes > (64u << 20)) return;
    }
    // A case: the keys given to the sort, then where each element of the game's result came from.
    std::string line = std::to_string(before.size());
    for (uint64_t p : before) line += ' ' + std::to_string(key_of(p));
    line += " :";
    for (int32_t i = 0; i < n1; ++i) {
        const auto at = std::find(before.begin(), before.end(), list[i]);
        line += ' ' + std::to_string(at - before.begin());
    }
    line += '\n';
    std::lock_guard lk(g_cases_lock);
    if (!g_cases) g_cases = std::fopen(path, "w");
    if (!g_cases || g_cases_bytes + line.size() > (64u << 20)) return;
    std::fwrite(line.data(), 1, line.size(), g_cases);
    std::fflush(g_cases);
    g_cases_bytes += line.size();
}

void hook_register_sampler(CPU& c) {
    if (!sampler_stats()) {
        if (sampler_mode() == SamplerMode::Game) return g_orig[kRegisterSampler](c);
        const uint64_t ret = c.x[30];
        size_t moved = 0;
        c.x[0] = register_sampler(c, moved);
        c.x[30] = ret;
        return;
    }
    SamplerStats& s = g_sampler_stats;
    const uint64_t t0 = steady_ns();
    const uint64_t mgr = c.x[0];
    const bool taken = ld<uint16_t>(sampler_entry(mgr, uint32_t(c.x[1])) + samplers::kUsers) != 0;
    size_t moved = 0;
    if (sampler_mode() == SamplerMode::Native) {
        const uint64_t ret = c.x[30];
        c.x[0] = register_sampler(c, moved);
        c.x[30] = ret;
    } else if (sampler_mode() == SamplerMode::Game) {
        g_orig[kRegisterSampler](c);
    } else {
        verify_register_sampler(c);
    }
    s.ns.fetch_add(steady_ns() - t0, std::memory_order_relaxed);
    s.calls.fetch_add(1, std::memory_order_relaxed);
    if (taken) s.busy.fetch_add(1, std::memory_order_relaxed);
    const uint64_t len = uint64_t(std::max(ld<int32_t>(mgr + samplers::kListLen), 0));
    s.list.fetch_add(len, std::memory_order_relaxed);
    note_max(s.list_max, len);
    s.moved.fetch_add(moved, std::memory_order_relaxed);
}

// kp::isGyroCursorAlwaysOn is `adrp x8, page; ldrb w0, [x8, #off]; ret`: its flag's address from those two
// instructions (gyro_cursor_flag_at), where the table says it is.
void install_gyro_cursor(const GameVersion& v, const LoadedModule& main_mod) {
    const HookSite* site = find_site(v, "gyroCursorAlwaysOn");
    if (!site) return;
    const Resolved res = resolve(*site, main_mod.base, &find_symbol);
    // (Read only where main is mapped: its code and the flag inside it.)
    const auto mapped = [&](uint64_t at, uint64_t bytes) {
        return at >= main_mod.base && at + bytes <= main_mod.base + main_mod.size;
    };
    if (!res.addr || !res.matches || !mapped(res.addr, 8)) return;
    const uint64_t flag = gyro_cursor_flag_at(res.addr, ld<uint32_t>(res.addr), ld<uint32_t>(res.addr + 4));
    g_gyro_cursor_flag = mapped(flag, 1) ? flag : 0;
    if (!g_gyro_cursor_flag) log("game: kp::isGyroCursorAlwaysOn is not the expected code: the pointer stays the game's");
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
    {"registerSampler", kRegisterSampler, &hook_register_sampler},
    {"initializeGraphicsSystem", kInitGraphics, &hook_init_graphics},
    {"shadowMapSetSize", kShadowSetSize, &hook_shadow_set_size},
    {"alInitDrawInfo", kAlInitDrawInfo, &hook_al_init_draw_info},
    {"euiSetupDrawInfoOrtho", kEuiSetupOrtho, &hook_eui_setup_ortho},
    {"ui2dLayoutCalculateImpl", kLayoutCalc, &hook_layout_calc},
    {"euiLayoutCalculateImpl", kEuiLayoutCalc, &hook_eui_layout_calc},
    {"frameworkInitialize", kFrameworkInit, &hook_framework_initialize},
    {"dynamicTextureAllocatorInit", kDtaInit, &hook_dta_initialize},
    {"bloomDraw", kBloomDraw, &hook_bloom_draw},
    {"stressBufferSizeX", kStressBufferX, &hook_stress_buffer_x},
    {"stressBufferSizeY", kStressBufferY, &hook_stress_buffer_y},
    {"renderVariablesCtor", kRenderVariables, &hook_render_variables},
    {"updateViewGpu", kUpdateViewGpu, &hook_update_view_gpu},
    {"hdrComposeDraw", kHdrComposeDraw, &hook_hdr_compose_draw},
};

}  // namespace

void set_scene_capture(SceneCaptureFn capture) { g_scene_capture = capture; }

void set_settings(const Settings& s) {
    std::lock_guard lk(g_settings_lock);
    if (s.mouse_camera != g_settings.mouse_camera) {
        const std::lock_guard mouse_lock(g_mouse_lock);
        g_mouse_enabled = s.mouse_camera;
        g_mouse_delta = {};
    }
    g_settings = s;
    pacing::set_frame_rate(s.frame_rate, s.fast_forward);  // the vsync event and the presents follow the cap
}

Settings settings() {
    std::lock_guard lk(g_settings_lock);
    return g_settings;
}

void add_mouse_motion(float dx, float dy) {
    const std::lock_guard lock(g_mouse_lock);
    if (!g_mouse_enabled) return;
    if (std::isfinite(dx)) g_mouse_delta[0] += dx;
    if (std::isfinite(dy)) g_mouse_delta[1] += dy;
}

void clear_mouse_motion() { take_mouse_motion(); }

void pause_frames(bool pause) {
    {
        const std::lock_guard lk(g_pause_lock);
        g_pause_frames.store(pause);
    }
    if (!pause) g_pause_changed.notify_all();
}

bool frames_parked() { return g_frames_parked.load(); }

void note_pointer_activity() { g_pointer_ns.store(std::max<uint64_t>(now_ns(), 1), std::memory_order_relaxed); }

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
    // The effect textures' pool (hook_set_memory_heap_size): main reaches the SDK's nn::os::SetMemoryHeapSize through
    // its import, so through the SDK's table. Only with both of the pool's engine sites in place.
    g_exp_heap_create = find_symbol("_ZN4sead7ExpHeap6createEmRKNS_14SafeStringBaseIcEEPNS_4HeapEiNS5_13HeapDirectionEb");
    g_safe_string_vtable = find_symbol("_ZTVN4sead14SafeStringBaseIcEE");
    if (g_orig[kFrameworkInit] && g_orig[kDtaInit] && g_exp_heap_create && g_safe_string_vtable) {
        const uint64_t at = find_symbol("_ZN2nn2os17SetMemoryHeapSizeEm");
        const LoadedModule* sdk = at ? module_at(at) : nullptr;
        if (sdk && sdk->info && sdk->table && at >= sdk->base + sdk->info->text &&
            at < sdk->base + sdk->info->text + sdk->info->text_size) {
            Fn& entry = sdk->table[(at - sdk->base - sdk->info->text) / 4];
            if (entry && entry != &hook_set_memory_heap_size) {
                g_set_memory_heap_size = entry;
                entry = &hook_set_memory_heap_size;
            }
        }
        if (!g_set_memory_heap_size) log("game: nn::os::SetMemoryHeapSize not found: the effect textures' pool stays the game's");
    }
    install_gyro_cursor(*r.version, *main_mod);
    install_start_stage(*main_mod);  // TOAD_START_STAGE only
    return r;
}

}  // namespace nx::game
