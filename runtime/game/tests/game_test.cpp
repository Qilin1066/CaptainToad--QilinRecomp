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
#include <vector>

#include <nx/cpu.h>
#include <nx/module.h>
#include <nx/runtime.h>

#include "nx/game/hooks.h"
#include "nx/game/overrides.h"
#include "nx/game/pacing.h"
#include "nx/game/start_stage.h"
#include "nx/game/samplers.h"
#include "nx/game/view.h"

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
}  // namespace

namespace nx {
void log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}
uint64_t find_symbol(const char* name) {
    if (!g_v130) return 0;
    for (const HookSite& s : g_v130->sites)
        if (std::strcmp(s.symbol, name) == 0) return kModuleBase + s.offset;
    return 0;
}
const LoadedModule* module_at(uint64_t addr) { return addr == kModuleBase ? &g_main : nullptr; }
void flush_log() {}
// Only the registerSampler_ override calls game code by address, and nothing here runs it (it needs the game's
// memory; TOAD_SAMPLER_HOOK=verify checks it against the game's own).
void call(CPU&, uint64_t target) { std::fprintf(stderr, "FAIL: nx::call(%#llx)\n", static_cast<unsigned long long>(target)); std::abort(); }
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
};
static_assert(offsetof(GuestUpdater, cam) == 0x28 && offsetof(GuestCamera, pos) == 0x38 &&
              offsetof(GuestCamera, at) == 0x44 && offsetof(GuestCamera, up) == 0x50);
struct GuestDirector {
    const int32_t* views;
    GuestUpdater* const* updaters;
};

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

int n_frames = 0, n_calc = 0, n_move = 0, n_predraw = 0, n_agl = 0, n_proj = 0;
float drawn_x = 0.0f;          // the camera's x when the frame was drawn
float true_x = 0.0f;           // the camera's x as the game last stepped it
uint32_t agl_w = 0, agl_h = 0, agl_hw = 0, agl_hh = 0;  // what initAgl was given: docked, handheld
float proj_aspect = 0.0f, proj_fovy = 0.0f;
float stick_seen = 0.0f, stick_seen_y = 0.0f, stick_input_y = 0.0f;

