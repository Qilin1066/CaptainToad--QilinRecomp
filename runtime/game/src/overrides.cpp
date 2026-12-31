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
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nx/cpu.h>
#include <nx/fsr3_config.hpp>
#include <nx/module.h>
#include <nx/runtime.h>

#include "nx/game/native.h"
#include "nx/game/start_stage.h"
#include "nx/game/samplers.h"
#include "nx/game/szs.h"
#include "nx/game/view.h"
#include "nx/pacing/pacing.hpp"
#include "qilin/rt/options.hpp"
#include "widened_panes.hpp"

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
    kCalcBaseAngle,
    kSubjectiveUpdate,
    kPadHoldRightStick,
    kScreenFaderUpdate,
    kRegisterSampler,
    kInitGraphics,
    kShadowSetSize,
    kLayoutPosFromWorld,
    kLayoutPosFromWorldClamped,
    kLayoutPosFromWorldInfo,
    kLayoutPosFromWorldInfo3,
    kTouchLayoutPos,
    kLayoutDisplayWidth,
    kTouchEffectShow,
    kAlInitDrawInfo,
    kEuiSetupOrtho,
    kLayoutCalc,
    kEuiLayoutCalc,
    kLayoutDraw,
    kFrameworkInit,
    kDtaInit,
    kBloomDraw,
    kDofDraw,
    kEdgeDraw,
    kGodRayDraw,
    kLightStreakDraw,
    kVrOffscreen,
    kGpuMemAlloc,
    kRenderBufferCtor,
    kTextureInit,
    kStressBufferX,
    kStressBufferY,
    kRenderVariables,
    kUpdateViewGpu,
    kHdrComposeDraw,
    kModelCalc,
    kModelSwap,
    kUniformSwap,
    kVfxSwap,
    kSzsDecode,
    kSzsStream,
    kCreateWithOption,
    kVrDistortion,
    kHookCount,
};
std::array<Fn, kHookCount> g_orig{};
SceneCaptureFn g_scene_capture = nullptr;
ViewportFitFn g_viewport_fit = nullptr;
struct SceneView {
    SceneCapture capture;
    uint64_t projection = 0;
};
std::array<SceneView, 32> g_scene_views;
void samplers_frame();  // (the samplers section)
void native_frame();    // (with the installing)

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
// Whether the game draws for the goggles (VRDirector::sInstance's byte at +0x20, setEnabled's). Each eye's picture is a
// square the lenses are made for: the display's shape and the player's field of view have no place in it.
uint64_t g_vr_instance = 0, g_main_base = 0;
extern uint32_t g_vr_eye;  // one side of an eye's picture (hook_vr_offscreen)
bool in_vr() {
    const uint64_t director = g_vr_instance ? ld<uint64_t>(g_vr_instance) : 0;
    return director && !(director & 7) && ld<uint8_t>(director + 0x20);
}
float hud_widen_now() { return in_vr() ? 1.0f : hud_widen(g_display); }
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
constexpr uint64_t kCamProjection = 0x88 - kUpdaterCamera;  // (from the camera)
constexpr int kMaxViews = 8;

// What each 3D projection was last set to, as hook_perspective_set handed it on.
struct SetPerspective {
    uint64_t projection = 0;
    Perspective value{};
};
std::array<SetPerspective, kMaxViews * 2> g_perspectives{};
size_t g_next_perspective = 0;

struct CameraSlot {
    uint64_t cam = 0;
    bool valid = false, applied = false;
    LookAt prev{}, curr{};
    std::array<uint8_t, kCamEnd - kCamMatrix> saved{};
    // Its projection: the last two steps' field of view (0: never set through the hook), and how it was last set.
    Perspective lens{};
    float fovy_prev = 0.0f;
    bool lens_applied = false;
};
std::array<CameraSlot, kMaxViews> g_cams{};
// The game's logic steps so far. What a step left behind (a director, a kit) is followed only while it is the last
// step's: the step after may have ended the scene, and its memory is another's by then.
uint64_t g_model_step = 0;
uint64_t g_director = 0, g_director_step = 0;  // the director that updated last, and in which step
uint64_t g_kit = 0, g_kit_step = 0;            // the actor kit whose graphics were last prepared, and in which step
// Photo mode (set_photo).
std::atomic<bool> g_photo{false};
std::atomic<bool> g_photo_again{false};  // from the game's own camera
std::mutex g_photo_lock;
PhotoInput g_photo_input;                // (under g_photo_lock)
PhotoPose g_photo_pose;                  // the game thread's
uint64_t g_photo_ns = 0;
bool g_photo_frame = false;              // this frame is one of its
bool g_scene_cut = false;  // the last step's camera is another shot: the frame shows it as it is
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

void set_perspective(CPU& c, uint64_t projection, const Perspective& p) {
    const uint64_t x0 = c.x[0];
    c.x[0] = projection;
    c.v[0] = c.v[1] = c.v[2] = c.v[3] = V128{};
    c.v[0].f32[0] = p.near_z;
    c.v[1].f32[0] = p.far_z;
    c.v[2].f32[0] = p.fovy;
    c.v[3].f32[0] = p.aspect;
    g_orig[kPerspectiveSet](c);
    c.x[0] = x0;
}

// The game's own cameras back before it steps or reads them.
void cameras_restore(CPU& c) {
    for (CameraSlot& s : g_cams) {
        if (s.lens_applied) set_perspective(c, s.cam + kCamProjection, s.lens);
        s.lens_applied = false;
        if (!s.applied) continue;
        std::memcpy(reinterpret_cast<void*>(s.cam + kCamMatrix), s.saved.data(), s.saved.size());
        s.applied = false;
    }
}
void cameras_reset(CPU& c) {
    cameras_restore(c);
    g_cams = {};
}

// At the end of a logic step: the newest camera of each view becomes the one to interpolate towards.
void cameras_capture() {
    std::array<uint64_t, kMaxViews> cams{};
    const int n = g_director_step == g_model_step ? director_views(g_director, cams) : 0;
    for (int i = 0; i < kMaxViews; ++i) {
        CameraSlot& s = g_cams[size_t(i)];
        if (i >= n) {
            s = {};
            continue;
        }
        const LookAt now = read_camera(cams[size_t(i)]);
        const bool same = s.valid && s.cam == cams[size_t(i)];
        s.prev = same ? s.curr : now;
        const auto lens = std::ranges::find(g_perspectives, cams[size_t(i)] + kCamProjection, &SetPerspective::projection);
        const float before = same ? s.lens.fovy : 0.0f;
        s.lens = lens != g_perspectives.end() ? lens->value : Perspective{};
        s.fovy_prev = before > 0.0f ? before : s.lens.fovy;
        s.curr = now;
        s.cam = cams[size_t(i)];
        s.valid = true;
    }
}

void cameras_apply(CPU& c, float alpha) {
    g_scene_cut = false;
    if (alpha >= 0.999f) return;
    for (CameraSlot& s : g_cams) {
        if (!s.valid) continue;
        LookAt between;
        if (!lerp_camera(s.prev, s.curr, alpha, between)) {
            g_scene_cut = true;
            continue;
        }
        if (!s.applied) {
            std::memcpy(s.saved.data(), reinterpret_cast<const void*>(s.cam + kCamMatrix), s.saved.size());
            s.applied = true;
        }
        write_camera(s.cam, between);
        // A zoom goes between the steps too, or it moves 60 times a second in a picture that moves more often.
        if (const float fovy = lerp_fovy(s.fovy_prev, s.lens.fovy, alpha); fovy != s.lens.fovy && g_orig[kPerspectiveSet]) {
            Perspective lens = s.lens;
            lens.fovy = fovy;
            set_perspective(c, s.cam + kCamProjection, lens);
            s.lens_applied = true;
        } else if (s.lens_applied) {
            set_perspective(c, s.cam + kCamProjection, s.lens);
            s.lens_applied = false;
        }
    }
}

// Where the actor is that the scene's camera follows (al::CameraTargetHolder::getTopTarget, al::getTrans): the captain, or the
// middle of two players. False: none.
constexpr uint64_t kDirectorTargets = 0x30;                                      // al::CameraTargetHolder:
constexpr uint64_t kTargetsList = 0x08, kTargetsAverage = 0x38, kTargetsLeftOut = 0x40;  // (how many at +0)
constexpr uint64_t kAverageOne = 0x108, kActorPose = 0x48, kPoseTrans = 0x08;
bool camera_target(uint64_t director, Vec3& at) {
    const uint64_t targets = ld<uint64_t>(director + kDirectorTargets);
    if (!guest_ptr(targets) || ld<int32_t>(targets) <= 0) return false;
    uint64_t actor = 0;
    if (ld<uint64_t>(targets + kTargetsLeftOut)) {
        actor = ld<uint64_t>(targets + kTargetsAverage);
        if (!guest_ptr(actor) || !ld<uint8_t>(actor + kAverageOne)) return false;
    } else if (const uint64_t list = ld<uint64_t>(targets + kTargetsList); guest_ptr(list)) {
        actor = ld<uint64_t>(list);
    }
    if (!guest_ptr(actor)) return false;
    const uint64_t pose = ld<uint64_t>(actor + kActorPose);
    if (!guest_ptr(pose)) return false;
    std::memcpy(&at, reinterpret_cast<const void*>(pose + kPoseTrans), sizeof at);
    return true;
}

