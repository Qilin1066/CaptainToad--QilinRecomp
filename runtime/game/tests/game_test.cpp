// The engine hooks without the game: the 1.3.0 table's shape, the fixed step, camera interpolation, the display
// arithmetic, and the overrides installed into a made-up main module whose "game functions" are this test's.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nx/cpu.h>
#include <nx/module.h>
#include <nx/runtime.h>

#include "nx/game/hooks.h"
#include "nx/game/overrides.h"
#include "nx/game/pacing.h"
#include "nx/game/start_stage.h"
#include "nx/game/native.h"
#include "nx/game/samplers.h"
#include "nx/game/szs.h"
#include "nx/game/view.h"
#include "../src/widened_panes.hpp"

using namespace nx::game;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
static bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

// ---- the runtime core, made up ----------------------------------------------------------------------------------

namespace {
nx::ModuleInfo g_info{};
std::vector<nx::Fn> g_table;
nx::LoadedModule g_main{};
const GameVersion* g_v130 = nullptr;
constexpr uint64_t kTestStarControl = 0x13f8c0, kTestStageAppear = 0x2499f0, kTestStageControl = 0x24a220;
constexpr uint64_t kTestSceneIsGoal = 0x24bce0, kTestSetNerve = 0x361670, kTestPlayerPos = 0x371560, kTestSetTrans = 0x31f720;
bool g_test_stage_goal = false;
int g_test_stage_entries = 0, g_test_stage_wins = 0, g_test_star_moves = 0;
}  // namespace

namespace nx {
void log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}
alignas(8) uint8_t g_vr_director[0x28]{};  // VRDirector: for the goggles (+0x20)
uint64_t g_vr_instance_at = 0;
uint64_t find_symbol(const char* name) {
    if (g_test_stage_goal) {
        static constexpr std::pair<const char*, uint64_t> symbols[] = {
            {"_ZN8GoalItem7controlEv", kTestStarControl}, {"_ZN10StageScene6appearEv", kTestStageAppear},
            {"_ZN10StageScene7controlEv", kTestStageControl}, {"_ZNK10StageScene6isGoalEv", kTestSceneIsGoal},
            {"_ZN2al8setNerveEPNS_9IUseNerveEPKNS_5NerveE", kTestSetNerve},
            {"_ZN2al12getPlayerPosEPKNS_9LiveActorEi", kTestPlayerPos}, {"_ZN2al8setTransEPNS_9LiveActorERKN4sead7Vector3IfEE", kTestSetTrans},
        };
        for (const auto& [symbol, offset] : symbols)
            if (std::strcmp(name, symbol) == 0) return kModuleBase + offset;
    }
    if (!std::strcmp(name, "_ZN10VRDirector9sInstanceE")) return reinterpret_cast<uint64_t>(&g_vr_instance_at);
    if (!g_v130) return 0;
    for (const HookSite& s : g_v130->sites)
        if (std::strcmp(s.symbol, name) == 0) return kModuleBase + s.offset;
    return 0;
}
const LoadedModule* module_at(uint64_t addr) { return addr == kModuleBase ? &g_main : nullptr; }
void flush_log() {}
void call(CPU& c, uint64_t target) {
    if (g_test_stage_goal) {
        switch (target - kModuleBase) {
        case kTestSceneIsGoal: c.x[0] = 0; return;
        case kTestSetNerve: ++g_test_stage_wins; return;
        case kTestPlayerPos: c.x[0] = 0x8000; return;
        case kTestSetTrans: ++g_test_star_moves; return;
        }
    }
    std::fprintf(stderr, "FAIL: nx::call(%#llx)\n", static_cast<unsigned long long>(target));
    std::abort();
}
}  // namespace nx

// ---- a game in miniature ----------------------------------------------------------------------------------------
// The frame: procFrame_ -> ControllerMgr::calc, GameSystem::movement (-> CameraDirector::update, then the kit's
// preDrawGraphics), then "draw", which records the camera as it is then. Each step moves the camera 10 units in x.

