// The engine hooks without the game: the 1.3.0 table's shape, the fixed step, camera interpolation, the display
// arithmetic, and the overrides installed into a made-up main module whose "game functions" are this test's.
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <nx/cpu.h>
#include <nx/module.h>
#include <nx/runtime.h>

#include "nx/game/hooks.h"
#include "nx/game/overrides.h"
#include "nx/game/pacing.h"
#include "nx/game/start_stage.h"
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
void call(CPU&, uint64_t) {}  // the start-stage sites call the game; not installed here (no TOAD_START_STAGE)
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
uint64_t g_kit_obj = 0x1234560;

int n_frames = 0, n_calc = 0, n_move = 0, n_predraw = 0, n_agl = 0, n_proj = 0;
float drawn_x = 0.0f;          // the camera's x when the frame was drawn
float true_x = 0.0f;           // the camera's x as the game last stepped it
uint32_t agl_w = 0, agl_h = 0, agl_hw = 0, agl_hh = 0;  // what initAgl was given: docked, handheld
float proj_aspect = 0.0f, proj_fovy = 0.0f;
float stick_seen = 0.0f;

void game_proc_frame(nx::CPU& c) {
    ++n_frames;
    call("controllerMgrCalc", c);
    c.x[0] = 0x5000;  // GameSystem*
    call("gameSystemMovement", c);
    drawn_x = g_updater.cam.pos.x;
}
void game_controller_calc(nx::CPU&) { ++n_calc; }
void game_movement(nx::CPU& c) {
    ++n_move;
    check(c.x[0] == 0x5000, "movement gets its GameSystem every step");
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
}
void game_director_update(nx::CPU&) {}
void game_pre_draw(nx::CPU& c) {
    ++n_predraw;
    check(c.x[0] == g_kit_obj, "preDrawGraphics gets the kit");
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
    c.v[1].f32[0] = 0.0f;
}
void game_other(nx::CPU&) {}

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
    check(overrides == 8, "eight overrides");
    for (const char* id : {"procFrame", "gameSystemMovement", "controllerMgrCalc", "initAgl", "perspectiveSet"})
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
    check(rows == 5, "dispatched: the five directly called overrides");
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
    q = adjust_perspective({1, 10000, 0.785f, kAspect169}, plan_display(0.0f), 1.2f);
    check(near(q.fovy, 0.942f) && near(q.aspect, kAspect169), "fov scale");
    float sx = 0, sy = 0;
    mouse_to_stick(20, 0, 40, sx, sy);
    check(near(sx, 0.5f) && near(sy, 0.0f), "mouse to stick");
    mouse_to_stick(400, -400, 40, sx, sy);
    check(near(sx, 1.0f) && near(sy, 1.0f), "the stick is clamped");
}

static void test_overrides() {
    set_up_module();
    const nx::Fn before = entry("procFrame");
    const InstallReport r = install_hooks(&fake_clock);
    check(r.version == g_v130 && r.installed == 8 && r.missing == 0 && r.moved == 0, "all eight overrides installed");
    check(entry("procFrame") != before, "procFrame_ taken over");
    auto c = std::make_unique<nx::CPU>();

    // Defaults: the game as it is, one step a frame whatever the clock says.
    for (int i = 0; i < 10; ++i) {
        g_now += 4'000'000;  // 250 fps of clock
        call("procFrame", *c);
    }
    check(n_frames == 10 && n_move == 10 && n_calc == 10 && n_predraw == 10, "defaults: one step per frame");
    check(near(drawn_x, 100.0f), "defaults: the camera is the game's own");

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
    // The matrix written agrees with the interpolated position.
    const ViewMatrix m = look_at_matrix({g_updater.cam.pos, g_updater.cam.at, g_updater.cam.up});
    check(near(m.m[0][3], g_updater.cam.matrix[0][3], 1e-2), "the written view matrix is the camera's");

    // 30 fps: two steps every frame (not one: the game would run at half speed), the controllers sampled before
    // each, and no interpolation (every frame lands on a step).
    s.frame_rate = 30;
    set_settings(s);
    n_frames = n_move = n_calc = 0;
    bool own_camera = true;
    for (int i = 0; i < 30; ++i) {
        g_now += 33'333'333 + (i % 2 ? 400'000 : -400'000);  // a little jitter either way
        call("procFrame", *c);
        own_camera = own_camera && near(drawn_x, true_x);
    }
    check(n_frames == 30 && n_move == 60, "30 fps: two steps a frame, 60 a second");
    check(n_calc == n_move, "30 fps: the controllers sampled before each step");
    check(own_camera, "30 fps: the camera is the game's own");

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
    // At the game's own scale and shape nothing is rewritten; sizes other than the game's own are left alone.
    set_settings(Settings{});
    c->x[4] = 1920, c->x[5] = 1080, c->x[6] = 1280, c->x[7] = 720;
    call("initAgl", *c);
    check(agl_w == 1920 && agl_h == 1080 && agl_hw == 1280 && agl_hh == 720, "initAgl: the game's own at scale 1");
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

int main() {
    test_table();
    test_start_stage_request();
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