void game_proc_frame(nx::CPU& c) {
    ++n_frames;
    call("controllerMgrCalc", c);
    c.x[0] = 0x5000;  // GameSystem*
    call("gameSystemMovement", c);
    drawn_x = g_updater.cam.pos.x;
    drawn_exposure = g_ae.draw();
}
void game_controller_calc(nx::CPU&) { ++n_calc; }
void game_movement(nx::CPU& c) {
    ++n_move;
    check(c.x[0] == 0x5000, "movement gets its GameSystem every step");
    if (g_ae_reset) g_ae.reset(), g_ae_reset = false;
    g_ae.movement();
    g_updater.cam.pos.x += 10.0f;
    g_updater.cam.at.x += 10.0f;
    true_x = g_updater.cam.pos.x;
    const ViewMatrix vm = look_at_matrix({g_updater.cam.pos, g_updater.cam.at, g_updater.cam.up});
    std::memcpy(g_updater.cam.matrix, vm.m, sizeof vm.m);  // as sead::LookAtCamera::doUpdateMatrix
    c.x[0] = reinterpret_cast<uint64_t>(&g_director);
    call("cameraDirectorUpdate", c);
    c.x[0] = g_kit_obj;
    call("kitPreDrawGraphics", c);
    call("getRightStick", c);
    stick_seen = c.v[0].f32[0];
    stick_seen_y = c.v[1].f32[0];
}
void game_director_update(nx::CPU&) {}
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
    c.v[0].f32[0] = 0.25f;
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
    uint8_t b[0x100] = {};
    uint64_t addr() const { return reinterpret_cast<uint64_t>(b); }
    template <class T> T get(size_t o) const { T v; std::memcpy(&v, b + o, sizeof v); return v; }
    template <class T> void set(size_t o, T v) { std::memcpy(b + o, &v, sizeof v); }
    void init(float x, float w, float h, int origin_h = 0) {
        set<float>(0x30, x);
        set<float>(0x48, 1.0f), set<float>(0x4c, 1.0f);
        set<float>(0x50, w), set<float>(0x54, h);
        set<uint8_t>(0x5b, uint8_t(origin_h << 4));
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
GuestPane g_root, g_corner, g_middle, g_anchored, g_fade, g_frame, g_frame_corner;
GuestLayout g_layout;
float calc_corner_x = 0, calc_middle_x = 0, calc_frame_corner_x = 0;
int n_layout_calc = 0;
void game_layout_calc(nx::CPU& c) {
    ++n_layout_calc;
    check(c.x[0] == reinterpret_cast<uint64_t>(g_layout.b), "CalculateImpl gets its layout");
    calc_corner_x = g_corner.get<float>(0x30);
    calc_middle_x = g_middle.get<float>(0x30);
    calc_frame_corner_x = g_frame_corner.get<float>(0x30);
}
void set_up_layout() {
    g_root.init(0, 1920, 1080);
    g_corner.init(-800, 200, 100);        // a counter in the top-left corner, measured from the centre
    g_middle.init(100, 300, 100);         // a message near the middle
    g_anchored.init(120, 200, 100, 2);    // anchored to the right edge by the layout itself
    g_fade.init(0, 1920, 1080);           // a full-screen fade
    g_frame.init(0, 1920, 1080);          // a full-screen container ...
    g_frame_corner.init(700, 300, 100);   // ... with a pane at its right side
    link_children(g_root, {&g_corner, &g_middle, &g_anchored, &g_fade, &g_frame});
    link_children(g_frame, {&g_frame_corner});
    const uint64_t root = g_root.addr();
    const float size[2] = {1920.0f, 1080.0f};
    std::memcpy(g_layout.b + 0x18, &root, 8);
    std::memcpy(g_layout.b + 0x28, size, 8);
}
alignas(16) uint8_t g_guest_stack[4096];

// The root heap's size and the effect textures' pool, as the game's own functions were given them.
uint64_t framework_root_size = 0, dta_size = 0, dta_heap = 0;
void game_framework_initialize(nx::CPU& c) { framework_root_size = *reinterpret_cast<const uint64_t*>(c.x[0]); }
struct GuestBloom {  // agl::pfx::Bloom's per-view contexts: count +0x580, array +0x588
    alignas(8) uint8_t b[0x590]{};
    alignas(8) uint8_t views[2][0xc98]{};
    float& scale(int view) { return *reinterpret_cast<float*>(views[view] + 0xc50); }
} g_bloom;
float bloom_scale[2] = {};
void game_bloom_draw(nx::CPU&) { bloom_scale[0] = g_bloom.scale(0), bloom_scale[1] = g_bloom.scale(1); }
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
    entry("initializeGraphicsSystem") = &game_init_graphics;
    entry("alInitDrawInfo") = &game_init_draw_info;
    entry("euiSetupDrawInfoOrtho") = &game_setup_ortho;
    entry("shadowMapSetSize") = &game_shadow_set_size;
    entry("ui2dLayoutCalculateImpl") = &game_layout_calc;
    entry("euiLayoutCalculateImpl") = &game_layout_calc;
    entry("frameworkInitialize") = &game_framework_initialize;
    entry("dynamicTextureAllocatorInit") = &game_dta_initialize;
    entry("bloomDraw") = &game_bloom_draw;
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
    check(overrides == 23, "twenty-three overrides");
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
        check(found, "dispatched: an override of the table");
        ++rows;
    }
    check(rows == 18, "dispatched: the eighteen directly called overrides");