namespace {
uint64_t off(const char* id) { return find_site(*g_v130, id)->offset; }
nx::Fn& entry(const char* id) { return g_table[off(id) / 4]; }
void call(const char* id, nx::CPU& c) { entry(id)(c); }

struct GuestCamera {  // sead::LookAtCamera's layout
    uint64_t vtable;
    float matrix[3][4];
    Vec3 pos, at, up;
};
struct GuestUpdater {
    uint8_t pad[0x28];
    GuestCamera cam;
    uint8_t between[0x178 - 0x28 - sizeof(GuestCamera)]{};
    struct GuestShaker* shaker = nullptr;
};
struct GuestShake {
    const char* name = "";
    int32_t frames = 0;
    float more[3]{};
};
struct GuestShaker {
    int32_t frame = 0;
    const GuestShake* shake = nullptr;
};
static_assert(offsetof(GuestUpdater, cam) == 0x28 && offsetof(GuestUpdater, shaker) == 0x178 && offsetof(GuestShake, frames) == 8 && offsetof(GuestCamera, pos) == 0x38 &&
              offsetof(GuestCamera, at) == 0x44 && offsetof(GuestCamera, up) == 0x50);
struct GuestDirector {
    const int32_t* views;
    GuestUpdater* const* updaters;
    void* more[4]{};
    struct GuestTargets* targets = nullptr;
};
struct GuestPose {
    void* vtable = nullptr;
    Vec3 trans{};
};
struct GuestActor {  // al::LiveActor, and al::CameraAverageTarget's own
    void* more[9]{};
    GuestPose* pose = nullptr;
    uint8_t rest[0x108 - 0x50]{};
    bool any = false;
};
struct GuestTargets {  // al::CameraTargetHolder
    int32_t count = 0, room = 32;
    GuestActor** list = nullptr;
    void* more[5]{};
    GuestActor* average = nullptr;
    void* left_out = nullptr;
};
static_assert(offsetof(GuestDirector, targets) == 0x30 && offsetof(GuestActor, pose) == 0x48 && offsetof(GuestActor, any) == 0x108 &&
              offsetof(GuestTargets, average) == 0x38 && offsetof(GuestTargets, left_out) == 0x40);

int32_t g_view_count = 1;
GuestUpdater g_updater{};
GuestUpdater* g_updater_list[1] = {&g_updater};
GuestDirector g_director{&g_view_count, g_updater_list};
// The kit's graphics, as far as agl::pfx::AutoExposure: kit +0x20 GraphicsSystemInfo, its +0x100 HdrCompose, whose
// +0xe20 is the AutoExposure (contexts: count +0x1d8, array +0x1e0, 0x1550 each; BlendRateUp +0x870). The context's
// swap is at +0x1540 (read, write, drawn); its two results are this test's own (the GPU's, in the game).
struct GuestAutoExposure {
    alignas(16) uint8_t kit[0x30]{};
    alignas(16) uint8_t info[0x110]{};
    alignas(16) uint8_t hdr[0xe20 + 0x900]{};
    alignas(16) uint8_t context[0x1550]{};
    float result[2]{};
    float target = 1.0f;
    template <class T>
    static T get(const uint8_t* b, size_t at) { T v; std::memcpy(&v, b + at, sizeof v); return v; }
    template <class T>
    static void put(uint8_t* b, size_t at, T v) { std::memcpy(b + at, &v, sizeof v); }
    uint8_t* ae() { return hdr + 0xe20; }
    void reset() {
        put<uint64_t>(kit, 0x20, reinterpret_cast<uint64_t>(info));
        put<uint64_t>(info, 0x100, reinterpret_cast<uint64_t>(hdr));
        put<int32_t>(ae(), 0x1d8, 1);
        put<uint64_t>(ae(), 0x1e0, reinterpret_cast<uint64_t>(context));
        put<int32_t>(context, 0x1540, 0);
        put<int32_t>(context, 0x1544, 1);
        put<uint8_t>(context, 0x1548, 0);
        result[0] = result[1] = 0.0f;
    }
    void movement() { put<float>(ae(), 0x870, 0.1f); }  // HdrCompose::movement, each step
    void calc() {  // AutoExposure::calc, from preDrawGraphics
        if (!get<uint8_t>(context, 0x1548)) return;
        const int32_t w = get<int32_t>(context, 0x1544);
        put<int32_t>(context, 0x1540, w);
        put<int32_t>(context, 0x1544, 1 - w);
        put<uint8_t>(context, 0x1548, 0);
    }
    float draw() {  // AutoExposure::draw: the GPU's blend, then marked drawn
        const float prev = result[get<int32_t>(context, 0x1540)];
        const float next = prev + (target - prev) * get<float>(ae(), 0x870);
        result[get<int32_t>(context, 0x1544)] = next;
        put<uint8_t>(context, 0x1548, 1);
        return next;
    }
};
GuestAutoExposure g_ae;
bool g_ae_reset = false;  // made new at the next step (a scene's start)
uint64_t g_kit_obj = reinterpret_cast<uint64_t>(g_ae.kit);
float drawn_exposure = 0.0f;

// The game's sound as far as its players' volumes: GameSystem +0x20 AudioSystem, its +0x38 the info ([0] the AudioMgr,
// whose +0x38 is the effects' player; +0x40 the music's), a player's count at +0x48 and its table at +0x50.
struct GuestSound {
    struct Player {
        uint64_t pad[9]{};
        int32_t count = 0;
        uint64_t table = 0;
        alignas(8) uint8_t players[3 * 0x88]{};
        float& volume(int k) { return *reinterpret_cast<float*>(players + k * 0x88 + 0x4c); }
        explicit Player(int n) : count(n), table(reinterpret_cast<uint64_t>(players)) { for (int k = 0; k < 3; ++k) volume(k) = 1.0f; }
    } effects{3}, music{2};
    uint64_t mgr[8]{}, info[9]{}, audio[8]{}, system[5]{};
    void ready() {
        mgr[7] = reinterpret_cast<uint64_t>(&effects);
        info[0] = reinterpret_cast<uint64_t>(mgr), info[8] = reinterpret_cast<uint64_t>(&music);
        audio[7] = reinterpret_cast<uint64_t>(info);
        system[4] = reinterpret_cast<uint64_t>(audio);
    }
};
GuestSound g_sound;
const uint64_t kGuestSystem = reinterpret_cast<uint64_t>(g_sound.system);

// A model of two bones: alModelCafe -> SimpleModelG3D -> ModelObj -> SkeletonObj, and the two halves of the buffer its
// bones are drawn from. Its uniform block turns with it. Each step moves it 6 units in x and turns its second bone.
struct GuestModel {
    alignas(8) uint8_t cafe[0x98]{}, model[0x50]{}, obj[0x90]{}, skeleton[0x60]{}, block[0x80]{};
    Bone world[2]{};
    int32_t half = 0;
    Bone gpu[2][2]{};
    float x = 0.0f, angle = 0.0f;
    bool alive = true;    // calculated by the steps
    int drawn_half = -1;  // what the last frame drew from: the renderer may still read it
    bool overwritten = false;
    int turns = 0;        // of the block
    template <class V>
    static void put(uint8_t* b, size_t at, V v) { std::memcpy(b + at, &v, sizeof v); }
    static uint64_t at(const void* p) { return reinterpret_cast<uint64_t>(p); }
    void ready() {
        put(cafe, 0x18, at(model));
        put(model, 0x08, at(obj));
        put(model, 0x38, at(&half));
        put(model, 0x40, int32_t(2));
        put(obj, 0x38, at(skeleton));
        put(skeleton, 0x20, at(world));
        put(skeleton, 0x50, uint16_t(2));
        for (Bone& b : world)
            for (int i = 0; i < 4; ++i) b.m[i][i] = 1.0f;
    }
    void step() {
        x += 6.0f, angle += 0.4f;
        world[0].m[3][0] = world[1].m[3][0] = x;
        world[1].m[0][0] = world[1].m[1][1] = std::cos(angle);
        world[1].m[0][1] = std::sin(angle), world[1].m[1][0] = -std::sin(angle);
    }
    const Bone& drawn(int bone) const { return gpu[half][bone]; }
};
GuestModel g_model;
void game_model_swap(nx::CPU& c) {
    g_model.half = 1 - g_model.half;
    c.x[0] = GuestModel::at(g_model.block);
    call("uniformBlockSwap", c);
}
void game_uniform_swap(nx::CPU&) { ++g_model.turns; }
alignas(8) uint8_t g_effects[8]{};  // the scene's nn::vfx::System
int effect_turns = 0;
void game_vfx_swap(nx::CPU& c) {
    check(c.x[0] == GuestModel::at(g_effects), "the effects' buffers: their system");
    ++effect_turns;
}
void game_model_fill(nx::CPU& c) {
    check(c.x[0] == GuestModel::at(g_model.model), "updateGPUBuffer gets its model");
    if (g_model.half == g_model.drawn_half) g_model.overwritten = true;
    std::memcpy(g_model.gpu[g_model.half], g_model.world, sizeof g_model.world);
}
void game_model_calc(nx::CPU& c) {
    g_model.step();
    c.x[0] = GuestModel::at(g_model.model);
    entry("modelUpdateBuffer")(c);
}

int n_frames = 0, n_calc = 0, n_move = 0, n_predraw = 0, n_agl = 0, n_proj = 0;
float drawn_x = 0.0f;          // the camera's x when the frame was drawn
float true_x = 0.0f;           // the camera's x as the game last stepped it
uint32_t agl_w = 0, agl_h = 0, agl_hw = 0, agl_hh = 0;  // what initAgl was given: docked, handheld
float proj_aspect = 0.0f, proj_fovy = 0.0f;
float stick_seen = 0.0f, stick_seen_y = 0.0f, stick_input_y = 0.0f;
float stick_input_x = 0.25f, stick_alone = 0;
bool camera_held = false, camera_may_turn = true;
bool g_between_scenes = false;  // no scene steps: no director, model or kit
alignas(8) uint8_t g_poser[0x240]{};
float& poser_at(size_t at) { return *reinterpret_cast<float*>(g_poser + at); }

void hud_step(nx::CPU& c);
void hud_draw(nx::CPU& c);
void game_proc_frame(nx::CPU& c) {
    ++n_frames;
    call("controllerMgrCalc", c);
    c.x[0] = kGuestSystem;
    call("gameSystemMovement", c);
    hud_draw(c);
    drawn_x = g_updater.cam.pos.x;
    drawn_exposure = g_ae.draw();
    g_model.drawn_half = g_model.half;
}
void game_controller_calc(nx::CPU&) { ++n_calc; }
void game_movement(nx::CPU& c) {
    ++n_move;
    check(c.x[0] == kGuestSystem, "movement gets its GameSystem every step");
    if (g_between_scenes) return;
    if (g_ae_reset) g_ae.reset(), g_ae_reset = false;
    g_ae.movement();
    g_updater.cam.pos.x += 10.0f;
    g_updater.cam.at.x += 10.0f;
    true_x = g_updater.cam.pos.x;
    const ViewMatrix vm = look_at_matrix({g_updater.cam.pos, g_updater.cam.at, g_updater.cam.up});
    std::memcpy(g_updater.cam.matrix, vm.m, sizeof vm.m);  // as sead::LookAtCamera::doUpdateMatrix
    c.x[0] = reinterpret_cast<uint64_t>(&g_director);
    call("cameraDirectorUpdate", c);
    if (g_model.alive) {
        c.x[0] = GuestModel::at(g_model.model);
        call("modelSwapBuffer", c);
        c.x[0] = GuestModel::at(g_model.cafe);
        call("modelCafeCalc", c);
    }
    c.x[0] = GuestModel::at(g_effects);
    call("vfxSwapBuffer", c);
    c.x[0] = g_kit_obj;
    call("kitPreDrawGraphics", c);
    const uint64_t x0 = c.x[0];
    c.x[0] = 0;
    call("getRightStick", c);
    stick_alone = c.v[0].f32[0];
    c.x[0] = reinterpret_cast<uint64_t>(g_poser);
    call("subjectiveUpdate", c);
    c.x[0] = reinterpret_cast<uint64_t>(g_poser);
    call("brigadeCalcBaseAngle", c);
    c.x[0] = x0;
    hud_step(c);
}
// The two cameras that turn with the right stick, as far as the hooks look: held first, then the stick.
void game_subjective(nx::CPU& c) {
    c.x[0] = 0;
    call("padHoldRightStick", c);
    camera_held = c.x[0] != 0;
    call("getRightStick", c);
    stick_seen = c.v[0].f32[0];
    stick_seen_y = c.v[1].f32[0];
}
void game_calc_base_angle(nx::CPU& c) {
    c.x[0] = 0;
    call("padHoldRightStick", c);
    if (!c.x[0]) return;
    call("getRightStick", c);
    const float x = c.v[0].f32[0], y = c.v[1].f32[0];
    if (std::max(std::fabs(x), std::fabs(y)) <= 0.3f || !camera_may_turn) return;
    if (std::fabs(x) < std::fabs(y)) poser_at(0xf0) += y * -1.5f;
    else poser_at(0xf4) += x * -1.5f;
}
// As al::CameraShaker::update: the picture's middle off its place while a shake lasts, back after its last frame.
float g_shaken = 0.0f, g_most_shaken = 0.0f;
void game_director_update(nx::CPU&) {
    if (GuestShaker* const s = g_updater.shaker; s && s->shake) {
        if (s->shake->frames <= s->frame++) *s = {}, g_shaken = 0.0f;
        else g_shaken = float(s->shake->frames - s->frame + 1);
    }
    g_most_shaken = std::max(g_most_shaken, g_shaken);
}
void game_pre_draw(nx::CPU& c) {
    ++n_predraw;
    check(c.x[0] == g_kit_obj, "preDrawGraphics gets the kit");
    g_ae.calc();
}
void game_init_agl(nx::CPU& c) {
    ++n_agl;
    agl_w = uint32_t(c.x[4]);
    agl_h = uint32_t(c.x[5]);
    agl_hw = uint32_t(c.x[6]);
    agl_hh = uint32_t(c.x[7]);
}
void game_proj_set(nx::CPU& c) {
    ++n_proj;
    proj_fovy = c.v[2].f32[0];
    proj_aspect = c.v[3].f32[0];
}
void game_right_stick(nx::CPU& c) {
    c.v[0].f32[0] = stick_input_x;
    c.v[1].f32[0] = stick_input_y;
}
void game_other(nx::CPU&) {}

// The display, layout and shadow sites: what the game's function was given (through the pointer argument).
float gfx_w = 0, gfx_h = 0;
LayoutRect drawn_rect{};
float ortho_w = 0, ortho_h = 0;
int32_t shadow_w = 0, shadow_h = 0;
uint64_t sp_seen = 0;
// sead::GameFrameworkNx with its CreateArg's display size (ints at +0xb4, +0xb8).
struct alignas(16) GuestFramework {
    uint8_t b[0x300] = {};
};
GuestFramework g_framework;
void game_init_graphics(nx::CPU& c) {
    uint32_t wh[2];
    std::memcpy(wh, reinterpret_cast<const void*>(c.x[0] + 0xb4), sizeof wh);
    gfx_w = float(wh[0]), gfx_h = float(wh[1]);
}
void game_init_draw_info_sp(nx::CPU& c) { sp_seen = c.x[31]; }
void game_init_draw_info(nx::CPU& c) {
    std::memcpy(&drawn_rect, reinterpret_cast<const void*>(c.x[2]), sizeof drawn_rect);
    game_init_draw_info_sp(c);
}
void game_setup_ortho(nx::CPU& c) {
    std::memcpy(&ortho_w, reinterpret_cast<const void*>(c.x[1]), 4);
    std::memcpy(&ortho_h, reinterpret_cast<const void*>(c.x[1] + 4), 4);
}
void game_shadow_set_size(nx::CPU& c) {
    std::memcpy(&shadow_w, reinterpret_cast<const void*>(c.x[1]), 4);
    std::memcpy(&shadow_h, reinterpret_cast<const void*>(c.x[1] + 4), 4);
}

// A made-up nn::ui2d layout (1.3.0's offsets): a root and its panes, linked as the game links them.
struct alignas(16) GuestPane {
    uint8_t b[0x140] = {};
    uint64_t addr() const { return reinterpret_cast<uint64_t>(b); }
    template <class T> T get(size_t o) const { T v; std::memcpy(&v, b + o, sizeof v); return v; }
    template <class T> void set(size_t o, T v) { std::memcpy(b + o, &v, sizeof v); }
    void init(float x, float w, float h, const char* name = "", uint64_t vtable = 0x102f5f8) {
        std::strncpy(reinterpret_cast<char*>(b + 0xb0), name, 24);
        set<uint64_t>(0, nx::kModuleBase + vtable + 0x10);
        set<float>(0x30, x);
        set<float>(0x48, 1.0f), set<float>(0x4c, 1.0f);
        set<float>(0x50, w), set<float>(0x54, h);
        set<uint64_t>(0x20, addr() + 0x20), set<uint64_t>(0x28, addr() + 0x20);  // no children
    }
};
// Children in order: each one's link (+0x08: prev, +0x10: next) in the parent's list (+0x20: last, +0x28: first).
void link_children(GuestPane& parent, std::initializer_list<GuestPane*> kids) {
    const uint64_t head = parent.addr() + 0x20;
    std::vector<GuestPane*> v(kids);
    for (size_t i = 0; i < v.size(); ++i) {
        v[i]->set<uint64_t>(0x08, i ? v[i - 1]->addr() + 8 : head);
        v[i]->set<uint64_t>(0x10, i + 1 < v.size() ? v[i + 1]->addr() + 8 : head);
    }
    parent.set<uint64_t>(0x28, v.empty() ? head : v.front()->addr() + 8);
    parent.set<uint64_t>(0x20, v.empty() ? head : v.back()->addr() + 8);
}
struct alignas(16) GuestLayout {
    uint8_t b[0x40] = {};
};
// What a picture or a window is drawn with: one texture (what comes past its edge across), one matrix (its translation
// first), and the corners' places in the texture.
struct alignas(16) GuestMaterial {
    uint8_t b[0x40] = {}, memory[0x40] = {};
    float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    uint64_t frame[2] = {};
    float& moved() { return *reinterpret_cast<float*>(memory + 16); }
    void init(GuestPane& pane, bool window, uint8_t wrap) {
        const uint64_t material = reinterpret_cast<uint64_t>(b), at = reinterpret_cast<uint64_t>(memory);
        b[0x10] = 1 | 1 << 2, memory[0] = uint8_t(0x50 | wrap);
        std::memcpy(b + 0x18, &at, 8);
        frame[1] = material;
        if (window) return pane.set<uint64_t>(0x110, reinterpret_cast<uint64_t>(frame)), pane.set<uint32_t>(0xda, 256 | 256u << 16);
        pane.set<uint64_t>(0xd8, material), pane.set<uint8_t>(0xf0, 1), pane.set<uint8_t>(0xf1, 1);
        pane.set<uint64_t>(0xf8, reinterpret_cast<uint64_t>(corners));
    }
} g_holes, g_sky, g_dim_frame;
GuestPane g_root, g_scene, g_corner, g_middle, g_wipe, g_fade, g_iris, g_perforations, g_boot, g_drawing, g_focus, g_dim;
float calc_holes[2] = {}, calc_sky[2] = {}, calc_dim_width = 0, calc_dim_moved = 0;
uint32_t calc_dim_frame = 0;
GuestLayout g_layout;
float calc_corner_x = 0, calc_middle_x = 0, calc_iris = 0;
uint8_t calc_flags = 0;
int n_layout_calc = 0;
int n_layout_draw = 0;
void game_layout_draw(nx::CPU&) { ++n_layout_draw; }
// A coin's number (moved with the scene, 12 units a step) and a player's cursor (TouchEffect), drawn every frame.
#if defined(_MSC_VER)
#pragma warning(disable : 4324)  // padded for the guest's alignment: that's what alignas asks for
#endif
struct Hud {
    bool on = false, fade_on = false;
    GuestPane number, cursor;
    GuestLayout number_layout, cursor_layout;
    alignas(16) uint8_t keeper[0x20] = {}, effect[0x160] = {};
    float number_step = 12, target_x = 0, target_step = 0;
    float number_x = 0, cursor_x = 0;  // as the frame has them
    int32_t faded = 0;
    float cut = 0, jump = 0;  // of the camera, of the number: once, in the next step
    float& target(int k) { return *reinterpret_cast<float*>(effect + 0x12c + 4 * k); }
    void ready() {
        const float size[2] = {1920.0f, 1080.0f};
        const auto put = [](uint8_t* at, uint64_t v) { std::memcpy(at, &v, 8); };
        for (auto [pane, layout] : {std::pair{&number, &number_layout}, std::pair{&cursor, &cursor_layout}}) {
            pane->init(0, 1920, 1080);
            put(layout->b + 0x18, pane->addr());
            std::memcpy(layout->b + 0x28, size, 8);
        }
        put(keeper + 0x10, reinterpret_cast<uint64_t>(cursor_layout.b));
        put(effect + 0xe0, reinterpret_cast<uint64_t>(keeper));
    }
    void step(nx::CPU& c) {
        if (!on) return;
        const uint64_t x0 = c.x[0], x1 = c.x[1];
        number.set<float>(0x30, number.get<float>(0x30) + number_step + std::exchange(jump, 0.0f));
        g_updater.cam.pos.x += cut, g_updater.cam.at.x += cut, cut = 0;
        target_x += target_step;
        c.x[0] = reinterpret_cast<uint64_t>(effect), c.x[1] = 0;
        call("touchEffectShow", c);
        const float at = cursor.get<float>(0x30), way = target_x - at;  // TouchEffect::movement
        cursor.set<float>(0x30, effect[0x139] && std::fabs(way) > 1.0f ? at + way * 0.6f : target_x);
        effect[0x139] = 1;
        c.x[0] = x0, c.x[1] = x1;
    }
    void draw(nx::CPU& c) {
        const uint64_t x0 = c.x[0];
        if (fade_on) c.x[0] = reinterpret_cast<uint64_t>(&faded), call("screenFaderUpdate", c);
        if (on)
            for (GuestLayout* l : {&number_layout, &cursor_layout}) c.x[0] = reinterpret_cast<uint64_t>(l->b), call("ui2dLayoutCalculateImpl", c);
        c.x[0] = x0;
    }
} g_hud;
void game_layout_calc(nx::CPU& c) {
    if (c.x[0] == reinterpret_cast<uint64_t>(g_hud.number_layout.b)) {
        g_hud.number_x = g_hud.number.get<float>(0x30);
        return;
    }
    if (c.x[0] == reinterpret_cast<uint64_t>(g_hud.cursor_layout.b)) {
        g_hud.cursor_x = g_hud.cursor.get<float>(0x30);
        return;
    }
    ++n_layout_calc;
    check(c.x[0] == reinterpret_cast<uint64_t>(g_layout.b), "CalculateImpl gets its layout");
    calc_corner_x = g_corner.get<float>(0x30);
    calc_middle_x = g_middle.get<float>(0x30);
    calc_iris = g_iris.get<float>(0x48);
    calc_flags = g_root.get<uint8_t>(0x58);
    calc_holes[0] = g_holes.corners[0], calc_holes[1] = g_holes.corners[6];
    calc_sky[0] = g_sky.corners[4], calc_sky[1] = g_sky.corners[2];
    calc_dim_width = g_dim.get<float>(0x50), calc_dim_frame = g_dim.get<uint32_t>(0xda), calc_dim_moved = g_dim_frame.moved();
    g_root.set<uint8_t>(0x58, 0);
}
void hud_step(nx::CPU& c) { g_hud.step(c); }
void hud_draw(nx::CPU& c) { g_hud.draw(c); }
void set_up_layout() {  // (as the game's are: everything hangs from small empty panes in the middle)
    g_root.init(0, 1280, 720, "RootPane", 0x10631f8);
    g_scene.init(0, 30, 40, "StageSceneLayout");
    g_corner.init(-594, 30, 40, "CounterCoin");
    g_middle.init(490, 32, 32, "IconA");  // the button of a message
    g_wipe.init(0, 30, 40, "WipeFade");
    g_fade.init(0, 1280, 720, "PicWipeFade", 0x1061278);
    g_iris.init(0, 512, 512, "WinCircle", 0x1061470);
    g_iris.set<float>(0x48, 3.0f), g_iris.set<float>(0x4c, 3.0f);
    g_perforations.init(0, 1312, 8, "PicPerforationsT", 0x1061278);
    g_boot.init(0, 30, 40, "WindowBoot"), g_drawing.init(0, 1280, 720, "PicWindowBoot", 0x1061278);
    g_focus.init(0, 30, 40, "Focus"), g_dim.init(480, 750, 750, "WinCircle", 0x1061470);
    g_dim.set<float>(0x48, 3.0f), g_dim.set<float>(0x4c, 3.0f);
    g_holes.init(g_perforations, false, 1), g_sky.init(g_drawing, false, 0), g_dim_frame.init(g_dim, true, 0);
    g_dim_frame.moved() = -1;
    link_children(g_root, {&g_scene, &g_wipe, &g_boot, &g_focus});
    link_children(g_boot, {&g_drawing, &g_perforations});
    link_children(g_focus, {&g_dim});
    link_children(g_scene, {&g_corner, &g_middle});
    link_children(g_wipe, {&g_fade, &g_iris});
    const uint64_t root = g_root.addr();
    const float size[2] = {1280.0f, 720.0f};
    std::memcpy(g_layout.b + 0x18, &root, 8);
    std::memcpy(g_layout.b + 0x28, size, 8);
}
alignas(16) uint8_t g_guest_stack[4096];

// The root heap's size and the effect textures' pool, as the game's own functions were given them.
uint64_t framework_root_size = 0, dta_size = 0, dta_heap = 0;
void game_framework_initialize(nx::CPU& c) { framework_root_size = *reinterpret_cast<const uint64_t*>(c.x[0]); }
float touch_effect_x = 0;
alignas(8) uint8_t g_rays[0x300]{}, g_edges[2][0x130]{};
float rays_reach = 0;
uint32_t edge_size[2]{};
struct GuestBloom {  // agl::pfx::Bloom's per-view contexts: count +0x580, array +0x588
    alignas(8) uint8_t b[0x590]{};
    alignas(8) uint8_t views[2][0xc98]{};
    float& scale(int view) { return *reinterpret_cast<float*>(views[view] + 0xc50); }
} g_bloom;
float bloom_scale[2] = {};
void game_bloom_draw(nx::CPU&) { bloom_scale[0] = g_bloom.scale(0), bloom_scale[1] = g_bloom.scale(1); }
struct GuestDof {  // agl::pfx::DepthOfField's parameters: mask +0x18, count +0x5b0, array +0x5b8
    alignas(8) uint8_t b[0x5c0]{};
    alignas(8) uint8_t param[0x548]{};
    uint64_t list[1]{};
    float& level() { return *reinterpret_cast<float*>(param + 0x238); }
} g_dof;
float dof_level = 0;
void game_dof_draw(nx::CPU&) { dof_level = g_dof.level(); }
// al::RenderVariables's constructor: the smaller of the view and what the stress director says (the game's level: 1080).
struct GuestVariables {
    alignas(8) uint8_t b[0x700]{};
} g_variables;
uint32_t game_level = 1080;
alignas(8) uint8_t g_stress[0x950]{};  // al::GraphicsStressDirector: docked at +0x948
void game_stress_y(nx::CPU& c) { c.x[0] = game_level; }
void game_render_variables(nx::CPU& c) {
    const uint32_t view = uint32_t(c.x[4]);
    uint32_t size[2] = {uint32_t(c.x[5]), uint32_t(c.x[6])};
    if (view == 0) {
        nx::CPU ask = c;
        ask.x[0] = reinterpret_cast<uint64_t>(g_stress);
        call("stressBufferSizeY", ask);
        size[1] = std::min(size[1], uint32_t(ask.x[0]));
    }
    std::memcpy(g_variables.b, size, sizeof size);
}
void game_dta_initialize(nx::CPU& c) { dta_size = c.x[2], dta_heap = c.x[4]; }

uint64_t g_now = 0;
uint64_t fake_clock() { return g_now; }

void set_up_module() {
    g_v130 = version_for(0x6c09d0, 0x8a5c04);
    g_info.name = "main";
    g_info.text = 0;
    g_info.text_size = g_v130->text_size;
    g_info.ro_size = g_v130->ro_size;
    g_table.assign(g_info.text_size / 4, &game_other);
    g_main.info = &g_info;
    g_main.base = nx::kModuleBase;
    g_main.table = g_table.data();
    entry("procFrame") = &game_proc_frame;
    entry("controllerMgrCalc") = &game_controller_calc;
    entry("gameSystemMovement") = &game_movement;
    entry("cameraDirectorUpdate") = &game_director_update;
    entry("kitPreDrawGraphics") = &game_pre_draw;
    entry("initAgl") = &game_init_agl;
    entry("perspectiveSet") = &game_proj_set;
    entry("getRightStick") = &game_right_stick;
    entry("padHoldRightStick") = +[](nx::CPU& c) { c.x[0] = std::max(std::fabs(stick_input_x), std::fabs(stick_input_y)) > 0.5f; };
    entry("subjectiveUpdate") = &game_subjective;
    entry("brigadeCalcBaseAngle") = &game_calc_base_angle;
    entry("screenFaderUpdate") = +[](nx::CPU& c) { ++*reinterpret_cast<int32_t*>(c.x[0]); };
    entry("initializeGraphicsSystem") = &game_init_graphics;
    entry("alInitDrawInfo") = &game_init_draw_info;
    entry("layoutPosFromWorld") = +[](nx::CPU& c) { *reinterpret_cast<float*>(c.x[0]) = 480.0f; };
    entry("layoutDisplayWidth") = +[](nx::CPU& c) { c.x[0] = 1280; };
    entry("touchEffectShow") = +[](nx::CPU& c) {
        if (c.x[1]) touch_effect_x = *reinterpret_cast<const float*>(c.x[1]);
        else g_hud.target(0) = g_hud.target_x;
    };
    entry("euiSetupDrawInfoOrtho") = &game_setup_ortho;
    entry("shadowMapSetSize") = &game_shadow_set_size;
    entry("ui2dLayoutCalculateImpl") = &game_layout_calc;
    entry("euiLayoutCalculateImpl") = &game_layout_calc;
    entry("ui2dLayoutDraw") = &game_layout_draw;
    entry("frameworkInitialize") = &game_framework_initialize;
    entry("dynamicTextureAllocatorInit") = &game_dta_initialize;
    entry("bloomDraw") = &game_bloom_draw;
    entry("pfxDofDraw") = &game_dof_draw;
    entry("godRayDraw") = +[](nx::CPU& c) { rays_reach = *reinterpret_cast<const float*>(c.x[0] + 0x248); };
    entry("edgeDrawerDraw") = +[](nx::CPU& c) {
        for (const int i : {0, 1}) edge_size[i] = *reinterpret_cast<const uint32_t*>(c.x[3 + i] + 0x30);
    };
    entry("stressBufferSizeY") = &game_stress_y;
    entry("renderVariablesCtor") = &game_render_variables;
    entry("modelCafeCalc") = &game_model_calc;
    entry("modelSwapBuffer") = &game_model_swap;
    entry("modelUpdateBuffer") = &game_model_fill;
    entry("uniformBlockSwap") = &game_uniform_swap;
    entry("vfxSwapBuffer") = &game_vfx_swap;
    g_model.ready();
    g_updater.cam.pos = {0, 100, 500};
    g_updater.cam.at = {0, 0, 0};
    g_updater.cam.up = {0, 1, 0};
}
}  // namespace