// The scene's own view (the first: the others are parts of the game's picture) as the player has it. The game's camera is in
// place: cameras_restore put it back. False: no scene.
bool photo_apply() {
    std::array<uint64_t, kMaxViews> cams{};
    if (g_director_step != g_model_step || !g_kit || g_kit_step != g_model_step || !director_views(g_director, cams)) return false;
    if (g_photo_again.exchange(false)) g_photo_pose = {}, g_photo_ns = 0;
    PhotoInput in;
    {
        const std::lock_guard lk(g_photo_lock);
        in = g_photo_input;
    }
    const uint64_t now = now_ns();
    if (g_photo_ns && now > g_photo_ns) g_photo_pose = photo_moved(g_photo_pose, in, float(double(now - g_photo_ns) * 1e-9));
    g_photo_ns = now;
    LookAt seen;
    const LookAt own = read_camera(cams[0]);
    Vec3 captain;
    const Vec3 pivot = photo_pivot(own, camera_target(g_director, captain) ? &captain : nullptr);
    if (!photo_camera(own, pivot, g_photo_pose, seen)) return false;
    CameraSlot& s = g_cams[0];
    if (s.cam != cams[0]) s = {}, s.cam = cams[0];
    std::memcpy(s.saved.data(), reinterpret_cast<const void*>(s.cam + kCamMatrix), s.saved.size());
    s.applied = true;
    write_camera(s.cam, seen);
    return true;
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

// nn::vfx::System::SwapBuffer: the effects' drawing takes the constants of each view, and its strips' vertices, from a
// buffer of 512 KiB, one of three; the next is begun once a step (al::EffectSystem::preprocess). Frames that only draw
// use up the same one: once it is full the view is left out without a word, and the effects are drawn with an old one
// (photo mode, after a second or so). So such a frame begins the next as well.
struct EffectBuffer {
    uint64_t system = 0, step = 0;
};
std::mutex g_effect_buffers_lock;  // (turned on another of the game's threads)
std::vector<EffectBuffer> g_effect_buffers;
void effect_buffers_turn(CPU& c) {
    std::vector<EffectBuffer> systems;
    {
        const std::lock_guard lk(g_effect_buffers_lock);
        std::erase_if(g_effect_buffers, [](const EffectBuffer& b) { return b.step != g_model_step; });
        systems = g_effect_buffers;
    }
    const uint64_t x0 = c.x[0];
    for (const EffectBuffer& b : systems) {
        c.x[0] = b.system;
        g_orig[kVfxSwap](c);
    }
    c.x[0] = x0;
}

// The view constants the GPU reads come from the cameras when the kit prepares its graphics
// (al::LiveActorKit::preDrawGraphics, which the scene's control does once per step); a frame that only draws is
// prepared too, with the cameras between steps when interpolating. Not a step: the auto exposure's swap is kept.
// (A last step that prepared nothing, between two scenes say, has nothing to prepare again.)
void redo_pre_draw(CPU& c) {
    if (!g_kit || g_kit_step != g_model_step || !g_orig[kKitPreDrawGraphics]) return;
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

// ---- models between steps ---------------------------------------------------------------------------------------
// alModelCafe (1.3.0): +0x18 its al::SimpleModelG3D, +0x70 the view matrix it is drawn with. SimpleModelG3D: +0x08 its
// nn::g3d::ModelObj (+0x38 the SkeletonObj: world matrices +0x20, bone count +0x50), +0x38 which half of its buffers
// the draw reads (an int of its own), +0x40 how many halves. alModelCafe::update turns to the next half once a step
// and alModelCafe::calc fills it (updateGPUBuffer: billboards, bones, shapes, materials).
//
// With models interpolated, every model calculated in the last step is kept with its bones of the last two, and each
// drawn frame fills a half with the bones between them. The renderer reads a frame's half when it replays the frame, so
// a frame never writes the half of the frame before it. The bones in the skeleton are the game's again right after.
constexpr uint64_t kCafeModel = 0x18, kCafeView = 0x70;
constexpr uint64_t kModelObj = 0x08, kModelHalf = 0x38, kModelHalves = 0x40;
constexpr uint64_t kObjSkeleton = 0x38, kSkeletonWorld = 0x20, kSkeletonBones = 0x50;

struct ModelBones {
    uint64_t model = 0, obj = 0, skeleton = 0;
    Bone* world = nullptr;
    uint64_t step = 0;           // the step that calculated it last
    std::vector<Bone> prev, curr;
    bool two = false;            // `prev` is the step before's
    bool between = false;        // its half holds bones between steps
    int32_t drawn_half = -1;     // the half the last frame filled here
};
std::mutex g_models_lock;  // (models are calculated on the game thread, but nothing says all of them always are)
std::unordered_map<uint64_t, ModelBones> g_models;  // by alModelCafe
Fn g_update_gpu_buffer = nullptr;  // al::SimpleModelG3D::updateGPUBuffer

struct ModelAt {
    uint64_t model = 0, obj = 0, skeleton = 0;
    Bone* world = nullptr;
    size_t count = 0;
};
ModelAt model_at(uint64_t cafe) {
    ModelAt m;
    m.model = guest_ptr(cafe) ? ld<uint64_t>(cafe + kCafeModel) : 0;
    m.obj = guest_ptr(m.model) ? ld<uint64_t>(m.model + kModelObj) : 0;
    m.skeleton = guest_ptr(m.obj) ? ld<uint64_t>(m.obj + kObjSkeleton) : 0;
    if (!guest_ptr(m.skeleton)) return m;
    const uint64_t world = ld<uint64_t>(m.skeleton + kSkeletonWorld);
    if (!guest_ptr(world)) return m;
    m.world = reinterpret_cast<Bone*>(world);
    m.count = ld<uint16_t>(m.skeleton + kSkeletonBones);
    return m;
}

// Whether a model kept from an earlier step is still there as it was. Each pointer is compared before it is followed:
// after a change of scene the memory holds something else, and a number read from it may point anywhere.
bool still_there(uint64_t cafe, const ModelBones& b) {
    return ld<uint64_t>(cafe + kCafeModel) == b.model && ld<uint64_t>(b.model + kModelObj) == b.obj &&
           ld<uint64_t>(b.obj + kObjSkeleton) == b.skeleton &&
           ld<uint64_t>(b.skeleton + kSkeletonWorld) == uint64_t(reinterpret_cast<uintptr_t>(b.world)) &&
           ld<uint16_t>(b.skeleton + kSkeletonBones) == b.curr.size() &&
           std::memcmp(b.world, b.curr.data(), b.curr.size() * sizeof(Bone)) == 0;
}

bool interpolating_models() { return interpolating() && g_frame_settings.interpolate_models && g_update_gpu_buffer; }

// The model's buffers filled from its skeleton as it is now, in the half the frame before this one doesn't use.
void fill_model(CPU& c, uint64_t cafe, ModelBones& b) {
    const uint64_t half_at = ld<uint64_t>(b.model + kModelHalf);
    const int32_t halves = ld<int32_t>(b.model + kModelHalves);
    if (!guest_ptr(half_at) || halves <= 0) return;
    int32_t half = ld<int32_t>(half_at);
    if (half == b.drawn_half && halves > 1) {  // (a step since the last frame has turned it already)
        half = (half + 1) % halves;
        st<int32_t>(half_at, half);
    }
    const uint64_t x0 = c.x[0], x1 = c.x[1];
    c.x[0] = b.model;
    c.x[1] = ld<uint64_t>(cafe + kCafeView);
    g_update_gpu_buffer(c);
    c.x[0] = x0;
    c.x[1] = x1;
    b.drawn_half = half;
}

// For the frame about to be prepared, after the cameras are placed.
void models_apply(CPU& c, float alpha) {
    const std::lock_guard lk(g_models_lock);
    std::vector<Bone> between;
    for (auto it = g_models.begin(); it != g_models.end();) {
        ModelBones& b = it->second;
        const bool stepped = b.step == g_model_step;  // (not calculated by the last step: hidden, clipped or gone)
        // Still the model it was, with the bones the step left: anything else is another scene's memory by now.
        if ((!stepped && !b.between) || !still_there(it->first, b)) {
            it = g_models.erase(it);
            continue;
        }
        between.resize(b.curr.size());
        const bool moved = std::memcmp(b.prev.data(), b.curr.data(), b.curr.size() * sizeof(Bone)) != 0;
        if (stepped && b.two && moved && alpha < 0.999f &&
            lerp_bones(b.prev.data(), b.curr.data(), b.curr.size(), alpha, between.data())) {
            std::memcpy(b.world, between.data(), between.size() * sizeof(Bone));
            fill_model(c, it->first, b);
            std::memcpy(b.world, b.curr.data(), b.curr.size() * sizeof(Bone));
            b.between = true;
        } else if (b.between) {  // it came to rest, jumped, or is left as it is: its last pose, once
            fill_model(c, it->first, b);
            b.between = false;
        } else {
            b.drawn_half = -1;  // drawn from the half the step filled
            if (const uint64_t half_at = ld<uint64_t>(b.model + kModelHalf); guest_ptr(half_at)) b.drawn_half = ld<int32_t>(half_at);
        }
        ++it;
    }
}

void models_reset(CPU& c) {
    models_apply(c, 1.0f);
    const std::lock_guard lk(g_models_lock);
    g_models.clear();
}

// alModelCafe::calc(base matrix, scale): the pose of this step.
void hook_model_calc(CPU& c) {
    const uint64_t cafe = c.x[0];
    g_orig[kModelCalc](c);
    if (!interpolating_models()) return;
    const ModelAt m = model_at(cafe);
    if (!m.world || m.count == 0) return;
    const std::lock_guard lk(g_models_lock);
    ModelBones& b = g_models[cafe];
    const bool known = b.model == m.model && b.skeleton == m.skeleton && b.curr.size() == m.count;
    if (!known) b = {};
    if (!known || b.step != g_model_step) {  // (calculated again in the same step: only its newest pose changes)
        b.two = known && b.step + 1 == g_model_step;
        std::swap(b.prev, b.curr);
        b.curr.resize(m.count);
        b.prev.resize(m.count);
    }
    std::memcpy(b.curr.data(), m.world, m.count * sizeof(Bone));
    b.model = m.model;
    b.obj = m.obj;
    b.skeleton = m.skeleton;
    b.world = m.world;
    b.step = g_model_step;
}

// ---- double buffers in a frame of several steps -----------------------------------------------------------------
// Each step turns the models' buffers and the uniform blocks its movement writes to their other half. Two steps in one
// frame (30 fps, catching up) turned them twice, back to the half the frame before is still drawn from, and wrote over
// it. So within a frame's steps each is turned once; the steps after it write the same half again. The effects' three
// (hook_vfx_swap) likewise: three steps came back to the same one.
std::atomic<bool> g_turn_once{false};  // (the uniform blocks may be turned on another of the game's threads)
std::mutex g_turned_lock;
std::unordered_set<uint64_t> g_turned;

void turn_once(CPU& c, Hook h) {
    if (g_turn_once) {
        const std::lock_guard lk(g_turned_lock);
        if (!g_turned.insert(c.x[0]).second) return;
    }
    g_orig[h](c);
}
void hook_model_swap(CPU& c) { turn_once(c, kModelSwap); }
void hook_uniform_swap(CPU& c) { turn_once(c, kUniformSwap); }
void hook_vfx_swap(CPU& c) {
    {
        const std::lock_guard lk(g_effect_buffers_lock);
        const auto known = std::ranges::find(g_effect_buffers, c.x[0], &EffectBuffer::system);
        if (known != g_effect_buffers.end()) known->step = g_model_step;
        else g_effect_buffers.push_back({c.x[0], g_model_step});
    }
    turn_once(c, kVfxSwap);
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
// its parent's list at +0x08 (the next at +0x10), its children's list at +0x20 (the first at +0x28), translation +0x30,
// scale +0x48, size +0x50, flags +0x58, at +0x5b its origins (bits 0-1 its own: 0 centre, 1 left, 2 right; the parent-
// relative one, bits 4-5, is the centre in every pane but some inside the buttons), and its name at +0xb0 (24 characters).
constexpr uint64_t kLayoutRoot = 0x18, kLayoutSize = 0x28;
constexpr uint64_t kPaneNext = 0x10, kPaneChildren = 0x20, kPaneFirst = 0x28, kPaneTrans = 0x30, kPaneScale = 0x48,
                   kPaneSize = 0x50, kPaneFlags = 0x58, kPaneBasePos = 0x5b, kPaneName = 0xb0;
constexpr uint8_t kPaneMoved = 0x10;  // its matrix, and its children's, are to be calculated again
constexpr int kMaxPaneDepth = 10, kMaxPanes = 4096;
constexpr float kWidenFrom = 1.01f;

// What a pane is, by its class (vtables of nn::ui2d and eui; an object points 16 bytes past its table's start).
PaneKind pane_kind(uint64_t pane) {
    switch (ld<uint64_t>(pane) - g_main_base - 0x10) {
    case 0x1054598: case 0x1061278: case 0x1061730: case 0x1061558: return PaneKind::picture;  // nn, eui: PictureEx, its kinds
    case 0x10542f8: case 0x1061470: case 0x1061648: case 0x1061368: return PaneKind::window;   // nn, eui: WindowEx, its kinds
    default: return PaneKind::other;
    }
}
std::string_view pane_name(uint64_t pane) {
    const char* at = reinterpret_cast<const char*>(pane + kPaneName);
    size_t n = 0;
    while (n < 24 && at[n]) ++n;
    return {at, n};
}

struct Moved {
    uint64_t addr;
    uint32_t was;
};
std::vector<Moved> g_moved;  // what is changed for this calculation only (translations, scales, texture coordinates), put back after it
template <class T>
void move_for_now(uint64_t at, T to) {
    static_assert(sizeof(T) == 4);
    g_moved.push_back({at, ld<uint32_t>(at)});
    st<T>(at, to);
}

// nn::ui2d::Picture: its material at +0xd8, its corners' places in the texture at +0xf0 (capacity, how many sets, at +8 the
// sets: four corners of two floats, left and right at the top, then at the bottom). nn::ui2d::Window: its frame's sizes at
// +0xda (four of 16 bits: left, right, top, bottom), its frames at +0x110 (16 bytes each, the material at +8).
// nn::ui2d::Material: how many textures at +0x10 (bits 0-1) and matrices (bits 2-3), at +0x18 the textures (16 bytes
// each; bits 0-1 what comes past the edge across, 0 the edge, 1 the texture again, 2 mirrored; bits 2-3 down), behind them the
// matrices (20 bytes each, the translation first). Calculate reads all but the bits for the edge, which the drawing reads.
constexpr uint64_t kPictureMaterial = 0xd8, kPictureCoordSets = 0xf1, kPictureCoords = 0xf8;
constexpr uint64_t kWindowFrame = 0xda, kWindowFrames = 0x110, kMaterialCounts = 0x10, kMaterialMemory = 0x18;
uint64_t material_memory(uint64_t material) {
    if (!guest_ptr(material) || !(ld<uint8_t>(material + kMaterialCounts) & 3)) return 0;
    const uint64_t memory = ld<uint64_t>(material + kMaterialMemory);
    return guest_ptr(memory) ? memory : 0;
}
bool picture_tiled(uint64_t picture) {
    const uint64_t memory = material_memory(ld<uint64_t>(picture + kPictureMaterial));
    return memory && (ld<uint8_t>(memory) & 3) == 1;
}
void show_more(uint64_t picture, const PaneAction& a) {
    const uint64_t material = ld<uint64_t>(picture + kPictureMaterial), memory = material_memory(material);
    const uint64_t coords = ld<uint64_t>(picture + kPictureCoords);
    if (!memory || !guest_ptr(coords) || ld<uint8_t>(picture + kPictureCoordSets) - 1u > 2u) return;
    if (a.mirror)
        for (uint64_t t = memory, end = memory + 16 * (ld<uint8_t>(material + kMaterialCounts) & 3); t < end; t += 16)
            st<uint8_t>(t, uint8_t((ld<uint8_t>(t) & ~3) | 2));
    for (uint64_t set = coords, end = coords + 32 * ld<uint8_t>(picture + kPictureCoordSets); set < end; set += 32) {
        float corner[8];
        std::memcpy(corner, reinterpret_cast<const void*>(set), sizeof corner);
        widen_corners(corner, a.shown);
        for (int i = 0; i < 8; ++i) move_for_now(set + 4 * uint64_t(i), corner[i]);
    }
}
// `more`: in the window's own units.
void widen_frame(uint64_t window, float more) {
    const uint64_t frames = ld<uint64_t>(window + kWindowFrames);
    const uint64_t material = guest_ptr(frames) ? ld<uint64_t>(frames + 8) : 0, memory = material_memory(material);
    const uint16_t left = ld<uint16_t>(window + kWindowFrame), right = ld<uint16_t>(window + kWindowFrame + 2);
    if (!(more >= 0.0f && more <= 65535.0f)) return;  // (a layout scaled to next to nothing asks for a frame without end)
    const uint32_t add = uint32_t(std::ceil(more));
    if (!memory || !left || !(ld<uint8_t>(material + kMaterialCounts) & 0xc) || left + add > 0xffff || right + add > 0xffff) return;
    move_for_now(window + kPaneSize, ld<float>(window + kPaneSize) + 2.0f * float(add));
    move_for_now(window + kWindowFrame, (left + add) | (right + add) << 16);
    // (The frame's texture is as wide as the frame was and lies from its outer edge: it stays at the inner one.)
    const uint64_t matrix = memory + 16 * (ld<uint8_t>(material + kMaterialCounts) & 3);
    move_for_now(matrix, ld<float>(matrix) - float(add) / float(left));
}
std::vector<uint64_t> g_logged_layouts;

struct LayoutWalk {
    float layout_w, layout_h, widen;
    HudPlace place;
    int panes = 0, widened = 0, shifted = 0;
};

WidenedPanes g_widened;
std::atomic<bool> g_hud_hidden{false};

// `x`: the parent's place on the layout's screen, `moved`: how far it is out of it now; `sx`, `sy`: its scale there.
void walk_panes(uint64_t pane, std::string_view parent, float x, float moved, float sx, float sy, int depth, LayoutWalk& lw) {
    const uint64_t head = pane + kPaneChildren;
    uint64_t node = ld<uint64_t>(pane + kPaneFirst);
    while (node != head && guest_ptr(node) && lw.panes++ < kMaxPanes) {
        const uint64_t child = node - 8;
        const float trans = ld<float>(child + kPaneTrans), scale_x = ld<float>(child + kPaneScale),
                    scale_y = ld<float>(child + kPaneScale + 4);
        float width = ld<float>(child + kPaneSize);
        const std::optional<float> was = g_widened.was(child, width);
        if (was) width = *was;
        PaneView v;
        v.parent = parent, v.name = pane_name(child), v.kind = pane_kind(child);
        v.x = x + trans * sx;
        v.moved = moved;
        v.width = width * std::fabs(scale_x * sx);
        v.height = ld<float>(child + kPaneSize + 4) * std::fabs(scale_y * sy);
        v.origin = ld<uint8_t>(child + kPaneBasePos) & 3;
        v.tiled = v.kind == PaneKind::picture && picture_tiled(child);
        const PaneAction a = plan_pane(v, lw.layout_w, lw.layout_h, lw.widen, lw.place);
        if (a.width != 1.0f && !was) {
            const float now = width * a.width;
            g_widened.remember(child, width, now, [](uint64_t p) { return ld<float>(p + kPaneSize); });
            st<float>(child + kPaneSize, now);
            ++lw.widened;
        }
        if (a.shown != 1.0f) show_more(child, a);
        if (a.frame > 0.0f && v.width > 0.0f) widen_frame(child, a.frame * width / v.width);
        if (a.scale != 1.0f) {
            move_for_now(child + kPaneScale, scale_x * a.scale);
            move_for_now(child + kPaneScale + 4, scale_y * a.scale);
        }
        if (a.move != 0.0f && sx != 0.0f) {
            move_for_now(child + kPaneTrans, trans + a.move / sx);
            ++lw.shifted;
        }
        if (a.descend && depth < kMaxPaneDepth) walk_panes(child, v.name, v.x, moved + (sx != 0.0f ? a.move : 0.0f), sx * scale_x, sy * scale_y, depth + 1, lw);
        node = ld<uint64_t>(child + kPaneNext);
    }
}

// ---- layouts between steps ---------------------------------------------------------------------------------------
// A layout is calculated as it is drawn (al::LayoutKeeper::draw: CalculateImpl, then Draw), from panes that only the
// steps move. What belongs to a thing in the scene (al::setLocalTrans on its root pane: a coin's number, a player's
// sign) therefore stood still between two steps while the picture moved under it. With interpolation each drawn frame
// has the root where the interpolated camera sees the thing: between its places at the last two steps. Not across a
// cut or a jump. The cursor belongs to the player's hand instead: it goes on from its newest place towards the next.
constexpr uint64_t kKeeperLayout = 0x10, kActorKeeper = 0xe0;
constexpr uint64_t kCursorTarget = 0x12c, kCursorPlaced = 0x139;  // TouchEffect: where it goes; whether it has a place
constexpr float kPlaceJump = 1.0f / 8.0f;                         // of the layout's width in one step

struct LayoutPlace {
    uint64_t layout = 0, step = 0;
    float prev[2]{}, curr[2]{};
};
struct CursorAim {
    uint64_t effect = 0, layout = 0, step = 0;
    float target[2]{}, moved0[2]{}, moved1[2]{};  // the target, and what the last two steps moved it by
    float asked_at[2]{};                          // the picture's place when the target was set
};
std::vector<LayoutPlace> g_places;
std::vector<CursorAim> g_aims;
uint64_t g_step_before = 0;  // the steps made before this frame's (or the last frame's that stepped)

void read2(uint64_t at, float (&v)[2]) { std::memcpy(v, reinterpret_cast<const void*>(at), sizeof v); }

// After TouchEffect::tryShowEffect: what the cursor points at in this step.
void cursor_aimed(uint64_t effect) {
    if (!interpolating()) return g_aims.clear();
    const uint64_t keeper = ld<uint64_t>(effect + kActorKeeper);
    const uint64_t layout = guest_ptr(keeper) ? ld<uint64_t>(keeper + kKeeperLayout) : 0;
    const uint64_t root = guest_ptr(layout) ? ld<uint64_t>(layout + kLayoutRoot) : 0;
    if (!guest_ptr(root)) return;
    std::erase_if(g_aims, [](const CursorAim& a) { return a.step + 2 < g_model_step; });
    auto a = std::ranges::find(g_aims, effect, &CursorAim::effect);
    float target[2];
    read2(effect + kCursorTarget, target);
    if (a == g_aims.end() || a->layout != layout || a->step + 1 < g_model_step) {
        if (a != g_aims.end()) g_aims.erase(a);
        g_aims.push_back({effect, layout, g_model_step, {target[0], target[1]}, {}, {}, {}});
        a = g_aims.end() - 1;
    } else if (a->step != g_model_step) {
        for (int k = 0; k < 2; ++k) a->moved0[k] = a->moved1[k], a->moved1[k] = target[k] - a->target[k], a->target[k] = target[k];
        a->step = g_model_step;
    }
    read2(root + kPaneTrans, a->asked_at);
}

// Where the frame has a layout whose root is at `at`; false: there.
bool layout_shown_at(uint64_t layout, float width, const float (&at)[2], float (&out)[2]) {
    if (const auto a = std::ranges::find(g_aims, layout, &CursorAim::layout); a != g_aims.end() && a->step == g_model_step) {
        if (!ld<uint8_t>(a->effect + kCursorPlaced) || !(g_plan.alpha < 0.999f)) return false;
        for (int k = 0; k < 2; ++k) {
            // (Its place for this step was calculated before the target was set: the target is the next step's already.)
            const bool ahead = at[k] == a->asked_at[k];
            const float next = ahead ? cursor_next(at[k], a->target[k], 0.0f, 0.0f)
                                     : cursor_next(at[k], a->target[k], a->moved0[k], a->moved1[k]);
            out[k] = std::lerp(at[k], next, g_plan.alpha);
        }
        return out[0] != at[0] || out[1] != at[1];
    }
    auto p = std::ranges::find(g_places, layout, &LayoutPlace::layout);
    if (p == g_places.end()) {
        g_places.push_back({layout, g_model_step, {at[0], at[1]}, {at[0], at[1]}});
        return false;
    }
    if (p->step != g_model_step) {
        // Drawn by the last frame that stepped, too? (Else it may have been away.) A frame of several steps saw only the last.
        const bool followed = p->step >= g_step_before;
        const float steps = float(g_model_step - p->step);
        for (int k = 0; k < 2; ++k) {
            p->prev[k] = followed ? at[k] - (at[k] - p->curr[k]) / steps : at[k];
            p->curr[k] = at[k];
        }
        p->step = g_model_step;
    } else if (p->curr[0] != at[0] || p->curr[1] != at[1]) {
        return false;  // (moved for this drawing alone)
    }
    return !g_scene_cut && lerp_place(p->prev, p->curr, g_plan.alpha, width * kPlaceJump, out);
}

// The layout's calculation, with its root where this frame shows it, for this calculation only.
void calc_placed(CPU& c, Hook h, uint64_t layout) {
    const uint64_t root = interpolating() && guest_ptr(layout) ? ld<uint64_t>(layout + kLayoutRoot) : 0;
    float at[2], shown[2];
    if (guest_ptr(root)) read2(root + kPaneTrans, at);
    if (!guest_ptr(root) || !layout_shown_at(layout, ld<float>(layout + kLayoutSize), at, shown)) return g_orig[h](c);
    std::memcpy(reinterpret_cast<void*>(root + kPaneTrans), shown, sizeof shown);
    st<uint8_t>(root + kPaneFlags, ld<uint8_t>(root + kPaneFlags) | kPaneMoved);
    g_orig[h](c);
    std::memcpy(reinterpret_cast<void*>(root + kPaneTrans), at, sizeof at);
    st<uint8_t>(root + kPaneFlags, ld<uint8_t>(root + kPaneFlags) | kPaneMoved);  // (the next one from its own place)
}

// Before a frame's steps: layouts not drawn for a second are forgotten (they may be gone).
void places_before_steps() {
    g_step_before = g_model_step;
    if (!interpolating()) g_places.clear(), g_aims.clear();
    else std::erase_if(g_places, [](const LayoutPlace& p) { return p.step + 60 < g_model_step; });
}

// nn::ui2d::Layout::CalculateImpl and eui::LayoutEx's (only ever called through the vtable): the panes' global
// matrices for the frame. On a wider screen what covers it widens and what belongs to its edges moves out, for this
// calculation only (the translations and scales go back after it, so the game and its animations never see them).
void layout_calc(CPU& c, Hook h) {
    const float widen = hud_widen_now();
    const uint64_t layout = c.x[0];
    if (widen <= kWidenFrom || !guest_ptr(layout)) return calc_placed(c, h, layout);
    const uint64_t root = ld<uint64_t>(layout + kLayoutRoot);
    LayoutWalk lw{ld<float>(layout + kLayoutSize), ld<float>(layout + kLayoutSize + 4), widen, g_frame_settings.hud};
    if (!guest_ptr(root) || lw.layout_h <= 0.0f || std::fabs(lw.layout_w / lw.layout_h - kAspect169) > 0.01f)
        return calc_placed(c, h, layout);
    g_moved.clear();
    walk_panes(root, "RootPane", 0.0f, 0.0f, 1.0f, 1.0f, 0, lw);
    // (All of it anew each time: a pane the game leaves alone would otherwise stay where the menu's last choice had it.)
    st<uint8_t>(root + kPaneFlags, ld<uint8_t>(root + kPaneFlags) | kPaneMoved);
    calc_placed(c, h, layout);
    for (auto it = g_moved.rbegin(); it != g_moved.rend(); ++it) st<uint32_t>(it->addr, it->was);
    // Each layout said once (the first 64): what its first calculation on the wide screen changed.
    if ((lw.widened || lw.shifted) && g_logged_layouts.size() < 64 &&
        std::find(g_logged_layouts.begin(), g_logged_layouts.end(), layout) == g_logged_layouts.end()) {
        g_logged_layouts.push_back(layout);
        log("game: layout %#llx (%gx%g) on a %.3fx wider screen: %d panes, %d widened, %d moved out",
            static_cast<unsigned long long>(layout), double(lw.layout_w), double(lw.layout_h), double(widen), lw.panes,
            lw.widened, lw.shifted);
    }
}

// ---- the overrides ---------------------------------------------------------------------------------------------

constexpr uint64_t kFrameworkDocked = 0x279;  // al::GameFrameworkNx: the docked frame buffer (+0x220), else +0x230
uint64_t g_framework = 0;  // the framework (initializeGraphicsSystem's)

// How many times the console's lines each view is drawn at (hook_render_variables; a mirror's or the goggles' picture
// has the console's), and the game's own lines from the stress director while a view is being set up.
std::array<std::atomic<float>, 32> g_view_lines{};  // (0: not set up yet)
thread_local uint32_t t_game_lines = 0;
float view_lines(uint32_t view) {
    const float lines = view < g_view_lines.size() ? g_view_lines[view].load(std::memory_order_relaxed) : 0.0f;
    return lines > 0 ? lines : 1.0f;
}

// agl::pfx::Bloom::draw_(context, view, arg, bool): the glow's mips and Gaussian passes take their working sizes, and so
// the distance between their samples, from the view's viewport scale (bloom+0x588: the per-view contexts, 0xc98 bytes
// each, the scale at +0xc50; bloom+0x580: how many). In a scene of more lines than the console's the same samples lie
// closer together on the screen and the glow shrinks, in one of fewer it grows: the scale is measured against the
// console's lines for the call, so the glow spreads as far as on the console.
constexpr uint64_t kBloomViews = 0x580, kBloomContexts = 0x588, kBloomContextSize = 0xc98, kBloomViewportScale = 0xc50;
void hook_bloom_draw(CPU& c) {
    const uint32_t view = uint32_t(c.x[2]);
    const float lines = view_lines(view);
    const uint64_t bloom = c.x[0];
    const uint64_t contexts = lines != 1.0f && guest_ptr(bloom) ? ld<uint64_t>(bloom + kBloomContexts) : 0;
    if (!guest_ptr(contexts)) return g_orig[kBloomDraw](c);
    const uint32_t views = ld<uint32_t>(bloom + kBloomViews);
    const uint64_t at = contexts + uint64_t(view < views ? view : 0) * kBloomContextSize + kBloomViewportScale;
    const float scale = ld<float>(at);
    st<float>(at, scale / lines);
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) log("game: the glow drawn as wide as on the console (%.2f times its lines here)", double(lines));
    g_orig[kBloomDraw](c);
    st<float>(at, scale);
}

// agl::pfx::DepthOfField::draw(context, view, buffer, depth, bool, near, far): the blur's width is a level of a chain of
// halved pictures, "Blur level" at +0x238 of the view's parameters (dof+0x5b8: their array, +0x5b0: how many, +0x18: the
// mask a view's number goes through; past the end the first). The level that is as wide on the screen, for the call.
constexpr uint64_t kDofMask = 0x18, kDofCount = 0x5b0, kDofParams = 0x5b8, kDofLevel = 0x238;
constexpr uint64_t kDofOn = 0x38, kDofIndirect = 0x118, kDofIndirectTexture = 0x540;
void hook_dof_draw(CPU& c) {
    const uint32_t view = uint32_t(c.x[2]);
    const float lines = view_lines(view);
    const uint64_t dof = c.x[0];
    const uint64_t array = lines != 1.0f && guest_ptr(dof) ? ld<uint64_t>(dof + kDofParams) : 0;
    const uint32_t index = guest_ptr(array) ? view & ld<uint32_t>(dof + kDofMask) : 0;
    const uint64_t param = guest_ptr(array) ? ld<uint64_t>(array + 8ull * (index < ld<uint32_t>(dof + kDofCount) ? index : 0)) : 0;
    if (!guest_ptr(param)) return g_orig[kDofDraw](c);
    const float level = ld<float>(param + kDofLevel);
    const bool indirect = ld<uint8_t>(param + kDofIndirect) && ld<uint8_t>(param + kDofOn) && ld<uint64_t>(param + kDofIndirectTexture);
    st<float>(param + kDofLevel, dof_blur_level(level, lines, indirect));
    g_orig[kDofDraw](c);
    st<float>(param + kDofLevel, level);
}
// al::GodRayDirector::draw and al::LightStreakDirector::drawToRenderBuffer (this, view, ...): the rays' blur power
// ("uBlurPower", +0x248) and the streaks' length (+0x1a8) are steps in pixels of the view's picture, so both reached less
// far in more lines. The step is made as much longer for the call; as many samples as on the console lie along it.
template <Hook h, uint64_t kReach>
void hook_blur_reach(CPU& c) {
    const float lines = view_lines(uint32_t(c.x[1]));
    if (lines == 1.0f || !guest_ptr(c.x[0])) return g_orig[h](c);
    const uint64_t at = c.x[0] + kReach;
    const float reach = ld<float>(at);
    st<float>(at, reach * lines);
    g_orig[h](c);
    st<float>(at, reach);
}
// al::EdgeDrawer::draw(target, colour, normals (x3), depth (x4), mode, view (x6), near, far): the outline is where a pixel
// differs from its neighbours, one of the two pictures' own pixels away. It takes that distance from the sizes the
// pictures say they have (agl::TextureData: 16 bits each at +0x30 and +0x32; the texture itself is told by its handles),
// so for the call they say the console's, and the line is as wide on the screen as there.
void hook_edge_draw(CPU& c) {
    const float lines = view_lines(uint32_t(c.x[6]));
    if (lines == 1.0f || !guest_ptr(c.x[3]) || !guest_ptr(c.x[4])) return g_orig[kEdgeDraw](c);
    constexpr uint64_t kTextureData = 0x130;
    const uint64_t sp = c.x[31], at = (sp - 2 * kTextureData) & ~uint64_t(15);
    for (const int i : {0, 1}) {
        const uint64_t to = at + uint64_t(i) * kTextureData;
        std::memcpy(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(c.x[3 + i]), kTextureData);
        for (const uint64_t side : {0x30, 0x32})
            st<uint16_t>(to + side, uint16_t(std::clamp(std::lround(float(ld<uint16_t>(to + side)) / lines), 1l, 65535l)));
        c.x[3 + i] = to;
    }
    c.x[31] = at;
    g_orig[kEdgeDraw](c);
    c.x[31] = sp;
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
    // (By the picture before it, not by how much later than that a late start began it.)
    const uint64_t now = now_ns(), began = now - std::min(pacing::start_delay_ns(), now);
    if (g_photo.load() && in_vr()) g_photo.store(false);
    g_photo_frame = g_photo.load();
    if (g_photo_frame) {  // it stands: a frame that only draws, and no time to catch up with after
        g_step.reset();
        g_catch_up.reset();
        g_plan = {0, 1.0f};
    } else if (g_stepping) {
        const pacing::Step s = g_step.advance(began, pacing::step_config());
        g_plan = {s.ticks, s.alpha};
        g_catch_up.reset();
    } else {
        // At 60 a frame is a step; more only when the frames come slower than that (pacing::CatchUp), and never under a
        // replay.
        g_step.reset();
        g_plan = {};
        const pacing::StepConfig config = pacing::step_config();
        if (!config.fixed_time) g_plan.ticks = g_catch_up.advance(began, config.grid);
        if (g_plan.ticks > 1) {
            static bool said = false;
            if (!said) log("game: the frames come slower than 60 a second: several steps in one keep the game's speed");
            said = true;
        }
    }
    if (was_interpolating && !interpolating()) cameras_reset(c);
    samplers_frame();
    native_frame();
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

// The music's and the effects' volume. The game plays from two archives, each by a sound archive player of its own:
// SeData.bfsar by the sead::AudioMgr's, BgmData.bfsar (music and its jingles) by the sub-archive's (al::AudioSystem::
// initSystemInfo). Every sound of a player is multiplied by its nn::atk::SoundPlayer's volume (BasicSound::
// CalculateVolume), which this game never sets (1 since the constructor): so that is where the player's own goes.
constexpr uint64_t kSystemAudio = 0x20;        // GameSystem: its al::AudioSystem
constexpr uint64_t kAudioInfo = 0x38;          // al::AudioSystem: its AudioSystemInfo
constexpr uint64_t kInfoBgmPlayer = 0x40;      // al::AudioSystemInfo: [0] the AudioMgr, this the music's al::SeadAudioPlayer
constexpr uint64_t kMgrPlayer = 0x38;          // sead::AudioMgr: the al::SeadAudioPlayer of the effects
constexpr uint64_t kPlayerCount = 0x48;        // al::SeadAudioPlayer: how many SoundPlayers, and (its nn::atk::
constexpr uint64_t kPlayerTable = 8 + 0x48;    // SoundArchivePlayer at +8) where they are
constexpr uint64_t kSoundPlayerSize = 0x88, kSoundPlayerVolume = 0x4c;
constexpr int32_t kMostSoundPlayers = 256;     // (some twenty: a count beyond is something else's memory)
std::array<float, 2> g_sound_gains{1.0f, 1.0f};  // what they have now

bool set_player_gain(uint64_t player, float gain) {
    if (!guest_ptr(player)) return false;
    const int32_t count = ld<int32_t>(player + kPlayerCount);
    const uint64_t table = ld<uint64_t>(player + kPlayerTable);
    if (!guest_ptr(table) || count <= 0 || count > kMostSoundPlayers) return false;
    for (int32_t k = 0; k < count; ++k) st<float>(table + uint64_t(k) * kSoundPlayerSize + kSoundPlayerVolume, gain);
    return true;
}

void sound_volumes(uint64_t game_system) {
    const std::array<float, 2> want{g_frame_settings.music_gain, g_frame_settings.effects_gain};
    if (want == g_sound_gains) return;
    const uint64_t audio = guest_ptr(game_system) ? ld<uint64_t>(game_system + kSystemAudio) : 0;
    const uint64_t info = guest_ptr(audio) ? ld<uint64_t>(audio + kAudioInfo) : 0;
    const uint64_t mgr = guest_ptr(info) ? ld<uint64_t>(info) : 0;
    if (!guest_ptr(mgr)) return;  // (not set up yet: asked again at the next step)
    const uint64_t music = ld<uint64_t>(info + kInfoBgmPlayer), effects = ld<uint64_t>(mgr + kMgrPlayer);
    if (!guest_ptr(music) || !guest_ptr(effects)) return;
    // (Kept as done only once it is: the game may not have opened an archive yet.)
    if (!set_player_gain(effects, want[1]) || (music != effects && !set_player_gain(music, want[0]))) return;
    g_sound_gains = want;
}

// GameSystem::movement(): the game's whole logic step (pads, the sequence and its scene, audio, play time).
void hook_game_system_movement(CPU& c) {
    cameras_restore(c);
    ae_blends_restore();
    g_stick_x = g_stick_y = 0.0f;
    if (g_plan.ticks <= 0) {  // a frame that only draws
        // Prepared for its draw all the same, with or without interpolation: a draw takes per-frame textures from
        // agl's dynamic texture allocator, given back as the frames are prepared, so frames drawn unprepared use them
        // up (at 144 fps without interpolation the pool ran out in the first course and the game faulted).
        if (g_photo_frame) {
            if (!photo_apply()) g_photo.store(false);
        } else if (interpolating()) {
            cameras_apply(c, g_plan.alpha);
        }
        if (interpolating_models()) models_apply(c, g_plan.alpha);
        else if (!g_models.empty()) models_reset(c);
        redo_pre_draw(c);
        effect_buffers_turn(c);
        return;
    }
    const uint64_t self = c.x[0];
    // One preparation per drawn frame, after its last step (and with the cameras between steps when interpolating),
    // as on the console, where each step is drawn: see hook_kit_pre_draw.
    const bool interpolate = interpolating();
    g_defer_pre_draw = (interpolate && g_plan.alpha < 0.999f) || g_plan.ticks > 1;
    // The mouse's motion since the last frame that stepped is this frame's steps' in equal parts: the first one took it
    // all (what one step can turn is limited, the rest was lost: at 30 fps the mouse turned the camera about half as far).
    const auto [mouse_x, mouse_y] = take_mouse_motion();
    const double dx = mouse_x / g_plan.ticks, dy = mouse_y / g_plan.ticks;
    g_turn_once = g_plan.ticks > 1;
    places_before_steps();
    for (int t = 0; t < g_plan.ticks; ++t) {
        ++g_model_step;
        g_stick_x = g_stick_y = 0.0f;
        if (g_frame_settings.mouse_camera) mouse_to_stick(dx, dy, g_frame_settings.mouse_counts_full, g_stick_x, g_stick_y, 2.0);
        if (g_frame_settings.invert_camera_x) g_stick_x = -g_stick_x;
        if (g_frame_settings.invert_camera_y) g_stick_y = -g_stick_y;
        if (t > 0 && g_controller_mgr) {
            c.x[0] = g_controller_mgr;
            g_orig[kControllerMgrCalc](c);
        }
        c.x[0] = self;
        g_ae_stepped.clear();  // the draw's are the last step's (an earlier step's scene may be gone)
        g_deferred_kits.clear();
        g_orig[kGameSystemMovement](c);
        // Catch-up frames need the camera from the penultimate logic step, even though it was never drawn.
        if (interpolate && t + 2 == g_plan.ticks) cameras_capture();
    }
    g_turn_once = false;
    {
        const std::lock_guard lk(g_turned_lock);
        g_turned.clear();
    }
    sound_volumes(self);
    const bool deferred = g_defer_pre_draw;
    g_defer_pre_draw = false;
    ae_blends_for_steps(g_plan.ticks);
    // (Switched off: after the steps, which fill what they calculate themselves. Before them it was turned twice.)
    if (!g_models.empty() && !interpolating_models()) models_reset(c);
    if (interpolate) {
        cameras_capture();
        cameras_apply(c, g_plan.alpha);
        if (interpolating_models()) models_apply(c, g_plan.alpha);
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

// al::CameraPoseUpdater: its al::CameraShaker (+0x178), whose first int counts the frames of the shake at +8 (null: none)
// up to that one's length (+8 of it). CameraShaker::update moves the projection's middle by it, and the frame after the last
// puts it back and forgets the shake. Set to its last frame before it is looked at, a shake is over before it is seen, the
// middle back where it belongs. (In the goggles the game itself leaves shakes out.)
constexpr uint64_t kUpdaterShaker = 0x178, kShakerShake = 0x08, kShakeFrames = 0x08;
void shakes_end(uint64_t director) {
    std::array<uint64_t, kMaxViews> cams{};
    const int n = director_views(director, cams);
    for (int i = 0; i < n; ++i) {
        const uint64_t shaker = ld<uint64_t>(cams[size_t(i)] - kUpdaterCamera + kUpdaterShaker);
        const uint64_t shake = guest_ptr(shaker) ? ld<uint64_t>(shaker + kShakerShake) : 0;
        if (guest_ptr(shake)) st<int32_t>(shaker, std::max(ld<int32_t>(shaker), ld<int32_t>(shake + kShakeFrames)));
    }
}

// al::CameraDirector::update(): which director the scene steps (one per scene; a new one after a scene change).
void hook_camera_director_update(CPU& c) {
    if (c.x[0] != g_director) {
        cameras_reset(c);
        g_director = c.x[0];
    }
    g_director_step = g_model_step;
    if (!g_frame_settings.camera_shake) shakes_end(g_director);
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
    g_kit_step = g_model_step;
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
DisplayPlan plan_wanted(const Settings& s) {
    const float aspect = s.display_aspect > kAspect169 * 1.01f ? s.display_aspect * 1.03f : s.display_aspect;
    const ScalePick k = pick_scale(aspect, s.picture_height, s.render_scale, s.whole_factor, kMaxTexturePool, s.largest_image);
    return plan_display(aspect, k.scale);
}

// nn::os::SetMemoryHeapSize(size) -> Result. The SDK's own, reached through main's import (the SDK's table).
void hook_set_memory_heap_size(CPU& c) {
    const uint64_t asked = c.x[0];
    if (asked == kGameMemoryHeap && !g_pool_extra) {
        const Settings s = settings();
        const DisplayPlan plan = plan_wanted(s);
        const uint64_t pool = pool_with_shadows(plan.width, plan.height, s.shadow_scale);
        if (pool > kGameTexturePool) {
            g_pool_bytes = pool;
            g_pool_extra = (pool + pool_slack(pool) + vr_eyes_bytes(vr_eye_size(plan.height)) + 0x1FFFFF) & ~uint64_t(0x1FFFFF);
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

// The plan for the frame buffers: the settings' scale, limited to the pool there is (usable_pool). With the game's own
// pool it was planned as for the largest: a window that grew while the game loaded, or a heap refused, ended the game
// in a texture that couldn't be had. Said once when it is limited.
DisplayPlan display_plan(const Settings& s) {
    const uint64_t pool = usable_pool(g_pool_heap != 0, g_pool_bytes);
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
    if (!widen_layout_rect(r, hud_widen_now())) return g_orig[kAlInitDrawInfo](c);
    call_with_copy(c, kAlInitDrawInfo, 2, r);
}

// eui::SetupDrawInfoOrtho(draw info, size): an eui screen's ortho projection, centred on the origin.
void hook_eui_setup_ortho(CPU& c) {
    float size[2];
    std::memcpy(size, reinterpret_cast<const void*>(c.x[1]), sizeof size);
    if (!widen_layout_size(size[0], size[1], hud_widen_now())) return g_orig[kEuiSetupOrtho](c);
    call_with_copy(c, kEuiSetupOrtho, 1, size);
}

// Between the 3D picture and the layouts the game takes the layouts' 1280 units for the picture's whole width: a coin's
// number, a player's sign or a wipe's middle is put where the thing is at `x` of that width, a finger or the cursor the
// other way round. On a wider picture the layouts' units reach `hud_widen` times as far to either side, so without this
// what belongs to a thing at the side stood nearer to the middle than the thing, and a finger missed the buttons there.
template <Hook h>
void hook_layout_pos(CPU& c) {  // (x0: the position it writes)
    const uint64_t at = c.x[0];
    g_orig[h](c);
    if (const float widen = hud_widen_now(); widen != 1.0f && at) st<float>(at, ld<float>(at) * widen);
}
// TouchEffect::tryShowEffect(screen position or null, kind, held): the cursor's picture, and the marks under a finger.
void hook_touch_effect(CPU& c) {
    const float widen = hud_widen_now();
    const uint64_t effect = c.x[0];
    if (widen == 1.0f || !c.x[1]) {  // (null: it asks calcTouchLayoutPos)
        g_orig[kTouchEffectShow](c);
    } else {
        const float at[2] = {640.0f + (ld<float>(c.x[1]) - 640.0f) * widen, ld<float>(c.x[1] + 4)};
        call_with_copy(c, kTouchEffectShow, 1, at);
    }
    cursor_aimed(effect);
}
// al::getLayoutDisplayWidth: 1280. For those that mean the screen's edges in the layouts' units (the signs that stop at the
// edge for a player outside the picture, the effects drawn over the HUD), what the picture has of them.
void hook_layout_display_width(CPU& c) {
    struct Code { uint64_t start, size; };
    static constexpr Code kEdges[] = {{0xd5860, 516},    // PlayerIDIcon::control
                                      {0xca140, 980},    // GuideFrameOut::control
                                      {0x400130, 344},   // alEffectSystemFunction::drawEffect2D
                                      {0x407590, 260}};  // al::EffectLayoutDrawer::draw
    const uint64_t from = c.x[30] - g_main_base;
    g_orig[kLayoutDisplayWidth](c);
    const float widen = hud_widen_now();
    if (widen == 1.0f) return;
    for (const Code& e : kEdges)
        if (from - e.start < e.size) c.x[0] = uint32_t(std::lround(float(uint32_t(c.x[0])) * widen));
}

void hook_layout_calc(CPU& c) { layout_calc(c, kLayoutCalc); }
void hook_eui_layout_calc(CPU& c) { layout_calc(c, kEuiLayoutCalc); }

// agl::sdw::ShadowMap::setSize(size): the shadow map's square for the frame (al::ShadowDirector::movement gives the
// stage's own every step); its depth buffers come from agl's dynamic texture allocator at this size each frame.
// No larger than the pool has room for (made at the start, for the setting then) and the graphics card can make.
void hook_shadow_set_size(CPU& c) {
    int32_t size[2];
    std::memcpy(size, reinterpret_cast<const void*>(c.x[1]), sizeof size);
    const int scale = g_frame_settings.shadow_scale;
    int room = shadow_room(usable_pool(g_pool_heap != 0, g_pool_bytes), g_display.width, g_display.height);
    if (g_frame_settings.largest_image) room = int(std::min(uint32_t(room), g_frame_settings.largest_image));
    const int32_t asked = size[0];
    size[0] = shadow_size(size[0], scale, room);
    size[1] = shadow_size(size[1], scale, room);
    static int32_t logged = 0, logged_size = 0;
    if (asked != logged || size[0] != logged_size) {
        logged = asked, logged_size = size[0];
        log("game: shadow map %dx%d (x%d: %dx%d)", asked, asked, scale, size[0], size[1]);
    }
    if (scale <= 1) return g_orig[kShadowSetSize](c);
    call_with_copy(c, kShadowSetSize, 1, size);
}

// al::GraphicsStressDirector::getBufferSizeX / Y (const): the size of the 3D scene's buffers. Its only caller is
// al::RenderVariables's constructor, which draws the scene at the smaller of the frame buffer and this. The game
// gives a quality level (its dynamic resolution) times 8 pixels, at most 1920x1080 docked (the byte at +0x948 set)
// and 1280x720 handheld, so a larger frame buffer only took the scene's 1080 lines and stretched them. The level is
// kept and measured against the frame buffer instead: the scene is as much larger as the frame buffer, or smaller (an
// internal resolution under 100% drew the whole scene in 1080 lines all the same, and shrank it).
constexpr uint64_t kStressDocked = 0x948;
bool g_fewer_lines = false;  // an internal resolution under 100% was asked for at the start
std::atomic<float> g_scene_share{1.0f};  // set_scene_share
void stress_buffer_size(CPU& c, Hook slot, bool x) {
    const bool docked = guest_ptr(c.x[0]) && ld<uint8_t>(c.x[0] + kStressDocked) != 0;
    g_orig[slot](c);
    const DisplayPlan& fb = docked ? g_display : g_handheld;
    const uint32_t native = x ? (docked ? 1920u : 1280u) : (docked ? 1080u : 720u);
    const uint32_t frame = x ? fb.width : fb.height;
    const int32_t game = int32_t(uint32_t(c.x[0]));
    if (!x) t_game_lines = uint32_t(std::max(game, 0));
    int32_t size = scene_buffer_size(game, native, frame, g_fewer_lines);
    static const float ratio = fsr3_config().ratio;
    if (ratio > 1 && size > 0)
        size = std::min(size, std::max(8, int32_t(float(frame) / ratio) & ~7));
    // (The width is asked for first, then the height: both by one share. Not under FSR 3, whose history is of one size.)
    static thread_local float share = 1.0f;
    if (x) share = ratio > 1 ? 1.0f : g_scene_share.load(std::memory_order_relaxed);
    size = shared_size(size, share);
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
// here, side by side: a 2560x1080 one is only wider (the mirror's views, of other sizes, stay). The constructor only sizes
// its buffers by it.
void hook_render_variables(CPU& c) {
    const uint64_t variables = c.x[0];
    const uint32_t view = uint32_t(c.x[4]);
    const uint32_t w = uint32_t(c.x[5]), h = uint32_t(c.x[6]);
    const DisplayPlan* fb = w == 1920 && h == 1080 ? &g_display : w == 1280 && h == 720 ? &g_handheld : nullptr;
    if (fb) {
        c.x[5] = std::max(fb->width, w);
        c.x[6] = std::max(fb->height, h);
    }
    const uint32_t output_width = uint32_t(c.x[5]), output_height = uint32_t(c.x[6]);
    // The lines the console has the view in (0: a mirror's or the like, the same here): the screen's, or an eye's.
    const uint32_t console = fb ? h : g_vr_eye != kVrEye && w == g_vr_eye && h == g_vr_eye && in_vr() ? kVrEye : 0;
    t_game_lines = 0;
    g_orig[kRenderVariables](c);
    // (Its size, as the constructor left it: two ints at the start. Without the stress director the view's own.)
    if (view < g_view_lines.size())
        g_view_lines[view].store(console ? effect_lines(ld<uint32_t>(variables + 4), t_game_lines ? std::min(t_game_lines, console) : console) : 1.0f,
                                 std::memory_order_relaxed);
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
    g_fewer_lines = s.render_scale < 1.0f;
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
    const bool vr = in_vr();
    const Perspective out = adjust_perspective(in, vr ? DisplayPlan{} : g_display, vr ? 1.0f : g_frame_settings.fov_scale,
                                               g_frame_settings.draw_distance);
    c.v[1].f32[0] = out.far_z;
    c.v[2].f32[0] = out.fovy;
    c.v[3].f32[0] = out.aspect;
    auto kept = std::ranges::find(g_perspectives, c.x[0], &SetPerspective::projection);
    if (kept == g_perspectives.end()) kept = g_perspectives.begin() + ptrdiff_t(g_next_perspective++ % g_perspectives.size());
    *kept = {c.x[0], out};
    g_orig[kPerspectiveSet](c);
}

// ---- turning the camera ------------------------------------------------------------------------------------------
// Two cameras turn with the player's right stick (1.3.0): CameraPoserKinopioBrigade::calcBaseAngle, the courses' own,
// and CameraPoserSubjective::update, the view through the captain's eyes and from the mine cart. Both ask
// kp::isPadHoldCrossRightStick(port) first (the right stick's direction bits) and only then take kp::getRightStick(port).
//
// calcBaseAngle turns by the larger of the stick's two axes alone, by none within 0.3 of the middle, and by at most 1.5
// degrees a step (1 for the goggles). A mouse handed on as a stick so lost every slow motion and one of two directions,
// and a stick made less sensitive never passed 0.3 at 25 %. So with either the game gets a full stick to the side: what
// it does with it says whether the camera may be turned now, which way and how far, and the turn is then made here,
// by the stick's (with its sensitivity) and the mouse's own amounts, up and down within the game's limits.
constexpr uint64_t kPoserLow = 0xe8, kPoserHigh = 0xec, kPoserPitch = 0xf0, kPoserYaw = 0xf4, kPoserPitchBase = 0x100;
constexpr uint64_t kPoserReverse = 0x17d, kPoserFlags = 0x88, kFlagsCtrl = 0x18;  // the ctrl's second byte: up and down swapped
enum class CameraAsks : uint8_t { No, Turn, Look };
CameraAsks g_camera_asks = CameraAsks::No;  // which of the two is being updated
bool g_camera_probe = false;                // it was given a full stick to the side
float g_camera_x = 0, g_camera_y = 0;       // the stick's part of that turn

void hook_pad_hold_right_stick(CPU& c) {
    if (g_camera_asks != CameraAsks::No && (g_stick_x != 0 || g_stick_y != 0)) {
        c.x[0] = 1;
        return;
    }
    g_orig[kPadHoldRightStick](c);
}
// kp::getRightStick(int port) -> sead::Vector2f in s0, s1. (Others that ask, the course's opening and the hint for
// turning, get the stick alone: a mouse that moved ended the opening.)
void hook_get_right_stick(CPU& c) {
    g_orig[kGetRightStick](c);
    const auto& settings = g_frame_settings;
    if (settings.invert_camera_x) c.v[0].f32[0] = -c.v[0].f32[0];
    if (settings.invert_camera_y) c.v[1].f32[0] = -c.v[1].f32[0];
    if (g_camera_asks == CameraAsks::No) return;
    const float x = c.v[0].f32[0], y = c.v[1].f32[0], gain = settings.camera_stick_gain;
    const bool mouse = g_stick_x != 0 || g_stick_y != 0;
    if (!mouse && gain == 1.0f) return;
    if (g_camera_asks == CameraAsks::Look) {  // it turns by both axes, by any amount
        c.v[0].f32[0] = std::clamp(x * gain + g_stick_x, -1.0f, 1.0f);
        c.v[1].f32[0] = std::clamp(y * gain + g_stick_y, -1.0f, 1.0f);
        return;
    }
    const StickTurn turn = camera_stick_turn(x, y, gain);
    if (!mouse && !turn.any) return;
    g_camera_x = turn.x, g_camera_y = turn.y;
    g_camera_probe = true;
    c.v[0].f32[0] = 1.0f;
    c.v[1].f32[0] = 0.0f;
}
void hook_calc_base_angle(CPU& c) {
    const uint64_t poser = c.x[0];
    const float yaw = ld<float>(poser + kPoserYaw);
    g_camera_probe = false;
    g_camera_asks = CameraAsks::Turn;
    g_orig[kCalcBaseAngle](c);
    g_camera_asks = CameraAsks::No;
    if (!g_camera_probe) return;
    const float side = ld<float>(poser + kPoserYaw) - yaw;
    const float step = std::fabs(side);
    if (std::fabs(step - 1.5f) > 0.05f && std::fabs(step - 1.0f) > 0.05f) return;  // (not taken: a button turned it, or none may)
    const float most = step > 1.25f ? 2.0f : 1.0f;  // (the picture follows by 3 degrees a step, the goggles' by 1)
    st<float>(poser + kPoserYaw, yaw + side * std::clamp(g_camera_x + g_stick_x, -most, most));
    float up = std::clamp(g_camera_y + g_stick_y, -most, most) * -step;
    if (up == 0) return;
    const uint64_t flags = ld<uint64_t>(poser + kPoserFlags);
    const uint64_t ctrl = guest_ptr(flags) ? ld<uint64_t>(flags + kFlagsCtrl) : 0;
    if (ctrl && ld<uint8_t>(ctrl + 1)) up = -up;
    if (ld<uint8_t>(poser + kPoserReverse)) up = -up;
    st<float>(poser + kPoserPitch, camera_pitch(ld<float>(poser + kPoserPitch), up, ld<float>(poser + kPoserPitchBase),
                                                ld<float>(poser + kPoserLow), ld<float>(poser + kPoserHigh)));
}
void hook_subjective_update(CPU& c) {
    g_camera_asks = CameraAsks::Look;
    g_orig[kSubjectiveUpdate](c);
    g_camera_asks = CameraAsks::No;
}

// al::ScreenFader::update(): the black that closes over the picture when a try is lost, in 30 frames. It is the one count
// of the game's that is kept in a draw (al::ViewRenderer::drawView): by the frames, twice as fast at 120 a second and
// half as fast at 30. So it is made once for each step of the frame.
void hook_screen_fader_update(CPU& c) {
    const uint64_t fader = c.x[0];
    for (int t = 0; t < g_plan.ticks; ++t) {
        c.x[0] = fader;
        g_orig[kScreenFaderUpdate](c);
    }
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

// ---- packed files ------------------------------------------------------------------------------------------------
// The game's two decoders of its SZS files, natively (szs.h). TOAD_SZS_HOOK=off runs the game's own.
bool native_szs() {
    static const bool on = [] {
        const char* e = std::getenv("TOAD_SZS_HOOK");
        return !e || (std::strcmp(e, "off") != 0 && std::strcmp(e, "0") != 0);
    }();
    return on;
}

// Whether data at `from` lies where the unpacked bytes go: the decoder writes some bytes ahead, which would spoil it.
bool in_the_way(uint64_t from, uint64_t to, uint64_t size) { return from >= to && from < to + size; }

void hook_szs_decode(CPU& c) {
    const uint64_t to = c.x[0], from = c.x[1];
    if (!native_szs() || in_the_way(from, to, szs::unpacked_size(reinterpret_cast<const uint8_t*>(from))))
        return g_orig[kSzsDecode](c);
    c.x[0] = szs::decode(reinterpret_cast<uint8_t*>(to), reinterpret_cast<const uint8_t*>(from));
}

void hook_szs_stream(CPU& c) {
    auto& context = *reinterpret_cast<szs::Context*>(c.x[0]);
    if (!native_szs()) return g_orig[kSzsStream](c);
    uint64_t from = c.x[1];
    uint32_t size = uint32_t(c.x[2]);
    if (context.header) {  // the header is left to the game's own
        const uint32_t n = std::min<uint32_t>(size, context.header);
        const uint64_t at = c.x[0];
        c.x[2] = n;
        g_orig[kSzsStream](c);
        if (int32_t(c.x[0]) < 0 || context.header || n == size) return;
        c.x[0] = at;
        c.x[1] = from += n;
        c.x[2] = size -= n;
    }
    if (in_the_way(from, reinterpret_cast<uint64_t>(context.to), uint64_t(std::max(context.left, 0))))
        return g_orig[kSzsStream](c);
    c.x[0] = uint32_t(szs::stream(context, reinterpret_cast<const uint8_t*>(from), size));
}

// ---- shader archives ---------------------------------------------------------------------------------------------
// agl::ShaderProgramArchive::createWithOption(binaries, source, options, heap): makes the archive's programs and gives
// each stage of each of their variations its binary, by number. The binaries are a list in which each says how far away
// the next is, and the game walks it from the first for every one it wants: the longest wait of the start, most of it
// for memory. Here the way so far is kept. Otherwise the function as it is, step for step (its callees are the game's).
// TOAD_ARCHIVE_HOOK=off runs the game's own.
constexpr uint64_t kSetUpBinaries = 0x5fd660;    // agl::ResBinaryShaderArchive::setUp(bool)
constexpr uint64_t kNewArray = 0x530be0;         // operator new[](size, sead::Heap*, int alignment, nothrow)
constexpr uint64_t kNothrow = 0x1064bf0;         // -> std::nothrow
constexpr uint64_t kProgramCtor = 0x5b6170;      // agl::ShaderProgram::ShaderProgram()
constexpr uint64_t kProgramInit = 0x5b71b0;      // agl::ShaderProgram::initialize(ResBinaryShaderProgram, sead::Heap*)
constexpr uint64_t kNameOf = 0x10664a8;          // -> the function that gives the archive's name (an import)
constexpr uint64_t kGetShader = 0x5b8ff0;        // agl::ShaderProgram::getShader(ShaderType)
constexpr uint64_t kSetSource = 0x5f8a90;        // agl::ShaderProgramArchive::setResShaderArchive_
constexpr uint64_t kReserveSetUp = 0x5b8f60;     // agl::ShaderProgram::reserveSetUpAllVariation()
constexpr uint64_t kProgramBytes = 0x428;

void hook_create_with_option(CPU& c) {
    static const bool native = [] {
        const char* e = std::getenv("TOAD_ARCHIVE_HOOK");
        return !e || (std::strcmp(e, "off") != 0 && std::strcmp(e, "0") != 0);
    }();
    if (!native) return g_orig[kCreateWithOption](c);
    const uint64_t self = c.x[0], binaries = c.x[1], source = c.x[2], heap = c.x[4], ret = c.x[30];
    const auto main = [&](uint64_t function, uint64_t x0, uint64_t back) { guest_call(c, kModuleBase + function, x0, back); };
    st<uint64_t>(self + 0x28, binaries);
    st<uint16_t>(self + 0x7a, uint16_t((ld<uint16_t>(self + 0x7a) & ~1u) | (c.x[3] >> 2 & 1)));
    const auto programs_at = [&] {  // the archive's list of programs: its size, their number, then they
        const uint64_t archive = ld<uint64_t>(self + 0x28);
        const uint64_t at = archive + ld<uint32_t>(archive + 0x14) + 0x150;
        return at + ld<uint32_t>(at);
    };
    if (binaries) {
        c.x[1] = 1;
        main(kSetUpBinaries, self + 0x28, 0x5f84dc);
        if (const int32_t n = ld<int32_t>(programs_at() + 4); n >= 1) {
            c.x[1] = heap;
            c.x[2] = 8;
            c.x[3] = ld<uint64_t>(kModuleBase + kNothrow);
            main(kNewArray, uint64_t(n) * kProgramBytes + 8, 0x5f8540);
            if (const uint64_t made = c.x[0]) {
                st<uint64_t>(made, uint64_t(n));
                for (int32_t k = 0; k < n; ++k) main(kProgramCtor, made + 8 + uint64_t(k) * kProgramBytes, 0x5f8560);
                st<int32_t>(self + 0x38, n);
                st<uint64_t>(self + 0x40, made + 8);
            }
        }
        const uint64_t list = programs_at();
        const uint32_t count = ld<uint32_t>(list + 4);
        uint64_t program = list + 8;
        std::vector<uint64_t> found;  // the binaries passed so far, by number
        const auto binary = [&](uint32_t number) {
            if (found.empty()) {
                const uint64_t archive = ld<uint64_t>(self + 0x28);
                found.push_back(archive + ld<uint32_t>(archive + 0x14) + 0x158);
            }
            while (found.size() <= number) found.push_back(found.back() + uint64_t(int64_t(ld<int32_t>(found.back()))));
            return found[number];
        };
        for (uint32_t i = 0; i < count; ++i, program += uint64_t(int64_t(ld<int32_t>(program)))) {
            const uint64_t all = ld<uint64_t>(self + 0x40);
            const uint64_t made = i < ld<uint32_t>(self + 0x38) ? all + i * kProgramBytes : all;
            c.x[1] = program;
            c.x[2] = heap;
            main(kProgramInit, made, 0x5f85cc);
            guest_call(c, ld<uint64_t>(ld<uint64_t>(kModuleBase + kNameOf)), ld<uint64_t>(self + 0x28) + 0x120, 0x5f85e4);
            const uint64_t name = c.x[0];
            uint64_t parts = ld<uint64_t>(made + 8);  // its variations: the first apart, how many more, those
            int32_t more = ld<int32_t>(parts + 0x20);
            if (more < 0) continue;
            for (uint32_t k = 0;; ++k) {
                uint64_t variation = ld<uint64_t>(parts + 0x18);
                if (k) variation = ld<uint64_t>(parts + 0x28) + (uint32_t(more) > k - 1 ? (k - 1) * kProgramBytes : 0);
                st<uint64_t>(variation + 0x418, name);
                for (uint32_t type = 0; type < 4; ++type) {  // vertex, fragment, geometry, compute
                    c.x[1] = type;
                    main(kGetShader, variation, 0x5f8628);
                    const uint64_t shader = c.x[0];
                    uint32_t number = i;
                    if (!(ld<uint8_t>(ld<uint64_t>(self + 0x28) + 0xc) >> 3 & 1)) {
                        const uint32_t has = ld<uint32_t>(program + 8);
                        if (!(has >> type & 1)) continue;
                        number = ld<uint32_t>(program + 0xc) + (type == 3 ? k : (has & 4 ? 3 : 2) * k + type);
                    }
                    if (number == UINT32_MAX) continue;
                    const uint64_t at = binary(number);
                    st<uint64_t>(shader + 8, at + 0x10);  // (agl::Shader::setBinary)
                    const uint64_t kind = ld<uint32_t>(at + 8);
                    st<uint64_t>(shader + 0x18, (kind >> 20) | (kind >> 12 & 0xff) << 16 | (kind >> 6 & 0x3f) << 48 | (kind & 0x3f) << 56);
                }
                parts = ld<uint64_t>(made + 8);
                more = ld<int32_t>(parts + 0x20);
                if (int64_t(k) >= more) break;
            }
        }
    }
    c.x[1] = source;
    c.x[2] = heap;
    main(kSetSource, self, 0x5f8a2c);
    uint64_t made = ld<uint64_t>(self + 0x40);
    for (uint32_t n = ld<uint32_t>(self + 0x38); n; --n, made += kProgramBytes) {
        main(kReserveSetUp, made, 0x5f8a40);
        st<uint32_t>(self + 0x58, ld<uint32_t>(ld<uint64_t>(made + 8) + 0x20) + ld<uint32_t>(self + 0x58) + 1);
    }
    c.x[30] = ret;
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

// WipeStart's CloseEnd nerve: the card with the course's name stands. WipeStart::isCloseEnd() lets the course begin once
// the nerve's steps are 150 (210), and al's ProductStateStage only if it is loaded too; the nerve itself does nothing after
// its first step. So the count is set on. (Reached through the nerve's vtable alone: the table's entry is every call's.)
constexpr uint64_t kCardNerve = 0xfafa78, kCardNerveExecute = 0xf18a0;
constexpr uint64_t kNerveKeeperStep = 0x18;  // al::NerveKeeper, the nerve's argument
Fn g_card_stands = nullptr;
void hook_card_stands(CPU& c) {
    const uint64_t step = c.x[1] + kNerveKeeperStep;
    g_card_stands(c);
    if (!g_frame_settings.short_course_card) return;
    if (const int32_t now = ld<int32_t>(step); now >= kShortCardFrames && now < kCourseCardFrames) st<int32_t>(step, kCourseCardFrames);
}
struct OverrideSpec {
    const char* id;
    Hook slot;
    Fn fn;
};
// nn::ui2d::Layout::Draw, every layout's (only ever called through the vtable): nothing while the HUD is hidden. (Their
// matrices are no place for it: nn::ui2d works them out again only for panes that changed.)
void hook_layout_draw(CPU& c) {
    if (!g_hud_hidden.load(std::memory_order_relaxed) && !g_photo_frame) g_orig[kLayoutDraw](c);
}

// VRDirector::initializeOffscreenRender: the two eyes' pictures (agl::RenderBuffer at +0x2e0 and +0x2e8, their colour
// textures at +0x2f0 and +0x2f8), 680x680 by constants in its code, once at the start, after initAgl. The calls it makes
// get the size the internal resolution asks for instead, and the memory comes from the effect textures' heap, which was
// made larger by it (the scene's own buffers for an eye, a square smaller than the frame buffer, fit the pool). The view
// (the box at +0x2c0) is as large, and everything drawn for an eye goes by it.
thread_local uint32_t t_vr_eye = 0;  // while in it: the size (0: the game's)
uint32_t g_vr_eye = kVrEye;
void hook_vr_offscreen(CPU& c) {
    const uint64_t director = c.x[0];
    const uint32_t eye = g_pool_heap ? vr_eye_size(g_display.height) : kVrEye;
    t_vr_eye = eye == kVrEye ? 0 : eye;
    g_orig[kVrOffscreen](c);
    t_vr_eye = 0;
    if (eye == kVrEye) return;
    g_vr_eye = eye;
    st<float>(director + 0x2c8, float(eye));
    st<float>(director + 0x2cc, float(eye));
    log("game: the goggles' pictures %ux%u for each eye (the game's %ux%u)", eye, eye, kVrEye, kVrEye);
}
void hook_vr_buffer(CPU& c) {  // agl::RenderBuffer(size, x, y, width, height)
    if (!t_vr_eye) return g_orig[kRenderBufferCtor](c);
    const float size[2] = {float(t_vr_eye), float(t_vr_eye)};
    c.v[2].f32[0] = c.v[3].f32[0] = size[0];
    call_with_copy(c, kRenderBufferCtor, 1, size);
}
void hook_vr_texture(CPU& c) {  // agl::TextureData::initialize_(type, format, width, height, ...)
    if (t_vr_eye && uint32_t(c.x[3]) == kVrEye && uint32_t(c.x[4]) == kVrEye) c.x[3] = c.x[4] = t_vr_eye;
    g_orig[kTextureInit](c);
}
void hook_vr_memory(CPU& c) {  // agl's GPU memory (block, size, heap, alignment, attribute); its address at block+0x18
    if (!t_vr_eye) return g_orig[kGpuMemAlloc](c);
    const CPU asked = c;
    c.x[2] = g_pool_heap;
    g_orig[kGpuMemAlloc](c);
    if (ld<uint64_t>(asked.x[0] + 0x18)) return;
    c = asked;  // (no room there after all: the game's own heap)
    g_orig[kGpuMemAlloc](c);
}

// VRDirector::drawDistortion: the two eyes' pictures bent for the goggles' lenses, each to its half of a 1280x720 screen
// (constants). In a frame buffer of another size that is the largest 16:9 in its middle.
void hook_vr_distortion(CPU& c) {
    const float scale = float(g_handheld.height) / float(kHandheldHeight);
    const float side = (float(g_handheld.width) - 1280.0f * scale) / 2.0f;
    const bool fit = g_viewport_fit && g_handheld.height && (scale != 1.0f || side > 0.0f);
    if (fit) g_viewport_fit(scale, std::max(side, 0.0f));
    g_orig[kVrDistortion](c);
    if (fit) g_viewport_fit(1.0f, 0.0f);
}

constexpr OverrideSpec kOverrides[] = {
    {"procFrame", kProcFrame, &hook_proc_frame},
    {"gameSystemMovement", kGameSystemMovement, &hook_game_system_movement},
    {"controllerMgrCalc", kControllerMgrCalc, &hook_controller_calc},
    {"cameraDirectorUpdate", kCameraDirectorUpdate, &hook_camera_director_update},
    {"kitPreDrawGraphics", kKitPreDrawGraphics, &hook_kit_pre_draw},
    {"initAgl", kInitAgl, &hook_init_agl},
    {"perspectiveSet", kPerspectiveSet, &hook_perspective_set},
    {"getRightStick", kGetRightStick, &hook_get_right_stick},
    {"brigadeCalcBaseAngle", kCalcBaseAngle, &hook_calc_base_angle},
    {"subjectiveUpdate", kSubjectiveUpdate, &hook_subjective_update},
    {"padHoldRightStick", kPadHoldRightStick, &hook_pad_hold_right_stick},
    {"screenFaderUpdate", kScreenFaderUpdate, &hook_screen_fader_update},
    {"registerSampler", kRegisterSampler, &hook_register_sampler},
    {"initializeGraphicsSystem", kInitGraphics, &hook_init_graphics},
    {"shadowMapSetSize", kShadowSetSize, &hook_shadow_set_size},
    {"layoutPosFromWorld", kLayoutPosFromWorld, &hook_layout_pos<kLayoutPosFromWorld>},
    {"layoutPosFromWorldClamped", kLayoutPosFromWorldClamped, &hook_layout_pos<kLayoutPosFromWorldClamped>},
    {"layoutPosFromWorldInfo", kLayoutPosFromWorldInfo, &hook_layout_pos<kLayoutPosFromWorldInfo>},
    {"layoutPosFromWorldInfo3", kLayoutPosFromWorldInfo3, &hook_layout_pos<kLayoutPosFromWorldInfo3>},
    {"touchLayoutPos", kTouchLayoutPos, &hook_layout_pos<kTouchLayoutPos>},
    {"layoutDisplayWidth", kLayoutDisplayWidth, &hook_layout_display_width},
    {"touchEffectShow", kTouchEffectShow, &hook_touch_effect},
    {"alInitDrawInfo", kAlInitDrawInfo, &hook_al_init_draw_info},
    {"euiSetupDrawInfoOrtho", kEuiSetupOrtho, &hook_eui_setup_ortho},
    {"ui2dLayoutCalculateImpl", kLayoutCalc, &hook_layout_calc},
    {"euiLayoutCalculateImpl", kEuiLayoutCalc, &hook_eui_layout_calc},
    {"ui2dLayoutDraw", kLayoutDraw, &hook_layout_draw},
    {"frameworkInitialize", kFrameworkInit, &hook_framework_initialize},
    {"dynamicTextureAllocatorInit", kDtaInit, &hook_dta_initialize},
    {"bloomDraw", kBloomDraw, &hook_bloom_draw},
    {"pfxDofDraw", kDofDraw, &hook_dof_draw},
    {"edgeDrawerDraw", kEdgeDraw, &hook_edge_draw},
    {"godRayDraw", kGodRayDraw, &hook_blur_reach<kGodRayDraw, 0x248>},
    {"lightStreakDraw", kLightStreakDraw, &hook_blur_reach<kLightStreakDraw, 0x1a8>},
    {"vrOffscreen", kVrOffscreen, &hook_vr_offscreen},
    {"gpuMemAlloc", kGpuMemAlloc, &hook_vr_memory},
    {"renderBufferCtor", kRenderBufferCtor, &hook_vr_buffer},
    {"textureInitialize", kTextureInit, &hook_vr_texture},
    {"stressBufferSizeX", kStressBufferX, &hook_stress_buffer_x},
    {"stressBufferSizeY", kStressBufferY, &hook_stress_buffer_y},
    {"renderVariablesCtor", kRenderVariables, &hook_render_variables},
    {"updateViewGpu", kUpdateViewGpu, &hook_update_view_gpu},
    {"hdrComposeDraw", kHdrComposeDraw, &hook_hdr_compose_draw},
    {"modelCafeCalc", kModelCalc, &hook_model_calc},
    {"modelSwapBuffer", kModelSwap, &hook_model_swap},
    {"uniformBlockSwap", kUniformSwap, &hook_uniform_swap},
    {"vfxSwapBuffer", kVfxSwap, &hook_vfx_swap},
    {"createWithOption", kCreateWithOption, &hook_create_with_option},
    {"vrDrawDistortion", kVrDistortion, &hook_vr_distortion},
    {"szsDecode", kSzsDecode, &hook_szs_decode},
    {"szsStream", kSzsStream, &hook_szs_stream},
};

}  // namespace

namespace {

std::atomic<uint32_t> g_dead_options{0};  // a bit for each Option

// Without procFrame's hook a frame is a step of the game: paced at anything but 60 the game would run at another speed.
void pace(const Settings& s) {
    pacing::set_late_start(s.late_start);
    if (option_works(Option::frame_rate)) pacing::set_frame_rate(s.frame_rate, s.fast_forward, s.fast_speed);
    else pacing::set_frame_rate(pacing::kGuestHz, false, s.fast_speed);
}

void find_dead_options() {
    static constexpr std::pair<Option, Hook> kNeeds[] = {
        {Option::frame_rate, kProcFrame}, {Option::frame_rate, kGameSystemMovement}, {Option::frame_rate, kControllerMgrCalc},
        {Option::interpolation, kProcFrame}, {Option::interpolation, kGameSystemMovement}, {Option::interpolation, kCameraDirectorUpdate}, {Option::interpolation, kKitPreDrawGraphics},
        {Option::models, kProcFrame}, {Option::models, kModelCalc}, {Option::models, kModelSwap},
        {Option::hud, kInitAgl}, {Option::hud, kLayoutCalc}, {Option::hud, kEuiLayoutCalc},
        {Option::view, kPerspectiveSet},
        {Option::shadows, kShadowSetSize},
        {Option::camera, kGetRightStick},
        {Option::resolution, kInitGraphics}, {Option::resolution, kInitAgl},
        {Option::scene_size, kStressBufferX}, {Option::scene_size, kStressBufferY},
        {Option::scene_capture, kUpdateViewGpu}, {Option::scene_capture, kHdrComposeDraw}, {Option::scene_capture, kRenderVariables},
        {Option::hide_hud, kLayoutDraw},
        {Option::camera_shake, kCameraDirectorUpdate},
        {Option::photo, kProcFrame}, {Option::photo, kGameSystemMovement}, {Option::photo, kControllerMgrCalc},
        {Option::photo, kCameraDirectorUpdate}, {Option::photo, kKitPreDrawGraphics},
        {Option::sound, kGameSystemMovement},
    };
    uint32_t dead = 0;
    for (const auto& [option, hook] : kNeeds)
        if (!g_orig[size_t(hook)]) dead |= 1u << unsigned(option);
    if (!g_card_stands) dead |= 1u << unsigned(Option::course_card);
    g_dead_options.store(dead);
    if (!dead) return;
    log("game: settings without effect in this build of the game: %#x", unsigned(dead));
    const std::lock_guard lk(g_settings_lock);
    pace(g_settings);
}

}  // namespace

bool option_works(Option o) { return !(g_dead_options.load(std::memory_order_relaxed) >> unsigned(o) & 1u); }

void set_scene_capture(SceneCaptureFn capture) { g_scene_capture = capture; }
void set_viewport_fit(ViewportFitFn fit) { g_viewport_fit = fit; }

void set_texture_pool(uint64_t heap, uint64_t bytes) { g_pool_heap = heap, g_pool_bytes = bytes; }

void set_settings(const Settings& s) {
    std::lock_guard lk(g_settings_lock);
    if (s.mouse_camera != g_settings.mouse_camera) {
        const std::lock_guard mouse_lock(g_mouse_lock);
        g_mouse_enabled = s.mouse_camera;
        g_mouse_delta = {};
    }
    g_settings = s;
    pace(s);  // the vsync event and the presents follow the cap
}

void set_scene_share(float share) { g_scene_share.store(share, std::memory_order_relaxed); }
void set_fast_forward(bool on) {
    std::lock_guard lk(g_settings_lock);
    if (g_settings.fast_forward == on) return;
    g_settings.fast_forward = on;
    pace(g_settings);
}

void set_photo(bool on) {
    if (on && !option_works(Option::photo)) return;
    if (on && !g_photo.load()) {
        const std::lock_guard lk(g_photo_lock);
        g_photo_input = {};
        g_photo_again.store(true);
    }
    g_photo.store(on);
}
bool photo() { return g_photo.load(); }
void photo_input(const PhotoInput& in) {
    const std::lock_guard lk(g_photo_lock);
    g_photo_input = in;
}

void hide_hud(bool on) { g_hud_hidden.store(on, std::memory_order_relaxed); }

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

bool install_course_card(const LoadedModule& main_mod) {
    const auto mapped = [&](uint64_t at) { return at >= main_mod.base && at + 8 <= main_mod.base + main_mod.size; };
    if (!mapped(main_mod.base + kCardNerve)) return false;
    const uint64_t vtable = ld<uint64_t>(main_mod.base + kCardNerve);
    if (!mapped(vtable) || ld<uint64_t>(vtable) != main_mod.base + kCardNerveExecute) {
        log("game: the course card's nerve isn't where 1.3.0 has it: left alone");
        return false;
    }
    Fn& entry = main_mod.table[(kCardNerveExecute - main_mod.info->text) / 4];
    if (!entry) return false;
    if (entry == &hook_card_stands) return true;
    g_card_stands = entry;
    entry = &hook_card_stands;
    return true;
}

// nx/game/native.h: in place of the game's own where the code is the one they were written for.
static void install_native(const LoadedModule& main_mod) {
    const native::Mode mode = native::mode();
    if (mode == native::Mode::Off) {
        log("game: TOAD_NATIVE=off: the sensors' test is the game's own");
        return;
    }
    const auto functions = native::functions();
    for (size_t k = 0; k < functions.size(); ++k) {
        const native::Function& f = functions[k];
        const uint64_t at = main_mod.base + f.offset;
        if (at + 8 > main_mod.base + main_mod.size || ld<uint32_t>(at) != f.start[0] || ld<uint32_t>(at + 4) != f.start[1]) continue;
        Fn& entry = main_mod.table[(f.offset - main_mod.info->text) / 4];
        if (!entry || entry == f.fn || entry == f.check) continue;
        native::set_original(k, entry);
        entry = mode == native::Mode::Check ? f.check : f.fn;
    }
}

// TOAD_NATIVE=check: how it stands, every 1024 frames.
namespace {
void native_frame() {
    if (native::mode() != native::Mode::Check) return;
    static uint32_t frames = 0;
    if (++frames % 1024) return;
    const native::Checked n = native::checked();
    log("native: %llu calls checked against the game's own, %llu different", static_cast<unsigned long long>(n.calls),
        static_cast<unsigned long long>(n.different));
}
}  // namespace

static InstallReport install_all() {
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
    if (const HookSite* site = find_site(*r.version, "modelUpdateBuffer"); site && g_orig[kModelCalc])
        if (const Resolved res = resolve(*site, main_mod->base, &find_symbol); res.addr && res.matches)
            g_update_gpu_buffer = main_mod->table[(res.addr - main_mod->base - main_mod->info->text) / 4];
    install_gyro_cursor(*r.version, *main_mod);
    if (r.version->version == 196608) install_course_card(*main_mod);
    if (r.version->version == 196608) install_native(*main_mod);
    g_vr_instance = find_symbol("_ZN10VRDirector9sInstanceE");
    g_main_base = main_mod->base;
    install_start_stage(*main_mod);  // TOAD_START_STAGE only
    return r;
}

InstallReport install_hooks(Clock clock) {
    g_clock = clock;
    const InstallReport r = install_all();
    find_dead_options();
    return r;
}

}  // namespace nx::game