#endif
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
    auto rolled = b;
    rolled.up = {0, -1, 0};
    check(!lerp_camera(a, rolled, 0.5f, out) && near(out.up.y, -1.0f), "opposite up vectors do not collapse at the midpoint");
    check(!lerp_camera(a, b, std::numeric_limits<float>::quiet_NaN(), out) && near(out.pos.x, b.pos.x),
          "invalid interpolation time leaves the current camera intact");
    auto collapsed = b;
    collapsed.at = collapsed.pos;
    check(!lerp_camera(a, collapsed, 0.5f, out), "a camera with no viewing direction is not interpolated");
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
    // The panes: on a screen 1.3125 times as wide (21:9) the extra is 600 units, 300 at each side.
    const float k = 1.3125f;
    PaneAction a = layout_pane({-800, 200, 100, 0, false}, 1920, 1080, k, HudPlace::edges);
    check(near(a.shift, -300.0f) && !a.widen, "edges: a pane at the left moves 300 to the left");
    a = layout_pane({700, 200, 100, 0, false}, 1920, 1080, k, HudPlace::edges);
    check(near(a.shift, 300.0f), "edges: a pane at the right moves right");
    a = layout_pane({100, 300, 100, 0, false}, 1920, 1080, k, HudPlace::edges);
    check(a.shift == 0.0f, "edges: a pane near the middle stays");
    a = layout_pane({-700, 1200, 100, 0, false}, 1920, 1080, k, HudPlace::edges);
    check(a.shift == 0.0f, "edges: a bar wider than half the screen stays");
    a = layout_pane({-800, 200, 100, 1, false}, 1920, 1080, k, HudPlace::edges);
    check(a.shift == 0.0f, "edges: a pane anchored to a side follows its parent instead");
    a = layout_pane({-800, 200, 100, 0, false}, 1920, 1080, k, HudPlace::centre);
    check(a.shift == 0.0f, "centre: nothing moves");
    a = layout_pane({0, 1920, 1080, 0, false}, 1920, 1080, k, HudPlace::centre);
    check(a.widen && !a.descend, "centre: a full-screen overlay still covers the screen");
    a = layout_pane({0, 1920, 1080, 0, true}, 1920, 1080, k, HudPlace::centre);
    check(!a.widen && !a.descend, "centre: a full-screen container keeps its panes in the middle");
    a = layout_pane({0, 1920, 1080, 0, true}, 1920, 1080, k, HudPlace::edges);
    check(a.widen && a.descend, "edges: a full-screen container widens and its panes are looked at");
    a = layout_pane({-800, 200, 100, 0, false}, 1920, 1080, 1.0f, HudPlace::edges);
    check(a.shift == 0.0f && !a.widen, "16:9: nothing");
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
    check(scene_buffer_size(1920, 1920, 1920) == 1920 && scene_buffer_size(1080, 1080, 720) == 1080,
          "scene: the game's own at its frame buffer or below");
    check(scene_buffer_size(1920, 1920, 10320) == 10320 && scene_buffer_size(1080, 1080, 4320) == 4320,
          "scene: x3 at 21:9 is the frame buffer");
    check(scene_buffer_size(1344, 1920, 5760) == 4032 && scene_buffer_size(752, 1080, 3240) == 2256,
          "scene: the game's 70% stays 70%");
    check(scene_buffer_size(1336, 1920, 3440) % 8 == 0 && scene_buffer_size(0, 1920, 3440) == 0,
          "scene: whole 8-pixel blocks, nothing stays nothing");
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