// ---- the tests --------------------------------------------------------------------------------------------------

static void test_table() {
    const GameVersion* v = version_for(0x6c09d0, 0x8a5c04);
    check(v && std::strcmp(v->name, "1.3.0") == 0 && v->version == 196608, "1.3.0 table by main's segment sizes");
    check(!version_for(0x6c09d0, 0x8a5c00), "no table for other sizes");
    if (!v) return;
    std::set<std::string> ids, symbols;
    int overrides = 0;
    for (const HookSite& s : v->sites) {
        check(ids.insert(s.id).second, "site ids unique");
        check(symbols.insert(s.symbol).second, "site symbols unique");
        check(std::strncmp(s.symbol, "_Z", 2) == 0, "symbols are mangled C++");
        check(s.offset % 4 == 0 && s.offset + s.size <= v->text_size, "sites inside main's text");
        check(s.size > 0, "sites have a size");
        if (s.use == Use::Override) ++overrides;
    }
    check(overrides == 51, "fifty-one overrides");
    for (const char* id : {"procFrame", "gameSystemMovement", "controllerMgrCalc", "initAgl", "perspectiveSet",
                           "initializeGraphicsSystem", "alInitDrawInfo", "euiSetupDrawInfoOrtho", "ui2dLayoutCalculateImpl",
                           "euiLayoutCalculateImpl", "shadowMapSetSize"})
        check(find_site(*v, id) && find_site(*v, id)->use == Use::Override, "the pacing, resolution and aspect sites");
    const Resolved r = resolve(*find_site(*v, "procFrame"), 0x4000000000ull,
                               [](const char*) -> uint64_t { return 0x4000000000ull + 0x40cc50; });
    check(r.addr && r.matches, "resolve: found where the table says");
    const Resolved moved = resolve(*find_site(*v, "procFrame"), 0x4000000000ull,
                                   [](const char*) -> uint64_t { return 0x4000000000ull + 0x40cc54; });
    check(moved.addr && !moved.matches, "resolve: elsewhere is another build");
    check(mechanism_name(Mechanism::Aspect) == "aspect", "mechanism names");
}

// The lifter's list of directly called overrides: each an Override site at its offset, with its symbol.
static void test_dispatched_list() {
#ifdef TOAD_GAME_DATA
    const GameVersion* v = version_for(0x6c09d0, 0x8a5c04);
    std::ifstream f(TOAD_GAME_DATA "/v130_dispatched.txt");
    check(bool(f), "v130_dispatched.txt readable");
    std::string line;
    int rows = 0;
    while (v && std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        unsigned long long offset = 0;
        char symbol[256] = {};
        check(std::sscanf(line.c_str(), "%llx %255s", &offset, symbol) == 2, "dispatched: offset and symbol");
        bool found = false;
        for (const HookSite& s : v->sites)
            if (s.offset == offset && std::strcmp(s.symbol, symbol) == 0 && s.use == Use::Override) found = true;
        for (const native::Function& n : native::functions())
            if (n.offset == offset && std::strcmp(n.symbol, symbol) == 0) found = true;
        check(found, "dispatched: an override of the table");
        ++rows;
    }
    check(rows == 45, "dispatched: the forty-five directly called overrides");
#endif
}

// nx/game/native.h against the game's own way: pair by pair.
namespace {
struct Sensor {
    uint64_t vtable;
    uint32_t kind;
    float place[3], radius;
    uint16_t most, hits;
    uint64_t array;
    uint8_t between[0x18];
    uint64_t host;
    uint64_t told[8];
};
static_assert(offsetof(Sensor, place) == 0xc && offsetof(Sensor, most) == 0x1c && offsetof(Sensor, array) == 0x20 &&
              offsetof(Sensor, host) == 0x40);
struct Group {
    int32_t most, count;
    uint64_t array;
};

void plain_hits(nx::CPU& c) {
    const auto* a = reinterpret_cast<const Group*>(c.x[1]);
    const auto* b = reinterpret_cast<const Group*>(c.x[2]);
    const auto tell = [](Sensor& s, Sensor& other) {
        if (s.hits < s.most) reinterpret_cast<uint64_t*>(s.array)[s.hits++] = reinterpret_cast<uint64_t>(&other);
    };
    for (int32_t i = 0; i < a->count; ++i)
        for (int32_t j = 0; j < b->count; ++j) {
            Sensor& p = *reinterpret_cast<Sensor**>(a->array)[i];
            Sensor& q = *reinterpret_cast<Sensor**>(b->array)[j];
            if (p.host == q.host) continue;
            const float x = p.place[0] - q.place[0], y = p.place[1] - q.place[1], z = p.place[2] - q.place[2];
            const float r = p.radius + q.radius;
            if ((x * x + y * y) + z * z >= r * r) continue;
            if ((q.kind | 2) != 2) tell(p, q);
            if ((p.kind | 2) != 2) tell(q, p);
        }
}

void other_hits(nx::CPU& c) {
    plain_hits(c);
    ++(*reinterpret_cast<Sensor**>(reinterpret_cast<const Group*>(c.x[1])->array))->hits;
}
}  // namespace

static void test_native() {
    const auto functions = native::functions();
    check(functions.size() == 1, "native: the sensors");
    std::minstd_rand random(3);
    const auto to = [&](float most) { return float(random() % 20001) / 10000.0f * most - most; };
    // Groups of every size, places that touch and that don't, some not numbers, arrays that fill up.
    int different = 0, told = 0;
    for (int round = 0; round < 400; ++round) {
        std::vector<Sensor> sensors(random() % 40 + (round % 50 == 0 ? 300 : 1));
        std::array<std::vector<uint64_t>, 2> lists;
        for (Sensor& s : sensors) {
            s = {};
            s.kind = random() % 4;
            for (float& f : s.place) f = to(round % 2 ? 60.0f : 400.0f);
            s.radius = 20 + to(20);
            if (random() % 20 == 0) s.place[random() % 3] = std::numeric_limits<float>::quiet_NaN();
            if (random() % 20 == 0) s.radius = std::numeric_limits<float>::infinity();
            s.most = uint16_t(random() % 9);
            s.array = reinterpret_cast<uint64_t>(s.told);
            s.host = random() % 8;
            lists[random() % 2].push_back(reinterpret_cast<uint64_t>(&s));
        }
        Group groups[2];
        for (size_t k = 0; k < 2; ++k)
            groups[k] = {512, int32_t(lists[k].size()), reinterpret_cast<uint64_t>(lists[k].data())};
        const bool one = random() % 4 == 0;  // (a group against itself)
        nx::CPU c{};
        c.x[1] = reinterpret_cast<uint64_t>(&groups[0]), c.x[2] = reinterpret_cast<uint64_t>(&groups[one ? 0 : 1]);
        const std::vector<Sensor> before = sensors;
        plain_hits(c);
        const std::vector<Sensor> wanted = sensors;
        std::copy(before.begin(), before.end(), sensors.begin());
        functions[0].fn(c);
        if (!sensors.empty()) different += std::memcmp(sensors.data(), wanted.data(), sensors.size() * sizeof(Sensor)) != 0;
        for (const Sensor& s : sensors) told += s.hits;
        std::copy(before.begin(), before.end(), sensors.begin());
        native::set_original(0, plain_hits);
        functions[0].check(c);
    }
    check(!different && told > 1000, "native: the sensors are told of the same others in the same order");
    check(native::checked().calls == 400 && !native::checked().different, "native: the check finds them the same");
    Sensor alone{};
    uint64_t list = reinterpret_cast<uint64_t>(&alone);
    Group group{1, 1, reinterpret_cast<uint64_t>(&list)};
    nx::CPU c{};
    c.x[1] = c.x[2] = reinterpret_cast<uint64_t>(&group);
    native::set_original(0, other_hits);
    functions[0].check(c);
    check(native::checked().different == 1 && alone.hits == 1, "native: the check reports a difference, and the game's stands");
}

static void test_fixed_step() {
    FixedStep s;
    constexpr uint64_t ms = 1'000'000;
    StepPlan p = s.advance(0);
    check(p.ticks == 1 && p.alpha == 1.0f, "first frame steps once");
    // 120 frames a second: a step every other frame, half a step left on the others. (A whole step is
    // 16,666,667 ns: frames of 8,333,334 ns step on the second of each pair.)
    int steps = 0, draw_only = 0;
    uint64_t t = 0;
    for (int i = 0; i < 240; ++i) {
        t += 8'333'334;
        p = s.advance(t);
        steps += p.ticks;
        if (p.ticks == 0) {
            ++draw_only;
            check(p.alpha > 0.45f && p.alpha < 0.55f, "120 fps: halfway on draw-only frames");
        }
    }
    check(steps >= 119 && steps <= 120, "120 fps: 60 steps a second");
    check(draw_only >= 119 && draw_only <= 121, "120 fps: every other frame draws only");
    // 30 frames a second: two steps a frame.
    FixedStep s30;
    s30.advance(0);
    t = 0;
    steps = 0;
    for (int i = 0; i < 30; ++i) steps += s30.advance(t += 33'333'333).ticks;
    check(steps >= 59 && steps <= 60, "30 fps: two steps a frame");
    // A hitch of half a second is one step, not thirty.
    p = s30.advance(t += 500 * ms);
    check(p.ticks == 1, "hitch: one step");
    // 20 fps cannot be caught up beyond three steps a frame.
    p = s30.advance(t += 66 * ms);
    check(p.ticks == 3, "slow frame: three steps at most");
    check(s30.accumulated_ns() < FixedStep::kTickNs, "the remainder never reaches a step");
    // Fast forward: four times the time.
    FixedStep ff;
    ff.advance(0);
    p = ff.advance(16'666'667, true);
    check(p.ticks == 4, "fast forward: four steps a frame");
}

static void test_camera_math() {
    const LookAt c{{0, 0, 10}, {0, 0, 0}, {0, 1, 0}};
    const ViewMatrix m = look_at_matrix(c);
    check(near(m.m[0][0], 1) && near(m.m[1][1], 1) && near(m.m[2][2], 1), "look-at axes");
    check(near(m.m[2][3], -10), "look-at translation");
    LookAt out;
    const LookAt a{{0, 0, 10}, {0, 0, 0}, {0, 1, 0}}, b{{10, 0, 10}, {10, 0, 0}, {0, 1, 0}};
    check(lerp_camera(a, b, 0.5f, out) && near(out.pos.x, 5) && near(out.at.x, 5), "lerp halfway");
    const LookAt far{{5000, 0, 10}, {5000, 0, 0}, {0, 1, 0}};
    check(!lerp_camera(a, far, 0.5f, out) && near(out.pos.x, 5000), "a cut is not interpolated");
    const LookAt turned{{0, 0, 10}, {10, 0, 10}, {0, 1, 0}};  // 90 degrees
    check(!lerp_camera(a, turned, 0.5f, out), "a sharp turn is a cut");
    check(near(lerp_fovy(0.60f, 0.64f, 0.25f), 0.61f), "a zoom goes between the steps");
    check(lerp_fovy(0.60f, 0.90f, 0.25f) == 0.90f && lerp_fovy(0.0f, 0.64f, 0.25f) == 0.64f && lerp_fovy(0.60f, 0.64f, NAN) == 0.64f,
          "a cut's field of view, or an unknown one, is the newer");
    auto rolled = b;
    rolled.up = {0, -1, 0};
    check(!lerp_camera(a, rolled, 0.5f, out) && near(out.up.y, -1.0f), "opposite up vectors do not collapse at the midpoint");
    check(!lerp_camera(a, b, std::numeric_limits<float>::quiet_NaN(), out) && near(out.pos.x, b.pos.x),
          "invalid interpolation time leaves the current camera intact");
    auto collapsed = b;
    collapsed.at = collapsed.pos;
    check(!lerp_camera(a, collapsed, 0.5f, out), "a camera with no viewing direction is not interpolated");
}

static void test_bones() {
    const auto bone = [](float angle, float scale, float x) {
        Bone b{};
        b.m[0][0] = b.m[1][1] = std::cos(angle) * scale;
        b.m[0][1] = std::sin(angle) * scale, b.m[1][0] = -std::sin(angle) * scale;
        b.m[2][2] = scale, b.m[3][0] = x, b.m[3][3] = 1.0f;
        return b;
    };
    const auto length = [](const Bone& b) { return std::hypot(b.m[0][0], b.m[0][1], b.m[0][2]); };
    Bone out[2]{};
    const Bone a[2] = {bone(0.0f, 1.0f, 0.0f), bone(0.0f, 2.0f, 10.0f)};
    const Bone b[2] = {bone(0.0f, 1.0f, 8.0f), bone(1.2f, 2.0f, 30.0f)};
    check(lerp_bones(a, b, 2, 0.5f, out) && near(out[0].m[3][0], 4) && near(out[1].m[3][0], 20), "bones: halfway");
    check(near(length(out[1]), 2.0f) && near(std::atan2(out[1].m[0][1], out[1].m[0][0]), 0.6f),
          "bones: a turning bone keeps its size");
    check(lerp_bones(a, b, 2, 0.0f, out) && near(out[1].m[3][0], 10) && near(out[1].m[0][0], 2) && near(out[1].m[0][1], 0), "bones: at the older step");
    const Bone back[2] = {bone(0.0f, 1.0f, 8.0f), bone(3.0f, 2.0f, 30.0f)};
    check(lerp_bones(a, back, 2, 0.5f, out) && std::memcmp(&out[1], &back[1], 48) == 0 && near(out[1].m[3][0], 20),
          "bones: one that turned round has the newer step's axes and still moves on");
    const Bone gone[2] = {bone(0.0f, 1.0f, 8.0f), bone(0.0f, 0.0f, 30.0f)};
    check(lerp_bones(a, gone, 2, 0.5f, out) && length(out[1]) == 0.0f, "bones: one scaled away is away");
    const Bone far[2] = {bone(0.0f, 1.0f, 900.0f), bone(0.0f, 2.0f, 910.0f)};
    check(!lerp_bones(a, far, 2, 0.5f, out), "bones: a jump is not a movement");
    check(!lerp_bones(a, b, 2, NAN, out) && !lerp_bones(a, b, 0, 0.5f, out), "bones: nothing to go by");
}

// Photo mode's camera, and the game standing for it; the shakes left out.
static void test_photo(nx::CPU& c) {
    const LookAt game{{0, 300, 400}, {0, 0, 0}, {0, 1, 0}};
    const auto between = [](Vec3 a, Vec3 b) { const Vec3 d = a - b; return std::sqrt(dot(d, d)); };
    PhotoPose pose;
    LookAt seen;
    check(photo_camera(game, game.at, pose, seen) && between(seen.pos, game.pos) < 0.01f && between(seen.at, game.at) < 0.01f, "photo: begun as the game had it");
    pose.turn = 1.5707963f;
    check(photo_camera(game, game.at, pose, seen) && near(seen.pos.x, 400, 0.01) && near(seen.pos.z, 0, 0.01) && near(seen.pos.y, 300, 0.01), "photo: a quarter round it, as far off and as high");
    pose = {.tilt = 3.0f};
    check(photo_camera(game, game.at, pose, seen) && pose.tilt < 1.0f && seen.pos.y < 500 && seen.pos.z > 0 && near(between(seen.pos, seen.at), 500, 0.01), "photo: up to nearly straight above, not over");
    pose = {.side = 0.5f};
    check(photo_camera(game, game.at, pose, seen) && near(seen.pos.x, 250, 0.01) && near(seen.at.x, 250, 0.01) && near(seen.at.y, 0, 0.01), "photo: moved to the side, the same way it looks");
    pose = {};
    for (int i = 0; i < 1000; ++i) pose = photo_moved(pose, {.turn = 1, .nearer = 1, .up = 5}, 0.05f);
    check(near(pose.distance, 0.15f) && pose.up <= 1.5f && std::abs(pose.turn) <= 3.15f, "photo: within its limits");
    const PhotoPose kept = photo_moved(pose, {.turn = NAN}, 0.05f);
    check(kept.turn == pose.turn && photo_moved(pose, {.turn = 1}, NAN).turn == pose.turn, "photo: no number, no movement");
    pose = {};
    check(photo_camera({{0, 100, 0}, {0, 0, 0}, {0, 0, -1}}, {0, 0, 0}, pose, seen) && near(seen.up.z, -1, 0.001) && near(seen.pos.y, 100, 0.01), "photo: from straight above the same side stays up");
    check(!photo_camera({{1, 1, 1}, {1, 1, 1}, {0, 1, 0}}, {0, 0, 0}, pose, seen), "photo: a camera without a direction");

    // A course's first view: the camera looks at a point right before it, the captain stands far off at the picture's edge.
    // However the player turns, tilts and nears it, he stays where he was in the picture.
    const LookAt start{{0, 500, 0}, {0, 500, -30}, {0, 1, 0}};
    const Vec3 toad{900, 100, -3000};
    const auto place = [](const LookAt& l, Vec3 p) {  // right, up and depth from the camera
        const Vec3 to = normalize(l.at - l.pos), right = normalize(cross(to, l.up)), d = p - l.pos;
        return Vec3{dot(d, right) / dot(d, to), dot(d, cross(right, to)) / dot(d, to), dot(d, to)};
    };
    const Vec3 round = photo_pivot(start, &toad), was = place(start, toad);
    check(between(round, toad) == 0, "photo: walked round the captain");
    pose = {};
    check(photo_camera(start, round, pose, seen) && between(seen.pos, start.pos) < 0.01f && between(seen.at, start.at) < 0.01f && between(seen.up, start.up) < 1e-5f, "photo: begun as the course's first view");
    for (const PhotoPose p : {PhotoPose{.turn = 1.2f}, PhotoPose{.turn = -2.5f, .tilt = 0.7f}, PhotoPose{.tilt = -0.3f, .distance = 0.4f}}) {
        pose = p;
        const bool ok = photo_camera(start, round, pose, seen);
        const Vec3 now = place(seen, toad);
        check(ok && near(now.x, was.x, 1e-3) && near(now.y, was.y, 1e-3) && near(now.z, was.z * p.distance, 0.5), "photo: the captain keeps his place in the picture");
    }
    const Vec3 behind{0, 500, 2000}, here{0, 480, 10};
    check(near(photo_pivot(start, &behind).z, -2000, 0.01) && photo_pivot(start, &here).z == -30 && photo_pivot(start, nullptr).z == -30, "photo: the pivot without the captain in the picture");
    const LookAt rolled{{0, 0, 1000}, {0, 0, 0}, {0.6f, 0.8f, 0}};
    pose = {};
    check(photo_camera(rolled, {0, 0, 0}, pose, seen) && between(seen.up, rolled.up) < 1e-4f, "photo: a camera on its side stays so");

    for (const int rate : {60, 120}) {
        Settings s;
        s.frame_rate = rate;
        set_settings(s);
        const auto frame = [&] { g_now += 1'000'000'000 / uint64_t(rate), call("procFrame", c); };
        for (int i = 0; i < 4; ++i) frame();
        const int moves = n_move, prepared = n_predraw, layouts = n_layout_draw, turned = effect_turns;
        const LookAt own{{true_x, g_updater.cam.pos.y, g_updater.cam.pos.z}, {g_updater.cam.at.x - g_updater.cam.pos.x + true_x, g_updater.cam.at.y, g_updater.cam.at.z}, {0, 1, 0}};
        set_photo(true);
        photo_input({.side = 1});
        for (int i = 0; i < 30; ++i) frame();
        call("ui2dLayoutDraw", c);
        PhotoPose there;
        LookAt first;
        photo_camera(own, own.at, there, first);
        check(photo() && n_move == moves && n_predraw == prepared + 30 && n_layout_draw == layouts, "photo: the game stands, each picture is prepared once, without layouts");
        check(effect_turns == turned + 30, "photo: each picture has a buffer of its own for the effects");
        check(std::abs(drawn_x - first.pos.x) + std::abs(g_updater.cam.pos.z - first.pos.z) > 0.01f, "photo: the picture is seen from where the player went");
        set_photo(false);
        frame(), frame(), frame(), frame();
        call("ui2dLayoutDraw", c);
        check(n_move > moves && n_layout_draw == layouts + 1 && near(true_x, own.pos.x + 10.0f * float(n_move - moves), 0.01), "photo: the game goes on from its own camera");
        check(n_move - moves <= 4, "photo: without catching up the time it stood");
    }
    // Round the captain, or round the middle of two; a camera that follows nobody turns about what it looks at.
    {
        Settings s;
        set_settings(s);
        GuestPose alone{}, middle{};
        GuestActor captain{}, average{};
        GuestActor* list[1] = {&captain};
        captain.pose = &alone, average.pose = &middle, average.any = true;
        GuestTargets targets;
        targets.list = list, targets.average = &average;
        g_director.targets = &targets;
        const auto frame = [&] { g_now += 16'666'667, call("procFrame", c); };
        for (const int who : {0, 1, 2, 3}) {
            for (int i = 0; i < 3; ++i) frame();
            const LookAt own{g_updater.cam.pos, g_updater.cam.at, g_updater.cam.up};
            alone.trans = {own.at.x + 100, own.at.y + 20, own.at.z - 700}, middle.trans = {own.at.x - 90, own.at.y, own.at.z - 1500};
            targets.count = who ? 1 : 0, targets.left_out = who >= 2 ? &targets : nullptr, average.any = who == 2;
            const Vec3 pivot = who == 1 ? alone.trans : who == 2 ? middle.trans : own.at;
            const auto off = [&](Vec3 p) { const Vec3 d = p - pivot; return std::sqrt(dot(d, d)); };
            set_photo(true);
            photo_input({.turn = 1});
            for (int i = 0; i < 40; ++i) frame();
            const Vec3 seen_from{drawn_x, g_updater.cam.pos.y, g_updater.cam.pos.z};
            check(near(off(seen_from), off(own.pos), 0.5) && between(seen_from, own.pos) > 100, "photo: turned about whom the camera follows");
            set_photo(false);
        }
        g_director.targets = nullptr;
        for (int i = 0; i < 3; ++i) frame();
    }
    // No scene to look at, or the goggles: it ends.
    Settings s;
    set_settings(s);
    g_between_scenes = true;
    g_now += 16'666'667, call("procFrame", c);
    set_photo(true);
    g_now += 16'666'667, call("procFrame", c);
    check(!photo(), "photo: nothing between two scenes");
    g_between_scenes = false;

    // Shakes: seen as they are, or not at all, and then the middle is where it belongs.
    static const GuestShake blow{"blow", 20, {}};
    static GuestShaker shaker;
    g_updater.shaker = &shaker;
    for (const bool shake : {true, false}) {
        s.camera_shake = shake;
        set_settings(s);
        g_most_shaken = 0;
        shaker = {0, &blow};
        for (int i = 0; i < 30; ++i) g_now += 16'666'667, call("procFrame", c);
        check((g_most_shaken > 0) == shake && g_shaken == 0 && !shaker.shake, shake ? "a shake is the game's" : "shakes left out");
    }
    shaker = {0, &blow};
    s.camera_shake = true;
    set_settings(s);
    for (int i = 0; i < 5; ++i) g_now += 16'666'667, call("procFrame", c);
    s.camera_shake = false;
    set_settings(s);
    for (int i = 0; i < 2; ++i) g_now += 16'666'667, call("procFrame", c);
    check(g_shaken == 0, "one going on ends, and the picture's middle is put back");
    g_updater.shaker = nullptr;
}

// Models between steps, and the halves of their buffers in frames of one, none and several steps.
static void test_models(nx::CPU& c) {
    const auto frame = [&](int fps) {
        g_now += 1'000'000'000 / uint64_t(fps);
        const int moves = n_move;
        call("procFrame", c);
        return n_move - moves;
    };
    Settings s;
    s.frame_rate = 120;
    set_settings(s);
    frame(120);
    g_model.overwritten = false;
    bool steps_only = true;
    for (int i = 0; i < 40; ++i) frame(120), steps_only = steps_only && near(g_model.drawn(0).m[3][0], g_model.x);
    check(steps_only && !g_model.overwritten, "120 fps: the models stand between steps unless asked for");

    s.interpolate_models = true;
    set_settings(s);
    for (int i = 0; i < 4; ++i) frame(120);
    float last = g_model.drawn(0).m[3][0];
    bool even = true, own = true, sized = true;
    for (int i = 0; i < 60; ++i) {
        frame(120);
        const Bone &b0 = g_model.drawn(0), &b1 = g_model.drawn(1);
        even = even && near(b0.m[3][0] - last, 3.0f, 0.05);
        sized = sized && near(std::hypot(b1.m[0][0], b1.m[0][1]), 1.0f);
        own = own && g_model.world[0].m[3][0] == g_model.x;
        last = b0.m[3][0];
    }
    check(even, "models interpolated: half a step's way in every frame of two");
    check(sized && own, "models interpolated: turning bones keep their size, the game's own bones stay the game's");
    check(!g_model.overwritten, "models interpolated: a frame never writes what the last one is drawn from");
    // One the game stops calculating is left in its last pose, and then alone.
    g_model.alive = false;
    for (int i = 0; i < 4; ++i) frame(120);
    check(near(g_model.drawn(0).m[3][0], g_model.x) && !g_model.overwritten, "a model that stops ends in its last pose");
    const int32_t half = g_model.half;
    g_model.world[0].m[3][0] = -5.0f;  // (its memory is something else's now)
    for (int i = 0; i < 4; ++i) frame(120);
    check(g_model.half == half && g_model.world[0].m[3][0] == -5.0f, "a model that is gone is not touched");
    g_model.world[0].m[3][0] = g_model.x;
    g_model.alive = true;
    for (int i = 0; i < 5; ++i) frame(120);
    // The scene is left: its memory is another's now, full of numbers that are no pointers. None is followed.
    {
        const GuestDirector director = g_director;
        const auto numbers = [](uint8_t* b, size_t n) { for (size_t i = 0; i + 8 <= n; i += 8) GuestModel::put(b, i, uint64_t(0x3f80000000000008)); };
        g_between_scenes = true;
        g_director = {reinterpret_cast<const int32_t*>(uintptr_t(0x3f80000000000008)), reinterpret_cast<GuestUpdater* const*>(uintptr_t(0x3f80000000000008))};
        numbers(g_model.cafe, sizeof g_model.cafe);
        const int prepared = n_predraw, turned = g_model.half, effects = effect_turns;
        for (int i = 0; i < 6; ++i) frame(120);
        check(n_predraw <= prepared + 1 && g_model.half == turned && effect_turns <= effects + 1, "a scene that was left is neither read nor prepared again");
        g_director = director;
        numbers(g_model.model, sizeof g_model.model), numbers(g_model.obj, sizeof g_model.obj), numbers(g_model.skeleton, sizeof g_model.skeleton);
        g_model.ready();
        g_between_scenes = false;
        for (uint8_t* part : {g_model.model, g_model.obj, g_model.skeleton}) {  // one that goes later on the way
            for (int i = 0; i < 4; ++i) frame(120);
            g_between_scenes = true;
            numbers(part, 0x40);
            for (int i = 0; i < 4; ++i) frame(120);
            g_model.ready();
            g_between_scenes = false;
        }
        for (int i = 0; i < 5; ++i) frame(120);
    }
    // Switched off between steps: the last pose at once.
    s.interpolate_models = false;
    set_settings(s);
    frame(120);
    check(near(g_model.drawn(0).m[3][0], g_model.x) && !g_model.overwritten, "switched off: the models at their steps");

    // Two steps in a frame turn the buffers once.
    s.frame_rate = 30;
    set_settings(s);
    frame(30);
    g_model.overwritten = false;
    g_model.turns = effect_turns = 0;
    int steps = 0;
    for (int i = 0; i < 20; ++i) steps += frame(30);
    check(steps == 40 && g_model.turns == 20 && effect_turns == 20 && !g_model.overwritten,
          "30 fps: a frame's second step writes the half its first one did, not the last frame's");
    check(near(g_model.drawn(0).m[3][0], g_model.x), "30 fps: the newest pose is drawn");
    set_settings({});
    frame(60);
}

static void test_display() {
    DisplayPlan p = plan_display(0.0f);
    check(p.width == 1920 && p.height == 1080 && !p.wide, "default: the game's 1920x1080");
    p = plan_display(2560.0f / 1080.0f);
    check(p.width == 2560 && p.height == 1080 && p.wide, "21:9: 2560x1080");
    p = plan_display(32.0f / 9.0f);
    check(p.width == 3840 && p.height == 1080, "32:9: 3840x1080");
    p = plan_display(4.0f / 3.0f);
    check(p.width == 1920 && p.height == 1080 && !p.wide, "narrower than 16:9 keeps 16:9");
    p = plan_display(0.0f, 2.0f);
    check(p.width == 3840 && p.height == 2160, "scale 2: 3840x2160");
    p = plan_display(0.0f, 1.0f, kHandheldHeight);
    check(p.width == 1280 && p.height == 720 && !p.wide, "handheld: the game's 1280x720");
    p = plan_display(0.0f, 2.0f, kHandheldHeight);
    check(p.width == 2560 && p.height == 1440, "handheld scale 2: 2560x1440");
    p = plan_display(0.0f, 1.5f, kHandheldHeight);
    check(p.width == 1920 && p.height == 1080, "handheld scale 1.5: 1920x1080");
    p = plan_display(0.0f, 1701.0f / 1080.0f);
    check(p.width == 3024 && p.height == 1700 && scene_buffer_size(1920, 1920, p.width) == 3024 &&
              scene_buffer_size(1080, 1080, p.height) == 1700, "a 3024x1701 picture and its scene lose no column");
    p = plan_display(21.0f / 9.0f, 1.0f, kHandheldHeight);
    check(p.width == 1680 && p.height == 720 && p.wide, "handheld 21:9: 1680x720");
    const DisplayPlan uw = plan_display(21.0f / 9.0f);
    Perspective q = adjust_perspective({1, 10000, 0.785f, kAspect169}, uw);
    check(near(q.aspect, 21.0f / 9.0f) && near(q.fovy, 0.785f), "Hor+: aspect widened, vertical fov kept");
    q = adjust_perspective({1, 10000, 0.785f, 1.0f}, uw);
    check(near(q.aspect, 1.0f), "a square projection (render to texture) is left");
    q = adjust_perspective({1, 10000, 0.785f, kAspect169}, plan_display(0.0f), 1.0f, 16);
    check(q.near_z == 1.0f && q.far_z == 160000.0f, "draw distance extends the far clipping plane");
    q = adjust_perspective({1, 10000, 0.785f, kAspect169}, plan_display(0.0f), 1.2f);
    check(near(q.fovy, 0.942f) && near(q.aspect, kAspect169), "fov scale");
    float sx = 0, sy = 0;
    // The display buffers follow the plan's shape; 16:9 and other sizes are left.
    float w = 1920.0f;
    check(widen_display(w, 1080.0f, uw) && near(w, 2520.0f), "display buffer 2520x1080 at 21:9");
    w = 1920.0f;
    check(widen_display(w, 1080.0f, plan_display(32.0f / 9.0f)) && near(w, 3840.0f), "display buffer 3840 at 32:9");
    w = 1920.0f;
    check(!widen_display(w, 1080.0f, plan_display(0.0f)) && near(w, 1920.0f), "16:9: the display buffer is the game's");
    w = 1024.0f;
    check(!widen_display(w, 1024.0f, uw), "a square buffer is left");
    w = 2560.0f;
    check(widen_display(w, 1440.0f, plan_display(2560.0f / 1080.0f)) && near(w, 3412.0f), "any 16:9 height, even");
    // The layouts' projections: 16:9 extents widen about their centre, others are left.
    check(near(hud_widen(uw), (21.0f / 9.0f) / kAspect169) && near(hud_widen(plan_display(0.0f)), 1.0f), "hud widen");
    LayoutRect r{-960, 540, 960, -540};
    check(widen_layout_rect(r, 1.3125f) && near(r.left, -1260) && near(r.right, 1260) && near(r.top, 540),
          "a layout's rectangle widened about its centre");
    r = {0, 0, 1920, 1080};
    check(widen_layout_rect(r, 1.3125f) && near(r.left, -300) && near(r.right, 2220), "an offset rectangle too");
    r = {-512, 512, 512, -512};
    check(!widen_layout_rect(r, 1.3125f) && near(r.left, -512), "a square layout (into a texture) is left");
    r = {-960, 540, 960, -540};
    check(!widen_layout_rect(r, 1.0f), "16:9 screen: left");
    float lw = 1920.0f;
    check(widen_layout_size(lw, 1080.0f, 2.0f) && near(lw, 3840.0f), "an eui screen's size widened");
    lw = 800.0f;
    check(!widen_layout_size(lw, 600.0f, 2.0f) && near(lw, 800.0f), "an eui size of another shape is left");
    // The panes of a 1280x720 layout on a screen 1.3125 times as wide (21:9): 200 units more at each side.
    const float k = 1.3125f;
    const auto plan = [](PaneView v, float widen, HudPlace place = HudPlace::edges) { return plan_pane(v, 1280, 720, widen, place); };
    constexpr PaneKind pic = PaneKind::picture, win = PaneKind::window;
    const PaneView coins{"StageSceneLayout", "CounterCoin", PaneKind::other, -594, 30, 40}, clock{"StageSceneLayout", "CounterTime", PaneKind::other, 596, 30, 40};
    check(near(plan(coins, k).move, -200) && near(plan(clock, k).move, 200), "edges: the coins and the clock go to theirs");
    check(near(plan(coins, 2).move, -640) && plan(coins, k, HudPlace::centre).move == 0 && plan(coins, 1).move == 0,
          "32:9; in the middle; 16:9");
    check(near(plan({"RootPane", "Item", PaneKind::other, -224, 30, 40}, k).move, -100), "edges: one that comes flying in, by and by");
    check(plan({"RootPane", "Hit", PaneKind::other, -446, 400, 580, 0, 1}, k).move == 0, "the book's pages stay where they can be hit");
    check(plan({"SeasonSelect", "VRIntro", PaneKind::other, -336, 30, 40}, k).move == 0, "a word stays with its button");
    PaneAction a = plan({"WipeFade", "PicWipeFade", pic, 0, 1280, 720}, k, HudPlace::centre);
    check(near(a.width, k) && a.move == 0 && a.scale == 1, "a fade covers the screen, wherever the HUD is");
    a = plan({"RootPane", "PicBaseT", pic, -650, 1300, 300, 0, 1}, k);
    check(near(a.width, k) && near(a.move, -650 * 0.3125f), "a bar measured from its left end widens to both sides");
    check(near(plan({"PauseMenu", "PicFrameB", pic, 0, 1280, 80}, k).width, k), "a bar at the bottom");
    check(plan({"Spotlight_00", "PicLight_00", pic, 0, 1300, 1300}, k).width == 1, "a spotlight stays round");
    a = plan({"Master", "img_bg2P", pic, 400, 800, 900}, k);
    check(near(a.width, k) && near(a.move, 125), "two halves: from the middle to the edge");
    check(plan({"Book", "PicPage", pic, 320, 640, 500}, k).width == 1, "a picture that only happens to be there");
    a = plan({"RootPane", "Curtain", PaneKind::other, 680, 30, 40}, k);
    check(near(a.move, 212.5f) && a.descend, "the curtain comes from beyond the edge");
    a = plan({"CurtainSubOrig", "PicCurtainBase", pic, 300, 1280, 720, 300 * (k - 1), 1}, k);
    check(near(a.width, k) && a.move == 0, "and is as wide as the screen on its way");
    // The pages of the controls while they slide by half a page: each a screen's width from the next, and in its own shape.
    a = plan({"WindowControlInfo", "Mover", PaneKind::other, -640, 32, 32}, k);
    check(near(a.move, -200), "the pages slide by the screen's width");
    check(near(plan({"Mover", "Page_1PHandheld", PaneKind::other, 640, 32, 32, a.move}, k).move, 400), "the next page is beyond the edge");
    check(plan({"Page_1PTV", "img_1PTV", pic, 0, 1280, 720}, k).width == 1, "a drawing with words beside it isn't stretched");
    a = plan({"BorderPane", "BorderWindow", win, 0, 1280, 720}, k);
    check(near(a.width, k) && a.scale == 1, "the frame about the screen");
    for (const float wide : {1.25f, 1.3125f, 2.0f}) {
        a = plan({"WipeContinue", "WinCircle", win, 0, 1536, 1536}, wide);
        check(a.width == 1 && 1536 * a.scale >= 1280 * wide - 0.1f && !a.descend, "a closed round hole covers the screen");
    }
    a = plan({"Focus", "WinCircle", win, 480, 2250, 2250}, k);
    check(a.scale == 1 && a.width == 1 && a.move == 0, "the ring about a page of the book stays its size, at its page");
    check(near(480 - 1125 - a.frame, -840) && plan({"Focus", "WinCircle", win, 480, 2250, 2250}, 1).frame == 0,
          "and the dim about it reaches the screen's other edge");
    // What lies on a picture that covers the screen: a pattern goes on, a drawing goes on mirrored, a round hole stays round.
    PaneView holes{"PauseMenu", "PicPerforationsT", pic, 0, 1312, 8};
    check(plan(holes, k).shown == 1, "a plain ground's texture is as wide as the ground");
    holes.tiled = true;
    a = plan(holes, k);
    check(near(a.width, k) && near(a.shown, k) && !a.mirror, "perforations: more of them, not wider ones");
    a = plan({"WindowBoot", "PicWindowBoot", pic, 0, 1280, 720}, k);
    check(near(a.width, k) && near(a.shown, k) && a.mirror, "the picture at the start covers the screen in its own shape");
    a = plan({"Sky", "PicBGSky", pic, 0, 1280, 720}, 2);
    check(near(a.width, 2) && near(a.shown, kMostMirrored) && a.mirror, "32:9: the castle isn't seen twice");
    a = plan({"Canon", "PicCAiming", pic, 0, 1440, 720}, k);
    check(near(a.shown, k) && !a.mirror, "the cannon's sight stays round");
    {
        float plain[8] = {0, 0, 1, 0, 0, 1, 1, 1}, turned[8] = {1, 1, 0, 1, 1, 0, 0, 0}, side[8] = {1, 0, 1, 1, 0, 0, 0, 1};
        widen_corners(plain, 1.5f), widen_corners(turned, 1.5f), widen_corners(side, 1.5f);
        const auto same = [&](const float (&x)[8], std::array<float, 8> y) { return std::equal(x, x + 8, y.begin(), [&](float one, float other) { return near(one, other); }); };
        check(same(plain, {-0.25f, 0, 1.25f, 0, -0.25f, 1, 1.25f, 1}), "corners: half as much again across, none down");
        check(same(turned, {1.25f, 1, -0.25f, 1, 1.25f, 0, -0.25f, 0}), "corners: a picture drawn the other way round");
        check(same(side, {1, -0.25f, 1, 1.25f, 0, -0.25f, 0, 1.25f}), "corners: a picture lying on its side");
    }
    // The effect textures' pool: the game's 100 MiB at its own area, its measured use (66 MiB) times the area above,
    // limited past the most.
    check(texture_pool_for(1920, 1080) == kGameTexturePool && texture_pool_for(1280, 720) == kGameTexturePool,
          "pool: the game's own at its size or below");
    check(texture_pool_for(2304, 1296) == kGameTexturePool, "pool: the game's own while the use fits in it (120%)");
    check(texture_pool_for(3840, 2160) == 264ull << 20, "pool: four times the use at 200%");
    check(texture_pool_for(10080, 4320) == 1386ull << 20, "pool: 400% at 21:9 needs 1386 MiB");
    check(near(scale_for_pool(16.0f / 9.0f, 4.0f, kMaxTexturePool), 4.0f), "pool: 400% at 16:9 fits");
    check(near(scale_for_pool(21.0f / 9.0f, 4.0f, kMaxTexturePool), 4.0f), "pool: 400% at 21:9 fits");
    const float s329 = scale_for_pool(32.0f / 9.0f, 4.0f, kMaxTexturePool);
    check(s329 < 4.0f && s329 > 3.85f, "pool: 400% at 32:9 is limited (about 395%)");
    {
        const DisplayPlan limited = plan_display(32.0f / 9.0f, s329);
        check(texture_pool_for(limited.width, limited.height) <= kMaxTexturePool, "pool: the limited scale fits");
    }
    {
        const float own = scale_for_pool(0.0f, 2.0f, kGameTexturePool);
        check(own > 1.2f && own < 1.25f, "pool: the game's pool alone holds about 123%");
    }
    // The window grown after the pool was made (or the pool refused: the game's own): the plan fits what there is.
    check(usable_pool(false, 0) == kGameTexturePool && usable_pool(false, 300ull << 20) == kGameTexturePool && usable_pool(true, 300ull << 20) == 300ull << 20,
          "pool: the game's own where there is no other");
    {
        const DisplayPlan before = plan_display(0.0f, pick_scale(0.0f, 1440, 1.0f, false, kMaxTexturePool).scale);
        const uint64_t made = texture_pool_for(before.width, before.height);
        bool fit = true;
        for (const uint64_t pool : {usable_pool(false, 0), usable_pool(true, made)})
            for (const uint32_t height : {720u, 1080u, 1440u, 2160u, 2880u, 4320u})
                for (const float aspect : {0.0f, 1.6f, 21.0f / 9.0f, 32.0f / 9.0f})
                    for (const float factor : {0.5f, 1.0f, 2.0f, 4.0f})
                        for (const bool whole : {false, true}) {
                            const DisplayPlan fitted = plan_display(aspect, pick_scale(aspect, height, factor, whole, pool).scale);
                            fit = fit && fitted.width && fitted.height && texture_pool_for(fitted.width, fitted.height) <= pool;
                        }
        check(fit, "pool: every window's plan fits the pool there is");
    }
    check(near(scale_for_pool(0.0f, 0.5f, kGameTexturePool), 0.5f), "pool: below the game's scale, as asked");
    const float capped = scale_for_pool(0.0f, 1.0f, kGameTexturePool, 1000);
    const DisplayPlan cap_plan = plan_display(0.0f, capped);
    check(capped < 1.0f && cap_plan.width <= 1000 &&
          !plan_fits(plan_display(0.0f, capped + 0.01f), kGameTexturePool, 1000),
          "pool: find the largest safe percentage even below native resolution");
    check(texture_pool_for(UINT32_MAX, UINT32_MAX) == (UINT64_MAX & ~0xfffffull),
          "pool: oversized estimates saturate at the largest whole MiB");
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const DisplayPlan recovered = plan_display(nan, nan);
    check(recovered.width == 1920 && recovered.height == 1080, "display: invalid numeric inputs use the default dimensions");
    check(!plan_fits(plan_display(0.0f, 1.0f, 0), kMaxTexturePool, 16384), "an empty frame buffer is not a usable plan");
    check(blend_for_steps(1e-9f, 3) > 2.9e-9f, "very small exposure rates still accumulate across logic steps");
    // The frame buffer from the picture's area: whole factors for integer scaling, the largest the pool allows.
    {
        const float ultra = 3440.0f / 1440.0f;
        ScalePick pk = pick_scale(ultra, 1440, 4.0f, true, kMaxTexturePool);
        DisplayPlan pp = plan_display(ultra, pk.scale);
        check(near(pk.factor, 3.0f) && pk.limited && near(pk.asked, 4.0f), "pick: 3440x1440 x4 whole is limited to x3");
        check(pp.width == 10320 && pp.height == 4320, "pick: x3 of 3440x1440 is 10320x4320");
        check(texture_pool_for(pp.width, pp.height) == 1419ull << 20, "pick: x3 of 3440x1440 needs 1419 MiB");
        pk = pick_scale(ultra, 1440, 1.0f, true, kMaxTexturePool);
        pp = plan_display(ultra, pk.scale);
        check(near(pk.factor, 1.0f) && !pk.limited && pp.width == 3440 && pp.height == 1440, "pick: x1 is the display");
        pk = pick_scale(ultra, 1440, 0.5f, true, kMaxTexturePool);
        check(near(pk.factor, 1.0f), "pick: whole factors are at least 1");
        pk = pick_scale(ultra, 1440, 4.0f, true, 4096ull << 20);
        pp = plan_display(ultra, pk.scale);
        check(near(pk.factor, 4.0f) && pp.width == 13760 && pp.height == 5760, "pick: x4 with a larger pool: 13760x5760");
        pk = pick_scale(ultra, 1440, 1.5f, false, kMaxTexturePool);
        pp = plan_display(ultra, pk.scale);
        check(near(pk.factor, 1.5f) && !pk.limited && pp.width == 5160 && pp.height == 2160, "pick: 150% of the picture");
        pk = pick_scale(0.0f, 1080, 4.0f, true, kMaxTexturePool);
        pp = plan_display(0.0f, pk.scale);
        check(near(pk.factor, 4.0f) && pp.width == 7680 && pp.height == 4320, "pick: 1920x1080 x4 fits");
        pk = pick_scale(0.0f, 0, 2.0f, false, kMaxTexturePool);
        check(near(pk.scale, 2.0f), "pick: no picture: the game's 1080 lines");
        // The graphics card's largest image: a phone's 2400x1080 at 400% (9600 wide) on a card of 8192.
        const float phone = 2400.0f / 1080.0f;
        pk = pick_scale(phone, 1080, 4.0f, false, kMaxTexturePool, 8192);
        pp = plan_display(phone, pk.scale);
        check(pk.limited && pp.width <= 8192 && pp.height <= 8192 && pp.width > 8000, "pick: kept within 8192 (any factor)");
        pk = pick_scale(phone, 1080, 4.0f, true, kMaxTexturePool, 8192);
        pp = plan_display(phone, pk.scale);
        check(near(pk.factor, 3.0f) && pk.limited && pp.width == 7200, "pick: whole x4 kept to x3 within 8192");
        pk = pick_scale(phone, 1080, 4.0f, false, kMaxTexturePool, 16384);
        check(near(pk.factor, 4.0f) && !pk.limited, "pick: 16384 holds it");
        pk = pick_scale(phone, 1080, 4.0f, false, kMaxTexturePool, 0);
        check(near(pk.factor, 4.0f), "pick: an unknown largest image limits nothing");
    }
    const ScalePick sub_native = pick_scale(0.0f, 1080, 1.0f, true, kGameTexturePool, 1000);
    check(sub_native.limited && sub_native.factor < 1.0f && plan_display(0.0f, sub_native.scale).width <= 1000,
          "pick: fall back to a safe fractional size when a whole factor cannot fit");
    // The 3D scene's buffers follow the frame buffer, the game's dynamic resolution kept.
    check(scene_buffer_size(1920, 1920, 1920) == 1920 && scene_buffer_size(752, 1080, 1080) == 752,
          "scene: the game's own at its frame buffer");
    check(scene_buffer_size(1080, 1080, 720) == 1080, "scene: a small window's in the game's own lines");
    check(scene_buffer_size(1920, 1920, 960, true) == 960 && scene_buffer_size(1080, 1080, 540, true) == 540 &&
              scene_buffer_size(1344, 1920, 960, true) == 672 && scene_buffer_size(8, 1920, 2, true) == 8,
          "scene: smaller with a smaller internal resolution, the game's 70% kept");
    check(scene_buffer_size(1920, 1920, 2560) == 2560 && scene_buffer_size(1080, 1080, 1080) == 1080, "scene: 2560x1080 is only wider");
    // The shadow maps' room in the effect textures' pool.
    check(pool_with_shadows(1920, 1080, 1) == kGameTexturePool, "pool: the game's own shadows need no more");
    for (const auto& [wide, high] : {std::pair{1280u, 720u}, {1920u, 1080u}, {2560u, 1080u}, {3840u, 2160u}, {5760u, 3240u}})
        for (const int scale : {2, 4}) {
            const uint64_t pool = pool_with_shadows(wide, high, scale);
            check(pool <= kMaxTexturePool && shadow_size(2048, scale, shadow_room(pool, wide, high)) == 2048 * scale,
                  "pool: made for the shadows the player chose at the start");
        }
    check(shadow_size(1024, 2, shadow_room(kGameTexturePool, 1920, 1080)) == 2048, "shadows doubled while playing fit the game's pool");
    for (const int game : {1024, 2048})
        for (const int scale : {2, 4}) {
            const uint64_t side = uint64_t(shadow_size(game, scale, shadow_room(kGameTexturePool, 1920, 1080)));
            check(side >= uint64_t(game) && (side == uint64_t(game) || side * side * kShadowBytes + kGameSceneUse <= kGameTexturePool),
                  "shadows chosen while playing stay within the pool there is");
        }
    check(shadow_size(2048, 4, 4096) == 4096 && shadow_size(1024, 4, 0) == 1024, "shadows: the card's largest image, and never under the game's");
    check(scene_buffer_size(1920, 1920, 10320) == 10320 && scene_buffer_size(1080, 1080, 4320) == 4320,
          "scene: x3 at 21:9 is the frame buffer");
    check(scene_buffer_size(1344, 1920, 5760) == 4032 && scene_buffer_size(752, 1080, 3240) == 2256,
          "scene: the game's 70% stays 70%");
    check(scene_buffer_size(1336, 1920, 3440) % 8 == 0 && scene_buffer_size(0, 1920, 3440) == 0,
          "scene: whole 8-pixel blocks, nothing stays nothing");
    {
        // A card that needs 30 ms for a picture of 16.7: down to where it fits, and it stays there.
        SceneShare s;
        const double budget = 1000.0 / 60;
        const auto cost = [&](double whole) { return whole * double(s.value()) * double(s.value()); };
        int changes = 0;
        for (int picture = 0; picture < 6000; ++picture) s.update(cost(30), budget);
        check(cost(30) < 0.9 * budget && s.value() >= 0.6f && s.value() < 0.75f, "adaptive: as small as it has to be");
        const float at = s.value();
        for (int picture = 0; picture < 6000; ++picture) changes += s.update(cost(30), budget) != at ? 1 : 0;
        check(!changes, "adaptive: and no back and forth there");
        for (int picture = 0; picture < 6000; ++picture) s.update(cost(100), budget);
        check(near(s.value(), SceneShare::kLeast), "adaptive: at most half the lines go");
        for (int picture = 0; picture < 6000; ++picture) s.update(cost(5), budget);
        check(near(s.value(), 1.0f), "adaptive: whole again once there is time");
        for (int picture = 0; picture < 600; ++picture) s.update(0, budget);
        check(near(s.value(), 1.0f), "adaptive: a card without timestamps changes nothing");
        // A card whose time jumps between two sizes (no size gives three quarters): it is tried ever more seldom.
        s.reset();
        int moves = 0;
        for (int picture = 0; picture < 60000; ++picture) {
            const float was = s.value();
            moves += s.update(was > 0.75f ? 16.0 : 9.0, budget) != was ? 1 : 0;
        }
        check(moves >= 3 && moves <= 16, "adaptive: a size that didn't last is tried again seldom");
        check(shared_size(1920, 0.7f) == 1344 && shared_size(1080, 0.7f) == 752 && shared_size(1080, 1.0f) == 1080 &&
                  shared_size(8, 0.5f) == 8 && shared_size(0, 0.5f) == 0, "adaptive: whole blocks");
    }
    {
        // Seconds until the player is told that the card is too slow (-1: not in two minutes). `asked`: the card's time.
        const double budget = 1000.0 / 60;
        const auto told = [&](auto&& since, double gpu, bool& asked, int stop_every = 0) {
            CardTooSlow card;
            double ms = 0;
            asked = false;
            for (int picture = 0; ms < 120000; ++picture) {
                const double now = since(picture);
                ms += now;
                if (stop_every && picture % stop_every == 0) card.pause();
                const bool tell = card.look(now, card.asks_card() ? gpu : 0, budget);
                asked = asked || card.asks_card();
                if (tell) return card.asks_card() || card.look(now, gpu, budget) ? -2 : int(ms / 1000);
            }
            return -1;
        };
        bool asked = false;
        const auto steady = [&](double ms) { return [ms](int) { return ms; }; };
        check(told([&](int n) { return n % 5 ? budget : 2 * budget; }, 20, asked) >= 15, "slow card: 20 ms on a 60 Hz display is told");
        check(told(steady(budget), 16.5, asked) == -1 && !asked, "slow card: pictures in time: nothing, and the card isn't asked");
        check(told(steady(30), 5, asked) == -1 && asked, "slow card: late for another reason: nothing");
        check(told(steady(30), 0, asked) == -1, "slow card: its time isn't known: nothing");
        check(told([&](int n) { return n % 600 < 200 ? 30.0 : budget; }, 28, asked) == -1, "slow card: a slow place now and then: nothing");
        check(told([&](int n) { return n % 40 ? budget : 900.0; }, 30, asked) == -1, "slow card: loading isn't counted");
        check(told(steady(25), 24, asked, 200) >= 15, "slow card: told with pauses in between too");
    }
    // The game's pointer: its flag found from kp::isGyroCursorAlwaysOn's code (adrp x8, #0x1006000 at main+0x27dd90;
    // ldrb w0, [x8, #0xe68]), shown for a while after the player points.
    check(gyro_cursor_flag_at(0x27dd90, 0xB0006C48u, 0x3979A100u) == 0x1006e68, "pointer: the flag's address");
    check(gyro_cursor_flag_at(0x27dd90, 0xD503201Fu, 0x3979A100u) == 0, "pointer: other code: none");
    check(!pointer_shown(5'000'000'000, 0), "pointer: hidden before any pointing");
    check(pointer_shown(5'000'000'000, 4'000'000'000) && !pointer_shown(7'000'000'000, 4'000'000'000),
          "pointer: shown for two seconds after pointing");
    // Shadow maps.
    check(shadow_size(1024, 1) == 1024 && shadow_size(1024, 2) == 2048 && shadow_size(1024, 4) == 4096,
          "shadow map 1x, 2x, 4x");
    check(shadow_size(4096, 4) == 8192 && shadow_size(1000, 2) == 2000 && shadow_size(0, 2) == 0,
          "shadow map capped, a multiple of 8, none left none");
    check(shadow_size(INT32_MAX, 4) == 8192 && scene_buffer_size(INT32_MAX, 1, UINT32_MAX) == INT32_MAX,
          "scene and shadow sizes stay inside their integer output ranges");
    mouse_to_stick(20, 0, 40, sx, sy);
    check(near(sx, 0.5f) && near(sy, 0.0f), "mouse to stick");
    mouse_to_stick(400, -400, 40, sx, sy);
    check(near(sx, 1.0f) && near(sy, 1.0f), "the stick is clamped");
}

// What is drawn between two steps, and what counts in a draw.
static void test_between_steps(nx::CPU& c) {
    const auto rate = [&](int fps) {
        Settings s;
        s.frame_rate = fps;
        set_settings(s);
        g_now += 200'000'000;
        call("procFrame", c);
    };
    const auto frame = [&](int fps) {
        g_now += 1'000'000'000 / uint64_t(fps) + 1;
        const int before = n_move;
        call("procFrame", c);
        return n_move - before;
    };

    // The black over a lost try: a count for each step, in frames of two steps and in frames of none.
    for (const int fps : {30, 60, 120, 144}) {
        rate(fps);
        g_hud.fade_on = true;
        g_hud.faded = 0;
        int steps = 0, most = 0, least = 9;
        for (int i = 0; i < fps; ++i) {
            const int n = frame(fps), was = g_hud.faded - steps;
            steps += n;
            most = std::max(most, n), least = std::min(least, n);
            check(was == n, "screen fade: as many counts as the frame has steps");
        }
        check(steps >= 58 && steps <= 61, "screen fade: a second is a second at every rate");
        check(fps != 30 || most == 2, "screen fade: frames of two steps were among them");
        check(fps < 120 || least == 0, "screen fade: frames of no step were among them");
        g_hud.fade_on = false;
    }

    g_hud.ready();
    g_hud.on = true;
    // 60: where the step put them.
    rate(60);
    frame(60);
    frame(60);
    check(g_hud.number_x == g_hud.number.get<float>(0x30), "60 fps: a coin's number where the game has it");

    // 240: the number with the scene, between its places at the last two steps; the cursor ahead of its newest place.
    rate(240);
    g_hud.target_step = 20;
    for (int i = 0; i < 40; ++i) frame(240);
    bool with_scene = true, own = true, smooth = true, ahead = true;
    float last = g_hud.cursor_x;
    for (int i = 0; i < 40; ++i) {
        frame(240);
        const float at = g_hud.number.get<float>(0x30), alpha = last_step().alpha;
        with_scene = with_scene && near(g_hud.number_x, at - g_hud.number_step * (1 - alpha), 0.01) && near(drawn_x, true_x - 10 * (1 - alpha), 0.01);
        own = own && near(std::remainder(at, 12.0f), 0, 0.01);
        smooth = smooth && near(g_hud.cursor_x - last, 5.0f, 0.1);
        ahead = ahead && g_hud.cursor_x >= g_hud.cursor.get<float>(0x30) - 0.01f;
        last = g_hud.cursor_x;
    }
    check(with_scene, "240 fps: a coin's number moves with the scene's camera");
    check(own, "240 fps: the number's own place stays the game's");
    check(smooth, "240 fps: the cursor moves evenly in every frame");
    check(ahead, "240 fps: the cursor is never behind its newest place");
    // The hand stops: the cursor comes to rest.
    g_hud.target_step = 0;
    float furthest = 0;
    for (int i = 0; i < 40; ++i) frame(240), furthest = std::max(furthest, g_hud.cursor_x);
    check(near(g_hud.cursor_x, g_hud.target_x, 0.01) && furthest < g_hud.target_x + 20 / 3.0f,
          "240 fps: the cursor stops where it points, past it by less than a third of a step");

    // A cut, and a jump of the number alone: at once at the new place, with none of the frames between on the way.
    const auto no_way_between = [&](auto&& jump) {
        while (frame(240) == 0) {}
        jump();
        bool there = true;
        while (frame(240) == 0) {}
        do there = there && near(g_hud.number_x, g_hud.number.get<float>(0x30), 0.01);
        while (frame(240) == 0);
        return there;
    };
    check(no_way_between([] { g_hud.cut = 5000; }), "a cut: the number isn't drawn on the way");
    check(no_way_between([] { g_hud.jump = 900; }), "a jump: the number isn't drawn on the way");

    // Without interpolation it stays with the steps.
    Settings s;
    s.frame_rate = 240, s.interpolate = false;
    set_settings(s);
    bool stays = true;
    for (int i = 0; i < 20; ++i) frame(240), stays = stays && g_hud.number_x == g_hud.number.get<float>(0x30);
    check(stays, "240 fps without interpolation: the number where the game has it");
    g_hud.on = false;
    set_settings(Settings{});
    g_now += 16'666'667;
    call("procFrame", c);

    check(near(cursor_next(0, 10, 0, 0), 6) && near(cursor_next(9.5f, 10, 0, 0), 10) && near(cursor_next(0, 10, 5, 10), 9) &&
              near(cursor_next(0, 10, 5, -5), 6),
          "the cursor's next place");
}

static void test_overrides() {
    nx::CPU c_pool{};
    set_up_module();
    const nx::Fn before = entry("procFrame");
    {
        // Another build: nothing taken over, no setting works, and the game keeps its speed whatever the frame rate is.
        check(option_works(Option::hud), "before the start: every setting");
        g_info.ro_size -= 4;
        Settings fast;
        fast.frame_rate = 120;
        set_settings(fast);
        const InstallReport none = install_hooks(&fake_clock);
        check(!none.version && !none.installed && entry("procFrame") == before, "another build: nothing taken over");
        for (int o = 0; o < int(Option::count); ++o) check(!option_works(Option(o)), "another build: the setting is said not to work");
        check(nx::pacing::step_config().grid.num == 60, "another build: 60 frames, the game's speed");
        set_fast_forward(true);
        check(nx::pacing::step_config().grid.num == 60 && !nx::pacing::step_config().fast_forward, "another build: no fast forward");
        g_info.ro_size += 4;
        set_settings({});
    }
    const InstallReport r = install_hooks(&fake_clock);
    check(r.version == g_v130 && r.installed == 51 && r.missing == 0 && r.moved == 0, "all overrides installed");
    // (The course card's place is found in main's data, which this one hasn't: test_course_card.)
    for (int o = 0; o < int(Option::count); ++o) check(option_works(Option(o)) == (Option(o) != Option::course_card), "1.3.0: every setting works");
    // Without the heaps' functions (nothing here has sead's ExpHeap::create) the pool is the game's own.
    {
        uint64_t arg[2] = {0x94b00000, 0};
        c_pool.x[0] = reinterpret_cast<uint64_t>(arg);
        call("frameworkInitialize", c_pool);
        check(framework_root_size == 0x94b00000, "no pool: the root heap is the game's");
        c_pool.x[2] = 0x6400000, c_pool.x[4] = 0x1234;
        call("dynamicTextureAllocatorInit", c_pool);
        check(dta_size == 0x6400000 && dta_heap == 0x1234, "no pool: the allocator's pool is the game's");
    }
    check(entry("procFrame") != before, "procFrame_ taken over");
    auto c = std::make_unique<nx::CPU>();

    // Defaults: the game as it is, one step a frame whatever the clock says.
    for (int i = 0; i < 10; ++i) {
        g_now += 4'000'000;  // 250 fps of clock
        call("procFrame", *c);
    }
    check(n_frames == 10 && n_move == 10 && n_calc == 10 && n_predraw == 10, "defaults: one step per frame");
    check(near(drawn_x, 100.0f), "defaults: the camera is the game's own");
    // A host that makes 40 frames a second at the default 60: the game's 60 steps all the same, drawn once a frame.
    n_frames = n_move = n_calc = n_predraw = 0;
    for (int i = 0; i < 40; ++i) {
        g_now += 25'000'000;
        call("procFrame", *c);
    }
    check(n_frames == 40 && n_move >= 58 && n_move <= 60, "a slow host at 60: the game keeps its speed");
    check(n_calc == n_move && n_predraw == n_frames, "a slow host at 60: controllers each step, graphics each frame");
    g_now += 200'000'000;  // a pause is one step: the tests below start even with the clock
    call("procFrame", *c);

    // 120 fps with interpolation: 60 steps a second, the camera halfway on the frames between.
    Settings s;
    s.frame_rate = 120;
    set_settings(s);
    n_frames = n_move = n_calc = n_predraw = 0;
    int halfway = 0;
    for (int i = 0; i < 120; ++i) {
        g_now += 8'333'334;
        const int moves = n_move;
        call("procFrame", *c);
        if (n_move == moves && near(drawn_x, true_x - 5.0f, 0.6)) ++halfway;
    }
    check(n_frames == 120 && n_move >= 59 && n_move <= 61, "120 fps: 60 steps");
    check(n_calc == n_move, "controllers sampled only on frames that step");
    check(halfway >= 55, "120 fps: draw-only frames see the camera between steps");
    check(n_predraw > n_move, "graphics prepared again after moving the camera");
    check(n_predraw == n_frames, "120 fps: graphics prepared once a frame (a step's preparation waits for its cameras)");
    // The matrix written agrees with the interpolated position.
    const ViewMatrix m = look_at_matrix({g_updater.cam.pos, g_updater.cam.at, g_updater.cam.up});
    check(near(m.m[0][3], g_updater.cam.matrix[0][3], 1e-2), "the written view matrix is the camera's");

    g_now += 37'500'000;
    call("procFrame", *c);
    StepPlan late = last_step();
    check(late.ticks > 1 && near(drawn_x, true_x - 10.0f * (1 - late.alpha), 0.01),
          "120 fps: after catching up, the camera blends across the two newest logic steps");
    g_now += 1'000'000;
    call("procFrame", *c);
    late = last_step();
    check(late.ticks == 0 && near(drawn_x, true_x - 10.0f * (1 - late.alpha), 0.01),
          "120 fps: a draw-only frame after catching up uses the same adjacent camera steps");

    // 120 fps without interpolation: still prepared once a frame (the frames between steps draw too).
    s.interpolate = false;
    set_settings(s);
    n_frames = n_move = n_predraw = 0;
    for (int i = 0; i < 120; ++i) {
        g_now += 8'333'334;
        call("procFrame", *c);
    }
    check(n_move >= 59 && n_move <= 61 && n_predraw == n_frames, "120 fps, no interpolation: prepared every frame");
    s.interpolate = true;

    // 30 fps: two steps every frame (not one: the game would run at half speed), the controllers sampled before
    // each, and no interpolation (every frame lands on a step).
    s.frame_rate = 30;
    set_settings(s);
    n_frames = n_move = n_calc = n_predraw = 0;
    bool own_camera = true;
    for (int i = 0; i < 30; ++i) {
        g_now += 33'333'333 + (i % 2 ? 400'000 : -400'000);  // a little jitter either way
        call("procFrame", *c);
        own_camera = own_camera && near(drawn_x, true_x);
    }
    check(n_frames == 30 && n_move == 60, "30 fps: two steps a frame, 60 a second");
    check(n_calc == n_move, "30 fps: the controllers sampled before each step");
    check(own_camera, "30 fps: the camera is the game's own");
    check(n_predraw == 30, "30 fps: graphics prepared once a frame, after its second step");

    // The auto exposure blends once a step at every rate: after 45 steps from the same start, the exposure drawn is
    // the 60 fps one (30: two blends in one draw; 120: the frames between steps blend that step again, no further).
    auto exposure_after = [&](int fps, int steps) {
        Settings rate;
        rate.frame_rate = fps;
        set_settings(rate);
        g_now += 16'666'667;
        call("procFrame", *c);  // the rate taken
        g_ae_reset = true;
        n_move = 0;
        for (int guard = 0; n_move < steps && guard < 1000; ++guard) {
            g_now += 1'000'000'000 / uint64_t(fps);
            call("procFrame", *c);
        }
        return n_move == steps ? drawn_exposure : -1.0f;
    };
    const float e60 = exposure_after(60, 45), e30 = exposure_after(30, 46), e120 = exposure_after(120, 45);
    const float e60b = exposure_after(60, 46);
    check(e60 > 0.9f && e60 < 1.0f, "exposure: 60 fps blends once a step");
    check(near(e30, e60b, 1e-4), "exposure: 30 fps matches 60 at the same step");
    check(near(e120, e60, 1e-4), "exposure: 120 fps matches 60 at the same step");
    (void)exposure_after(30, 46);
    set_settings(Settings{});
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(GuestAutoExposure::get<float>(g_ae.ae(), 0x870), 0.1f), "exposure: the game's blend rate put back");

    // Back to 60: the cameras are the game's again.
    set_settings(Settings{});
    g_now += 16'666'667;
    call("procFrame", *c);
    const float x_after = g_updater.cam.pos.x;
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(g_updater.cam.pos.x, x_after + 10.0f), "60 fps again: no interpolation left behind");

    // ---- the music's and the effects' volumes, once the game's sound is there
    {
        Settings quiet;
        quiet.music_gain = 0.25f, quiet.effects_gain = 0.5f;
        set_settings(quiet);
        g_now += 16'666'667;
        call("procFrame", *c);
        g_sound.ready();
        const uint64_t table = std::exchange(g_sound.music.table, 0);  // the music's archive a step later than the effects'
        g_now += 16'666'667;
        call("procFrame", *c);
        g_sound.music.table = table;
        g_now += 16'666'667;
        call("procFrame", *c);
        check(g_sound.effects.volume(0) == 0.5f && g_sound.effects.volume(2) == 0.5f && g_sound.music.volume(0) == 0.25f &&
                  g_sound.music.volume(1) == 0.25f && g_sound.music.volume(2) == 1.0f,
              "each archive's players have their own volume, and only those there are");
        set_settings(Settings{});
        g_now += 16'666'667;
        call("procFrame", *c);
        check(g_sound.effects.volume(1) == 1.0f && g_sound.music.volume(1) == 1.0f, "and the game's own again");
    }

    // Ultrawide: the frame buffer and the 3D projections.
    s = Settings{};
    s.display_aspect = 21.0f / 9.0f;
    set_settings(s);
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);
    check(n_agl == 1 && agl_w == 2520 && agl_h == 1080, "initAgl: a 21:9 frame buffer");
    check(agl_hw == 1680 && agl_hh == 720, "initAgl: a 21:9 handheld frame buffer");
    // The internal resolution scales both frame buffers, each from its own size.
    s.display_aspect = 0.0f;
    s.render_scale = 2.0f;
    set_settings(s);
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);
    check(agl_w > 1920 && agl_h > 1080 && texture_pool_for(uint32_t(agl_w), uint32_t(agl_h)) <= kGameTexturePool,
          "initAgl: scale 2 asked with the game's own pool: what fits it");
    set_texture_pool(1, texture_pool_for(3840, 2160));
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);
    --n_agl;
    check(n_agl == 2 && agl_w == 3840 && agl_h == 2160, "initAgl: docked at scale 2");
    check(agl_hw == 2560 && agl_hh == 1440, "initAgl: handheld at scale 2");
    // The glow and the depth of field as wide on the screen as on the console, for the call and in their view only.
    const uint32_t bloom_views = 2;
    const uint64_t bloom_array = reinterpret_cast<uint64_t>(g_bloom.views);
    std::memcpy(g_bloom.b + 0x580, &bloom_views, 4);
    std::memcpy(g_bloom.b + 0x588, &bloom_array, 8);
    g_bloom.scale(0) = g_bloom.scale(1) = 1.0f;
    g_stress[0x948] = 1;
    const uint32_t dof_count = 1;
    const uint64_t dof_list = reinterpret_cast<uint64_t>(g_dof.list);
    g_dof.list[0] = reinterpret_cast<uint64_t>(g_dof.param);
    std::memcpy(g_dof.b + 0x5b0, &dof_count, 4);
    std::memcpy(g_dof.b + 0x5b8, &dof_list, 8);
    g_dof.level() = 1.5f;
    const auto view_effects = [&](uint32_t view, uint32_t w, uint32_t h) {
        c->x[0] = reinterpret_cast<uint64_t>(g_variables.b), c->x[4] = view, c->x[5] = w, c->x[6] = h;
        call("renderVariablesCtor", *c);
        c->x[0] = reinterpret_cast<uint64_t>(g_bloom.b), c->x[2] = view;
        call("bloomDraw", *c);
        c->x[0] = reinterpret_cast<uint64_t>(g_dof.b), c->x[2] = view;
        call("pfxDofDraw", *c);
    };
    view_effects(1, 1920, 1080);
    check(near(bloom_scale[0], 1.0f) && near(bloom_scale[1], 0.5f) && near(dof_level, 2.5f), "effects: as wide at scale 2");
    float& reach = *reinterpret_cast<float*>(g_rays + 0x248);
    reach = 3.0f;
    c->x[0] = reinterpret_cast<uint64_t>(g_rays), c->x[1] = 1;
    call("godRayDraw", *c);
    for (auto& e : g_edges) *reinterpret_cast<uint32_t*>(e + 0x30) = 3840 | 2160 << 16;
    c->x[3] = reinterpret_cast<uint64_t>(g_edges[0]), c->x[4] = reinterpret_cast<uint64_t>(g_edges[1]), c->x[6] = 1;
    c->x[31] = reinterpret_cast<uint64_t>(g_guest_stack + sizeof g_guest_stack);
    call("edgeDrawerDraw", *c);
    constexpr uint32_t kConsole = 1920 | 1080 << 16;
    check(near(rays_reach, 6.0f) && near(reach, 3.0f) && edge_size[0] == kConsole && edge_size[1] == kConsole,
          "effects: rays as long, outlines as wide at scale 2");
    check(vr_eye_size(720) == 680 && vr_eye_size(1080) == 680 && vr_eye_size(2160) == 1360 && !vr_eyes_bytes(680),
          "the goggles' pictures follow the internal resolution, the console's at 100 %");
    view_effects(0, 1920, 1080);
    check(near(bloom_scale[0], 0.5f) && near(dof_level, 2.5f), "effects: the first view by the scene's own lines");
    game_level = 752;
    view_effects(0, 1920, 1080);
    check(near(bloom_scale[0], 0.5f) && near(dof_level, 2.5f), "effects: and by the lines the console has just then");
    game_level = 1080;
    view_effects(1, 680, 680);
    check(near(bloom_scale[1], 1.0f) && near(dof_level, 1.5f), "effects: a picture of another size has the console's lines");
    check(near(g_bloom.scale(0), 1.0f) && near(g_bloom.scale(1), 1.0f) && near(g_dof.level(), 1.5f), "effects: the game's own again");
    check(near(dof_blur_level(1.5f, 0.5f, false), 0.5f) && near(dof_blur_level(0.1f, 0.5f, false), 0.01f) &&
              dof_blur_level(0.0f, 2.0f, false) == 0.0f && dof_blur_level(0.5f, 4.0f, true) < 1.0f &&
              dof_blur_level(1.2f, 0.5f, true) == 1.0f && near(effect_lines(540, 1080), 0.5f) && effect_lines(0, 1080) == 1.0f,
          "effects: a scene of fewer lines, and the levels' limits");
    // At the game's own scale and shape nothing is rewritten; sizes other than the game's own are left alone.
    set_settings(Settings{});
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);
    check(agl_w == 1920 && agl_h == 1080 && agl_hw == 1280 && agl_hh == 720, "initAgl: the game's own at scale 1");
    view_effects(0, 1920, 1080);
    check(near(bloom_scale[0], 1.0f) && near(dof_level, 1.5f), "effects: the game's own at scale 1");
    s.render_scale = 2.0f;
    set_settings(s);
    c->x[4] = 1600, c->x[5] = 900, c->x[6] = 1024, c->x[7] = 576;
    call("initAgl", *c);
    check(agl_w == 1600 && agl_h == 900 && agl_hw == 1024 && agl_hh == 576, "initAgl: other sizes left alone");
    s = Settings{};
    s.display_aspect = 21.0f / 9.0f;
    set_settings(s);
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);  // (the 21:9 plan again, for the projection below)
    set_texture_pool(0, 0);
    c->v[0].f32[0] = 10.0f, c->v[1].f32[0] = 50000.0f, c->v[2].f32[0] = 0.7f, c->v[3].f32[0] = kAspect169;
    g_now += 16'666'667;
    call("procFrame", *c);  // takes the settings
    call("perspectiveSet", *c);
    check(n_proj == 1 && near(proj_aspect, 21.0f / 9.0f) && near(proj_fovy, 0.7f), "the projection is 21:9, Hor+");
    // For the goggles: the lenses' own field of view and shape, whatever the settings say.
    s.fov_scale = 1.2f;
    set_settings(s);
    g_now += 16'666'667;
    call("procFrame", *c);
    nx::g_vr_instance_at = reinterpret_cast<uint64_t>(nx::g_vr_director);
    nx::g_vr_director[0x20] = 1;
    c->v[2].f32[0] = 0.7f, c->v[3].f32[0] = kAspect169;
    call("perspectiveSet", *c);
    check(near(proj_aspect, kAspect169) && near(proj_fovy, 0.7f), "VR: the game's own projection");
    nx::g_vr_director[0x20] = 0;
    c->v[2].f32[0] = 0.7f, c->v[3].f32[0] = kAspect169;
    call("perspectiveSet", *c);
    check(near(proj_aspect, 21.0f / 9.0f) && near(proj_fovy, 0.84f), "and the player's again after it");

    // 16:9: the display buffers, layouts and shadow maps are the game's own.
    const float game_size[2] = {1920.0f, 1080.0f};
    const uint32_t display_size[2] = {1920, 1080};
    c->x[31] = reinterpret_cast<uint64_t>(g_guest_stack + sizeof g_guest_stack);
    set_settings(Settings{});
    std::memcpy(g_framework.b + 0xb4, display_size, sizeof display_size);
    c->x[0] = reinterpret_cast<uint64_t>(g_framework.b);
    call("initializeGraphicsSystem", *c);
    check(near(gfx_w, 1920) && near(gfx_h, 1080), "16:9: the game's display buffers");
    set_up_layout();
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
    call("ui2dLayoutCalculateImpl", *c);
    check(n_layout_calc == 1 && near(calc_corner_x, -594) && near(g_fade.get<float>(0x50), 1280) && calc_iris == 3 && calc_flags == 0,
          "16:9: the layout as it is");
    check(calc_holes[0] == 0 && calc_holes[1] == 1 && calc_sky[1] == 1 && calc_dim_width == 750 && calc_dim_frame == (256 | 256u << 16) &&
              (g_sky.memory[0] & 3) == 0, "16:9: its pictures and windows too");
    call("ui2dLayoutDraw", *c);
    check(n_layout_draw == 1, "the layouts are drawn");
    hide_hud(true);
    call("ui2dLayoutDraw", *c);
    check(n_layout_draw == 1, "the HUD hidden: they aren't");
    hide_hud(false);
    call("ui2dLayoutDraw", *c);
    check(n_layout_draw == 2, "let go: drawn again");
    // 21:9, the HUD at the edges.
    s = Settings{};
    s.display_aspect = 21.0f / 9.0f;
    set_settings(s);
    std::memcpy(g_framework.b + 0xb4, display_size, sizeof display_size);
    c->x[0] = reinterpret_cast<uint64_t>(g_framework.b);
    call("initializeGraphicsSystem", *c);
    check(near(gfx_w, 2520) && near(gfx_h, 1080), "21:9: display buffers 2520x1080");
    const LayoutRect screen{-960, 540, 960, -540};
    c->x[2] = reinterpret_cast<uint64_t>(&screen);
    call("alInitDrawInfo", *c);
    check(sp_seen < c->x[31] && sp_seen % 16 == 0, "the copy is on the guest's stack, aligned");
    check(near(screen.left, -960), "the game's own rectangle is untouched");
    check(near(drawn_rect.left, -1260) && near(drawn_rect.right, 1260) && near(drawn_rect.top, 540),
          "al layouts: a 21:9 projection");
    // Things beside a place in the scene, the cursor and the screen's edges follow it (21:9 is 1.3125 times 16:9).
    float at[2] = {0, 0};
    c->x[0] = reinterpret_cast<uint64_t>(at);
    call("layoutPosFromWorld", *c);
    check(near(at[0], 630.0f), "a number stands at its coin on a wide screen");
    at[0] = 1280.0f;
    c->x[1] = reinterpret_cast<uint64_t>(at);
    g_hud.ready();
    c->x[0] = reinterpret_cast<uint64_t>(g_hud.effect);
    call("touchEffectShow", *c);
    check(near(touch_effect_x, 1480.0f) && at[0] == 1280.0f, "the cursor at the picture's right edge is drawn there");
    c->x[30] = nx::kModuleBase + 0xd5900;
    call("layoutDisplayWidth", *c);
    const uint64_t edge = c->x[0];
    c->x[30] = nx::kModuleBase + 0x127f40;
    call("layoutDisplayWidth", *c);
    check(edge == 1680 && c->x[0] == 1280, "the edges for a player's sign, the game's own width for the cursor");
    c->x[1] = reinterpret_cast<uint64_t>(game_size);
    call("euiSetupDrawInfoOrtho", *c);
    check(near(ortho_w, 2520) && near(ortho_h, 1080), "eui screens: a 21:9 projection");
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
    call("euiLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -794) && near(calc_middle_x, 490), "edges: the coins moved out, a message's button stayed with it");
    check(near(g_fade.get<float>(0x50), 1680), "edges: a fade as wide as the screen");
    check(near(calc_iris, 3 * 1.09375f), "the round hole that closes: large enough to cover the sides");
    check(calc_flags == 0x10, "all matrices calculated anew");
    // 1.3125 times as wide: 0.15625 more at each side. The dim about a page from -840: 65 units (of three each) more a side.
    for (int again = 0; again < 2; ++again) {
        check(near(calc_holes[0], -0.15625f) && near(calc_holes[1], 1.15625f) && (g_holes.memory[0] & 3) == 1, "more perforations, not wider ones");
        check(near(calc_sky[0], -0.15625f) && near(calc_sky[1], 1.15625f) && g_sky.memory[0] == 0x52, "the first picture goes on mirrored");
        check(near(calc_dim_width, 750 + 2 * 65) && calc_dim_frame == (321 | 321u << 16) && near(calc_dim_moved, -1 - 65.0f / 256),
              "the dim's frame reaches the screen's edge, its hole as it was");
        check(g_holes.corners[0] == 0 && g_holes.corners[6] == 1 && g_dim.get<float>(0x50) == 750 && g_dim_frame.moved() == -1 &&
                  g_dim.get<uint32_t>(0xda) == (256 | 256u << 16), "all of it the game's again after the calculation");
        call("ui2dLayoutCalculateImpl", *c);
    }

    check(near(g_corner.get<float>(0x30), -594) && g_iris.get<float>(0x48) == 3 && g_iris.get<float>(0x4c) == 3,
          "the translations and scales are the game's again after the calculation");
    call("ui2dLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -794) && near(g_fade.get<float>(0x50), 1680), "the next frame the same, not twice");
    g_fade.set<float>(0x50, 1280);  // (an animation of its size)
    call("ui2dLayoutCalculateImpl", *c);
    check(near(g_fade.get<float>(0x50), 1680), "a width the game set anew is widened anew");
    // The HUD moved to the middle in the menu and back, on the same layout.
    for (const HudPlace place : {HudPlace::centre, HudPlace::edges, HudPlace::centre}) {
        s.hud = place;
        set_settings(s);
        g_now += 16'666'667;
        call("procFrame", *c);
        c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
        call("ui2dLayoutCalculateImpl", *c);
        check(near(calc_corner_x, place == HudPlace::centre ? -594 : -794) && calc_flags == 0x10 && near(g_fade.get<float>(0x50), 1680),
              "the HUD's place changed while playing; the fade stays wide");
    }
    // Shadow maps: the game's own, or twice.
    const int32_t game_shadow[2] = {1024, 1024};
    c->x[1] = reinterpret_cast<uint64_t>(game_shadow);
    call("shadowMapSetSize", *c);
    check(shadow_w == 1024 && shadow_h == 1024, "shadow map: the game's own by default");
    s.shadow_scale = 2;
    set_settings(s);
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[1] = reinterpret_cast<uint64_t>(game_shadow);
    call("shadowMapSetSize", *c);
    const int room = shadow_size(1024, 2, shadow_room(kGameTexturePool, 2520, 1080));
    check(room > 1700 && shadow_w == room && shadow_h == room && game_shadow[0] == 1024,
          "shadow map: twice the size, as far as the game's own pool goes beside a 21:9 frame buffer");
    s.shadow_scale = 1;
    s.hud = HudPlace::edges;
    set_settings(s);

    // The mouse turns the camera through the right stick, in the next step only.
    s.mouse_camera = true;
    set_settings(s);
    add_mouse_motion(20.0f, 0.0f);
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(stick_seen, 0.75f), "mouse motion adds to the right stick");
    check(camera_held && near(stick_alone, 0.25f), "and counts as held, for the cameras alone");
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(stick_seen, 0.25f), "and is used up");
    s.camera_stick_gain = 2.0f;
    s.invert_camera_x = true;
    stick_input_y = -0.25f;
    set_settings(s);
    add_mouse_motion(10.0f, 0.0f);
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(stick_seen, -0.75f) && near(stick_seen_y, -0.5f), "horizontal inversion applies after mouse and stick are combined");
    s.invert_camera_x = false;
    s.invert_camera_y = true;
    set_settings(s);
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(stick_seen, 0.5f) && near(stick_seen_y, 0.5f), "vertical inversion can be changed while playing");
    add_mouse_motion(std::numeric_limits<float>::quiet_NaN(), 10.0f);
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(stick_seen, 0.5f) && near(stick_seen_y, 0.75f), "one invalid mouse axis preserves the other axis");
    add_mouse_motion(20.0f, 20.0f);
    clear_mouse_motion();
    g_now += 16'666'667;
    call("procFrame", *c);
    check(near(stick_seen, 0.5f) && near(stick_seen_y, 0.5f), "clearing pending mouse motion removes both deltas");

    // The courses' camera: any motion of the mouse, both ways at once, and a stick of any sensitivity.
    s.camera_stick_gain = 1.0f;
    s.invert_camera_y = false;
    set_settings(s);
    stick_input_x = stick_input_y = 0;
    const auto turned = [&](float dx, float dy) {
        poser_at(0xf0) = 10, poser_at(0xf4) = 100, poser_at(0x100) = 20, poser_at(0xe8) = 0, poser_at(0xec) = 60;
        add_mouse_motion(dx, dy);
        g_now += 16'666'667;
        call("procFrame", *c);
        return std::array<float, 2>{poser_at(0xf4) - 100, poser_at(0xf0) - 10};
    };
    auto turn = turned(4, 8);
    check(near(turn[0], -0.15f) && near(turn[1], 0.3f), "mouse camera: a slow motion turns it, both ways at once");
    turn = turned(400, 0);
    check(near(turn[0], -3.0f) && turn[1] == 0, "mouse camera: at most what the picture follows");
    camera_may_turn = false;
    turn = turned(40, 40);
    check(turn[0] == 0 && turn[1] == 0, "mouse camera: not while the game doesn't let it turn");
    camera_may_turn = true;
    turn = turned(0, 0);
    check(turn[0] == 0 && turn[1] == 0, "mouse camera: at rest");
    stick_input_x = 0.8f;
    turn = turned(0, 0);
    check(near(turn[0], -1.2f), "camera stick: the game's own at 100 %");
    s.camera_stick_gain = 0.25f;
    set_settings(s);
    turn = turned(0, 0);
    check(near(turn[0], -0.3f), "camera stick: a quarter as fast at 25 %");
    check(near(camera_pitch(35, 8, 20, 0, 60), 40) && near(camera_pitch(45, 8, 20, 0, 60), 45) && near(camera_pitch(45, -3, 20, 0, 60), 42),
          "camera pitch: the game's limits");
    stick_input_x = 0.25f;

    // The black that closes when a try is lost counts the frames drawn: once for each step.
    int32_t faded = 0;
    c->x[0] = reinterpret_cast<uint64_t>(&faded);
    call("screenFaderUpdate", *c);
    check(faded == 1, "screen fade: one count in a frame of one step");
    stick_input_y = 0.0f;

    s.frame_rate = 30;
    set_settings(s);
    g_now += 33'333'334;
    call("procFrame", *c);  // establish the frame stepper's wall-clock origin
    const int frames_before_pause = n_frames;
    pause_frames(true);
    std::thread guest([&] { call("procFrame", *c); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!frames_parked() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool parked = frames_parked();
    check(parked, "a pause request parks the guest at its frame boundary");
    if (parked) {
        check(n_frames == frames_before_pause, "a parked frame has not run the game");
        g_now += 90'000'000;
    }
    pause_frames(false);
    guest.join();
    check(!frames_parked() && n_frames == frames_before_pause + 1, "resuming releases the parked frame");
    check(last_step().ticks == 1, "resuming starts a fresh game clock without catching up menu time");
    test_photo(*c);
    test_models(*c);
    test_between_steps(*c);
}

static void test_start_stage_request() {
    using R = StageRequest;
    check(parse_stage_request("").kind == R::None && parse_stage_request("  ").kind == R::None, "empty: no request");
    check(parse_stage_request("LIST").kind == R::List, "list, any case");
    const R c = parse_stage_request(" 42 ");
    check(c.kind == R::Course && c.course == 42, "a course id");
    const R ss = parse_stage_request("2-15");
    check(ss.kind == R::SeasonStage && ss.season == 2 && ss.stage == 15, "season-stage");
    const R n = parse_stage_request("PullUpStage");
    check(n.kind == R::Name && n.name == "PullUpStage", "a name");
    check(parse_stage_request("2-x").kind == R::Name, "not two numbers: a name");

    const CourseRow rows[] = {
        {1, 3, 3, 0, "PullUpStage"}, {1, 60, 26, 0, "GameOverStage"}, {2, 60, 53, 0, "GameOverStage"}};
    check(match_course(parse_stage_request("GameOverStage"), rows, 3) == &rows[1], "a repeated name: the first");
    check(match_course(parse_stage_request("2-60"), rows, 3) == &rows[2], "season-stage picks the other");
    check(match_course(parse_stage_request("53"), rows, 3) == &rows[2], "by course id");
    check(match_course(parse_stage_request("pullupstage"), rows, 3) == &rows[0], "a name in another case");
    check(match_course(parse_stage_request("Nowhere"), rows, 3) == nullptr, "unknown: none");
}

static void test_start_stage_goal_reset() {
    const char* const previous = std::getenv("TOAD_START_STAGE");
    const std::string original = previous ? previous : "";
#if defined(_WIN32)
    _putenv_s("TOAD_START_STAGE", "+goal");
#else
    setenv("TOAD_START_STAGE", "+goal", 1);
#endif
    nx::ModuleInfo info{};
    info.text = kTestStarControl;
    info.text_size = kTestStageControl - info.text + 4;
    std::vector<nx::Fn> table(info.text_size / 4);
    const auto entry_at = [&](uint64_t offset) -> nx::Fn& { return table[(offset - info.text) / 4]; };
    const nx::Fn own = +[](nx::CPU&) {};
    entry_at(kTestStarControl) = entry_at(kTestStageControl) = own;
    entry_at(kTestStageAppear) = +[](nx::CPU&) { ++g_test_stage_entries; };
    nx::LoadedModule test_module{};
    test_module.info = &info, test_module.base = nx::kModuleBase, test_module.table = table.data();
    g_test_stage_goal = true;
    install_start_stage(test_module);
#if defined(_WIN32)
    _putenv_s("TOAD_START_STAGE", original.c_str());
#else
    if (original.empty()) unsetenv("TOAD_START_STAGE");
    else setenv("TOAD_START_STAGE", original.c_str(), 1);
#endif
    auto cpu = std::make_unique<nx::CPU>();
    const auto run = [&](uint64_t offset, uint64_t object, int ticks) {
        for (int i = 0; i < ticks; ++i) {
            cpu->x[0] = object;
            entry_at(offset)(*cpu);
        }
    };
    constexpr uint64_t scene = 0x1000, star = 0x2000;
    run(kTestStageAppear, scene, 1);
    run(kTestStageControl, scene, 1499);
    run(kTestStarControl, star, 299);
    check(g_test_stage_wins == 0 && g_test_star_moves == 0, "+goal acts only after its delays");
    run(kTestStageAppear, scene, 1);  // A retry can reuse both guest addresses.
    run(kTestStageControl, scene, 1);
    run(kTestStarControl, star, 1);
    check(g_test_stage_wins == 0 && g_test_star_moves == 0, "+goal restarts both timers after a stage appears again");
    run(kTestStageControl, scene, 1499);
    run(kTestStarControl, star, 299);
    check(g_test_stage_entries == 2 && g_test_stage_wins == 1 && g_test_star_moves == 1,
          "+goal runs the original stage appearance and its full delays still end the retried stage");
    g_test_stage_goal = false;
}

// The sampler list's order: what a shaker sort that swaps neighbours with the greater key first leaves (the game's
// registerSampler_), on made-up lists and, with TOAD_SAMPLER_CASES (written by TOAD_SAMPLER_HOOK=verify), on the
// lists the game sorted and the order it left them in.
static void shaker_sort(std::vector<uint64_t>& v, const std::vector<uint16_t>& key) {
    size_t lo = 0, hi = v.size();
    bool swapped = true;
    while (swapped && lo + 1 < hi) {
        swapped = false;
        for (size_t i = lo; i + 1 < hi; ++i)
            if (key[v[i]] > key[v[i + 1]]) std::swap(v[i], v[i + 1]), swapped = true;
        --hi;
        for (size_t i = hi; i > lo + 1; --i)
            if (key[v[i - 2]] > key[v[i - 1]]) std::swap(v[i - 2], v[i - 1]), swapped = true;
        ++lo;
    }
}

static void test_sampler_order() {
    using nx::game::samplers::sort_stable_by_key;
    std::mt19937 rng(1066);
    int bad = 0;
    for (int t = 0; t < 3000; ++t) {
        const size_t n = rng() % 300;
        const uint16_t range = uint16_t(t % 3 == 0 ? 4 : t % 3 == 1 ? 64 : 65535);
        std::vector<uint16_t> key(n);
        for (uint16_t& k : key) k = uint16_t(rng() % range);
        std::vector<uint64_t> v(n);
        for (size_t i = 0; i < n; ++i) v[i] = i;
        if (t % 2 && n > 1) {  // as the game has it: in order, then one appended or one key changed
            std::stable_sort(v.begin(), v.end(), [&](uint64_t a, uint64_t b) { return key[a] < key[b]; });
            key[v[rng() % n]] = uint16_t(rng() % range);
        }
        std::vector<uint64_t> ref = v;
        shaker_sort(ref, key);
        sort_stable_by_key(v.data(), n, [&](uint64_t p) { return key[p]; });
        if (v != ref) ++bad;
    }
    check(bad == 0, "sampler list: the same order as the shaker sort");

    // registerSampler_'s case: a list in order, then one entry appended or given another key, placed by bisection.
    using nx::game::samplers::place_entry;
    int bad_place = 0, misses = 0;
    for (int t = 0; t < 20000; ++t) {
        const size_t n = 1 + rng() % 200;
        const uint16_t range = uint16_t(t % 3 == 0 ? 3 : t % 3 == 1 ? 50 : 65535);
        std::vector<uint16_t> key(n);
        for (uint16_t& k : key) k = uint16_t(rng() % range);
        std::vector<uint64_t> v(n);
        for (size_t i = 0; i < n; ++i) v[i] = i;
        const bool appended = t % 2 == 0;
        const uint64_t e = appended ? n - 1 : rng() % n;
        if (appended) {
            std::stable_sort(v.begin(), v.end() - 1, [&](uint64_t a, uint64_t b) { return key[a] < key[b]; });
        } else {
            std::stable_sort(v.begin(), v.end(), [&](uint64_t a, uint64_t b) { return key[a] < key[b]; });
        }
        const uint16_t old_key = key[e];
        key[e] = uint16_t(rng() % range);
        std::vector<uint64_t> ref = v;
        shaker_sort(ref, key);
        const size_t moved = place_entry(v.data(), n, e, appended, old_key, [&](uint64_t q) { return key[q]; });
        if (moved == SIZE_MAX) ++misses;
        else if (v != ref) ++bad_place;
    }
    check(misses == 0 && bad_place == 0, "sampler list: one entry placed by bisection, as the shaker sort leaves it");
    std::vector<uint64_t> w = {0, 1, 2};
    const std::vector<uint16_t> wk = {5, 1, 9};  // entry 0, old key 7, would be at the end
    check(place_entry(w.data(), 3, 0, false, 7, [&](uint64_t q) { return wk[q]; }) == SIZE_MAX,
          "sampler list: an entry not where its old key says is reported");

    const char* path = std::getenv("TOAD_SAMPLER_CASES");
    if (!path || !*path) return;
    std::ifstream f(path);
    check(bool(f), "TOAD_SAMPLER_CASES readable");
    std::string line;
    int cases = 0, differ = 0;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        size_t n = 0;
        in >> n;
        std::vector<uint16_t> key(n);
        for (uint16_t& k : key) in >> k;
        std::string colon;
        in >> colon;
        std::vector<uint64_t> game(n), v(n);
        for (uint64_t& g : game) in >> g;
        for (size_t i = 0; i < n; ++i) v[i] = i;
        sort_stable_by_key(v.data(), n, [&](uint64_t p) { return key[p]; });
        ++cases;
        if (!in || colon != ":" || v != game) ++differ;
    }
    std::printf("game_test: %d recorded sampler lists, %d in another order\n", cases, differ);
    check(cases > 0 && differ == 0, "sampler list: the game's order on every recorded list");
}