static void test_overrides() {
    nx::CPU c_pool{};
    set_up_module();
    const nx::Fn before = entry("procFrame");
    const InstallReport r = install_hooks(&fake_clock);
    check(r.version == g_v130 && r.installed == 23 && r.missing == 0 && r.moved == 0, "all overrides installed");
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
    check(n_agl == 2 && agl_w == 3840 && agl_h == 2160, "initAgl: docked at scale 2");
    check(agl_hw == 2560 && agl_hh == 1440, "initAgl: handheld at scale 2");
    // The glow's samples as far apart on the screen as on the console, for the call and in its view only.
    const uint32_t bloom_views = 2;
    const uint64_t bloom_array = reinterpret_cast<uint64_t>(g_bloom.views);
    std::memcpy(g_bloom.b + 0x580, &bloom_views, 4);
    std::memcpy(g_bloom.b + 0x588, &bloom_array, 8);
    g_bloom.scale(0) = g_bloom.scale(1) = 1.0f;
    c->x[0] = reinterpret_cast<uint64_t>(g_bloom.b), c->x[2] = 1;
    call("bloomDraw", *c);
    check(near(bloom_scale[0], 1.0f) && near(bloom_scale[1], 0.5f), "glow: measured in the console's lines at scale 2");
    check(near(g_bloom.scale(1), 1.0f), "glow: the view's scale is the game's again");
    // At the game's own scale and shape nothing is rewritten; sizes other than the game's own are left alone.
    set_settings(Settings{});
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);
    check(agl_w == 1920 && agl_h == 1080 && agl_hw == 1280 && agl_hh == 720, "initAgl: the game's own at scale 1");
    c->x[0] = reinterpret_cast<uint64_t>(g_bloom.b), c->x[2] = 1;
    call("bloomDraw", *c);
    check(near(bloom_scale[1], 1.0f), "glow: the game's own at scale 1");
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
    c->v[0].f32[0] = 10.0f, c->v[1].f32[0] = 50000.0f, c->v[2].f32[0] = 0.7f, c->v[3].f32[0] = kAspect169;
    g_now += 16'666'667;
    call("procFrame", *c);  // takes the settings
    call("perspectiveSet", *c);
    check(n_proj == 1 && near(proj_aspect, 21.0f / 9.0f) && near(proj_fovy, 0.7f), "the projection is 21:9, Hor+");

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
    check(n_layout_calc == 1 && near(calc_corner_x, -800) && near(g_root.get<float>(0x50), 1920),
          "16:9: the layout as it is");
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
    c->x[1] = reinterpret_cast<uint64_t>(game_size);
    call("euiSetupDrawInfoOrtho", *c);
    check(near(ortho_w, 2520) && near(ortho_h, 1080), "eui screens: a 21:9 projection");
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
    call("euiLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -1100) && near(calc_middle_x, 100), "edges: the corner moved out, the middle stayed");
    check(near(g_root.get<float>(0x50), 2520) && near(g_frame.get<float>(0x50), 2520) &&
              near(g_fade.get<float>(0x50), 2520),
          "edges: the root, the container and the fade as wide as the screen");
    check(near(calc_frame_corner_x, 1000), "edges: a container's side pane moved out too");
    check(near(g_corner.get<float>(0x30), -800) && near(g_frame_corner.get<float>(0x30), 700),
          "the translations are the game's again after the calculation");
    call("ui2dLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -1100) && near(g_root.get<float>(0x50), 2520), "the next frame the same, not twice");
    // The HUD moved to the middle in the menu, on the same layout: the edges' widths go back, the fade stays wide.
    s.hud = HudPlace::centre;
    set_settings(s);
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
    call("ui2dLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -800) && near(g_root.get<float>(0x50), 1920) && near(g_frame.get<float>(0x50), 1920) &&
              near(g_fade.get<float>(0x50), 2520),
          "edges to centre while playing: the layout as centred");
    s.hud = HudPlace::edges;
    set_settings(s);
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
    call("ui2dLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -1100) && near(g_root.get<float>(0x50), 2520) && near(g_frame.get<float>(0x50), 2520),
          "and back to the edges");
    // Centred: nothing moves; a fresh layout's fade still covers the screen, its container does not widen.
    s.hud = HudPlace::centre;
    set_settings(s);
    set_up_layout();
    g_now += 16'666'667;
    call("procFrame", *c);
    c->x[0] = reinterpret_cast<uint64_t>(g_layout.b);
    call("ui2dLayoutCalculateImpl", *c);
    check(near(calc_corner_x, -800) && near(calc_frame_corner_x, 700), "centre: the HUD stays in the middle");
    check(near(g_root.get<float>(0x50), 1920) && near(g_frame.get<float>(0x50), 1920) &&
              near(g_fade.get<float>(0x50), 2520),
          "centre: only the fade widens");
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
    check(shadow_w == 2048 && shadow_h == 2048 && game_shadow[0] == 1024, "shadow map: twice the size");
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
    stick_input_y = 0.0f;

    s.frame_rate = 30;
    set_settings(s);
    g_now += 33'333'334;
    call("procFrame", *c);  // establish the frame stepper's wall-clock origin
    const int frames_before_pause = n_frames;
    pause_frames(true);
    std::thread guest([&] { call("procFrame", *c); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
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

int main() {
    test_table();
    test_start_stage_request();
    test_sampler_order();
    test_dispatched_list();
    test_fixed_step();
    test_camera_math();
    test_display();
    test_overrides();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("game_test: ok\n");
    return 0;
}