// The unpacking of the game's files against the same done a byte at a time, as the game's streamDecomp does it.
static int32_t plain_stream(nx::game::szs::Context& c, const uint8_t* from, uint32_t size) {
    while (c.left > 0 && size) {
        uint32_t n = 0;
        if (c.step == 0) {
            if (!c.mask) {
                c.flags = *from++, c.mask = 0x80;
                if (!--size) break;
            }
            const bool plain = c.flags & c.mask;
            c.mask = uint8_t(c.mask >> 1), --size;
            if (plain) *c.to++ = *from++, --c.left;
            else c.high = *from++, c.step = 1;
            continue;
        }
        if (c.step == 1) {
            c.distance = uint16_t(((c.high & 0xF) << 8 | *from++) + 1), --size;
            if (!(c.high >> 4)) {
                c.step = 2;
                continue;
            }
            n = (c.high >> 4) + 2u;
        } else {
            n = *from++ + 0x12u, --size;
        }
        if (n > uint32_t(c.left)) {
            if (!c.limit) return -2;
            n = uint32_t(c.left);
        }
        c.step = 0, c.left -= int32_t(n);
        for (; n; --n, ++c.to) *c.to = *(c.to - c.distance);
    }
    return c.left == 0 && size > 0x20 && !c.limit ? -1 : c.left;
}

static void test_szs() {
    using namespace nx::game;
    std::mt19937 rng(196608);
    int bad = 0, whole = 0, past = 0;
    for (int t = 0; t < 400; ++t) {
        // Made-up data: runs of bytes as they are and copies of every length and distance.
        std::vector<uint8_t> packed = {'Y', 'a', 'z', '0', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        size_t out = 0;
        const size_t want = t < 40 ? size_t(t) : rng() % 60000;
        const unsigned plain = t % 3 == 0 ? 50 : t % 3 == 1 ? 90 : 15;
        while (out < want) {
            const size_t at = packed.size();
            packed.push_back(0);
            for (int k = 0; k < 8 && out < want; ++k) {
                if (out == 0 || rng() % 100 < plain) {
                    packed[at] |= uint8_t(0x80 >> k);
                    packed.push_back(uint8_t(rng()));
                    ++out;
                    continue;
                }
                const size_t distance = 1 + rng() % std::min<size_t>(out, rng() % 2 ? 20 : 4096);
                const size_t n = rng() % 3 ? 3 + rng() % 15 : 18 + rng() % 256;
                packed.push_back(uint8_t((n < 18 ? n - 2 : 0) << 4 | (distance - 1) >> 8));
                packed.push_back(uint8_t(distance - 1));
                if (n >= 18) packed.push_back(uint8_t(n - 18));
                out += n;
            }
        }
        for (int k = 0; k < 4; ++k) packed[size_t(4 + k)] = uint8_t(out >> (24 - 8 * k));
        const size_t limit = t % 5 == 0 && out ? 1 + rng() % out : 0, size = limit ? limit : out;
        std::vector<uint8_t> a(size + 64, 0xAA), b = a;
        szs::Context x{a.data(), int32_t(size), int32_t(limit), 0, 0, 0, 0, 0, 0}, y = x;
        y.to = b.data();
        const uint32_t most = t % 4 == 0 ? 7 : t % 4 == 1 ? 300 : 70000;
        for (size_t at = 16; at < packed.size();) {  // in pieces, cut anywhere; the piece alone in its memory
            const auto n = uint32_t(std::min<size_t>(1 + rng() % most, packed.size() - at));
            const std::vector<uint8_t> piece(packed.begin() + ptrdiff_t(at), packed.begin() + ptrdiff_t(at + n));
            const int32_t r = szs::stream(x, piece.data(), n), s = plain_stream(y, piece.data(), n);
            if (r != s || x.to - a.data() != y.to - b.data() || x.left != y.left || x.mask != y.mask || x.step != y.step ||
                (x.mask && x.flags != y.flags) || (x.step && x.high != y.high) || (x.step == 2 && x.distance != y.distance))
                ++bad;
            at += n;
            if (r <= 0) break;
        }
        if (a != b) ++bad;
        if (!limit) {
            std::vector<uint8_t> d(size + 64, 0xAA);
            const std::vector<uint8_t> alone(packed);
            if (szs::decode(d.data(), alone.data()) != size || d != b) ++whole;
        }
        // A size smaller than the data says: nothing past it.
        if (size > 1) {
            std::vector<uint8_t> cut(packed), d(size + 64, 0xAA);
            const size_t less = 1 + rng() % (size - 1);
            for (int k = 0; k < 4; ++k) cut[size_t(4 + k)] = uint8_t(less >> (24 - 8 * k));
            szs::decode(d.data(), cut.data());
            if (!std::equal(d.begin(), d.begin() + ptrdiff_t(less), b.begin()) ||
                std::any_of(d.begin() + ptrdiff_t(less), d.end(), [](uint8_t v) { return v != 0xAA; }))
                ++past;
        }
    }
    check(bad == 0, "packed files: pieces unpacked as a byte at a time");
    check(whole == 0, "packed files: whole, the same");
    check(past == 0, "packed files: nothing past the size a file says");
    uint8_t to[8] = {1, 2};
    const uint8_t over[] = {0x00, 0xF0, 0x00};
    szs::Context c{to + 2, 6, 0, 0, 0, 0, 0, 0, 0};
    check(szs::stream(c, over, 3) == -2, "packed files: a copy past the end refused");
    std::vector<uint8_t> tail(40, 0xFF);
    c = {to, 2, 0, 0, 0, 0, 0, 0, 0};
    check(szs::stream(c, tail.data(), 40) == -1, "packed files: more after the end than padding");
}

// The card with a course's name: the nerve's count set on, only where asked for and only once it stood a while.
static void test_course_card() {
    constexpr uint64_t kNerve = 0xfafa78, kExecute = 0xf18a0;
    std::vector<uint8_t> image(kNerve + 0x100);
    std::vector<nx::Fn> table(kExecute / 4 + 1);
    nx::ModuleInfo info{};
    nx::LoadedModule m{};
    m.info = &info, m.base = reinterpret_cast<uint64_t>(image.data()), m.size = image.size(), m.table = table.data();
    static int runs = 0;
    const nx::Fn own = +[](nx::CPU&) { ++runs; };
    table.back() = own;
    const auto put = [&](uint64_t at, uint64_t v) { std::memcpy(image.data() + at, &v, 8); };
    put(kNerve, m.base + kNerve - 0x10), put(kNerve - 0x10, m.base + kExecute + 4);
    check(!install_course_card(m) && table.back() == own, "course card: another function there: left alone");
    put(kNerve - 0x10, m.base + kExecute);
    check(install_course_card(m) && table.back() != own, "course card: taken over");
    const nx::Fn taken = table.back();
    check(install_course_card(m) && table.back() == taken, "course card: once");
    m.size = kNerve;
    check(!install_course_card(m), "course card: a smaller main: not read");
    m.size = image.size(), table.back() = own, install_course_card(m);

    alignas(8) uint8_t keeper[0x28];
    const auto stands = [&](int frames) {  // al::NerveKeeper::update: the nerve, then the count
        std::memset(keeper, 0, sizeof keeper);
        int32_t step = 0;
        for (int k = 0; k < frames; ++k) {
            nx::CPU c{};
            c.x[1] = reinterpret_cast<uint64_t>(keeper);
            table.back()(c);
            std::memcpy(&step, keeper + 0x18, 4);
            ++step;
            std::memcpy(keeper + 0x18, &step, 4);
        }
        return step;
    };
    const auto choose = [](bool on) {
        Settings s;
        s.short_course_card = on;
        set_settings(s);
        g_now += 16'666'667;
        nx::CPU c{};
        call("procFrame", c);
    };
    runs = 0;
    choose(false);
    check(stands(149) == 149 && runs == 149, "course card: the game's own time unless asked");
    choose(true);
    check(stands(30) == 30, "course card: half a second at least");
    check(stands(31) >= 210 && stands(400) < 700, "course card: then the course may begin");
    choose(false);
}

// The panes a wide screen widened: none twice, one set anew again, and hours of new layouts cost no more than their own panes.
void test_widened_panes() {
    WidenedPanes panes;
    std::unordered_map<uint64_t, float> memory;
    size_t looks = 0;
    const auto width_of = [&](uint64_t p) { return ++looks, memory[p]; };
    const auto draw = [&](uint64_t p) {
        const float there = memory[p];
        if (panes.was(p, there)) return false;
        panes.remember(p, there, there * 1.5f, width_of);
        memory[p] = there * 1.5f;
        return true;
    };
    memory[1] = 100;
    check(draw(1) && !draw(1) && memory[1] == 150 && panes.was(1, 150) == 100.0f, "panes: widened once");
    memory[1] = 90;
    check(draw(1) && memory[1] == 135 && panes.was(1, 135) == 90.0f, "panes: a width set anew is widened anew");
    // Layouts that went and whose memory nothing uses again.
    constexpr size_t kGone = 3 * WidenedPanes::kMost;
    size_t widened = 0;
    for (uint64_t p = 2; p < 2 + kGone; ++p) memory[p] = 64, widened += draw(p);
    check(widened == kGone && looks <= 2 * kGone && !draw(1) && !draw(kGone), "panes: remembering many costs little for each");
    // And once it is used again, they are forgotten.
    for (auto& [p, w] : memory) w = p == 1 ? w : 7;
    for (uint64_t p = 1; p <= 4 * WidenedPanes::kMost; ++p) memory[kGone + 100 + p] = 64, draw(kGone + 100 + p);
    check(panes.size() < 5 * WidenedPanes::kMost && panes.was(1, 135) == 90.0f && !panes.was(5, 7), "panes: those gone are forgotten, those there kept");
}

int main() {
    test_szs();
    test_widened_panes();
    test_table();
    test_start_stage_request();
    test_sampler_order();
    test_dispatched_list();
    test_native();
    test_fixed_step();
    test_camera_math();
    test_bones();
    test_display();
    test_overrides();
    test_course_card();
    test_start_stage_goal_reset();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("game_test: ok\n");
    return 0;
}
