// Camera interpolation and the display arithmetic for aspect and resolution: pure, tested in
// runtime/game/tests/game_test.cpp. The overrides (overrides.cpp) apply them to the game's own objects.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace nx::game {

struct Vec3 {
    float x, y, z;
};
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline Vec3 normalize(Vec3 v) {
    const double len = std::sqrt(double(v.x) * v.x + double(v.y) * v.y + double(v.z) * v.z);
    return std::isfinite(len) && len > 1e-6 ? Vec3{float(v.x / len), float(v.y / len), float(v.z / len)} : Vec3{};
}
inline Vec3 lerp(Vec3 a, Vec3 b, float t) { return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t), std::lerp(a.z, b.z, t)}; }

// sead::LookAtCamera as 1.3.0 lays it out (its constructor and doUpdateMatrix): a vtable, the 3x4 row-major view
// matrix at +0x08, then pos +0x38, at +0x44, up +0x50; 0x5c bytes.
struct LookAt {
    Vec3 pos, at, up;
};
struct ViewMatrix {
    float m[3][4];
};
// The view matrix sead computes from a LookAt: z toward the eye, x = up x z, y = z x x, translation -dot(axis, pos).
inline ViewMatrix look_at_matrix(const LookAt& c) {
    const Vec3 z = normalize(c.pos - c.at);
    const Vec3 x = normalize(cross(c.up, z));
    const Vec3 y = cross(z, x);
    return {{{x.x, x.y, x.z, -dot(x, c.pos)}, {y.x, y.y, y.z, -dot(y, c.pos)}, {z.x, z.y, z.z, -dot(z, c.pos)}}};
}

// Between two logic steps' cameras. A cut (the eye jumps further than `max_move`, or the view turns more than about
// 30 degrees in one step) is not interpolated: the newer camera is used as it is. Returns false then.
struct CameraLerpLimits {
    float max_move = 1000.0f;    // world units in one step (Captain Toad's levels are a few thousand across)
    float min_turn_cos = 0.8660254f;  // cos 30 degrees
};
inline bool lerp_camera(const LookAt& prev, const LookAt& curr, float alpha, LookAt& out,
                        const CameraLerpLimits& lim = {}) {
    out = curr;
    if (!std::isfinite(alpha)) return false;
    const Vec3 moved = curr.pos - prev.pos;
    if (!(dot(moved, moved) <= lim.max_move * lim.max_move)) return false;
    const Vec3 dir_prev = normalize(prev.at - prev.pos), dir_curr = normalize(curr.at - curr.pos);
    const Vec3 up_prev = normalize(prev.up), up_curr = normalize(curr.up);
    const Vec3 right_prev = cross(up_prev, dir_prev), right_curr = cross(up_curr, dir_curr);
    constexpr float min_axis_squared = 1e-12f;
    if (dot(right_prev, right_prev) <= min_axis_squared || dot(right_curr, right_curr) <= min_axis_squared ||
        dot(up_prev, up_curr) < 0.0f) return false;
    if (dot(dir_prev, dir_curr) < lim.min_turn_cos) return false;
    const float t = std::clamp(alpha, 0.0f, 1.0f);
    const LookAt blended{lerp(prev.pos, curr.pos, t), lerp(prev.at, curr.at, t), normalize(lerp(up_prev, up_curr, t))};
    const Vec3 right = cross(blended.up, normalize(blended.at - blended.pos));
    if (dot(right, right) <= min_axis_squared) return false;
    out = blended;
    return true;
}

// Where the player has the camera while the game stands still (Settings: photo mode), from where the game left it: turned
// about photo_pivot, nearer or further, and moved in the picture's plane (in units of the distance).
struct PhotoPose {
    float turn = 0.0f, tilt = 0.0f;  // radians
    float distance = 1.0f;           // times the game's
    float side = 0.0f, up = 0.0f;
};
// How the player pushes it now, -1 to 1 each.
struct PhotoInput {
    float turn = 0.0f, tilt = 0.0f, nearer = 0.0f, side = 0.0f, up = 0.0f;
};
inline PhotoPose photo_moved(PhotoPose p, const PhotoInput& in, float seconds) {
    if (!(seconds > 0)) return p;
    const auto by = [&](float v, float speed) { return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) * speed * std::min(seconds, 0.1f) : 0.0f; };
    p.turn = std::remainder(p.turn + by(in.turn, 1.5f), 6.2831853f);
    p.tilt = std::clamp(p.tilt + by(in.tilt, 1.0f), -3.0f, 3.0f);
    p.distance = std::clamp(p.distance * std::exp(by(-in.nearer, 1.2f)), 0.15f, 3.0f);
    p.side = std::clamp(p.side + by(in.side, 0.6f) * p.distance, -1.5f, 1.5f);
    p.up = std::clamp(p.up + by(in.up, 0.6f) * p.distance, -1.5f, 1.5f);
    return p;
}
// What the player walks round: the captain (`player`) where the picture shows him, so that he keeps his place in it. A
// camera's own `at` can lie right before it (the views a course begins with): turning about that is turning one's head, and
// the course is gone at once. Not in the picture: as far along the line of sight as he is away. No captain, or the camera is
// at him (his own eyes): `at`.
inline Vec3 photo_pivot(const LookAt& game, const Vec3* player) {
    const Vec3 ahead = game.at - game.pos;
    const float look = std::sqrt(dot(ahead, ahead));
    if (!player || !(look >= 1e-3f)) return game.at;
    const Vec3 way = *player - game.pos;
    const float off = std::sqrt(dot(way, way));
    if (!std::isfinite(off) || off < 200.0f || off > 1e5f) return game.at;
    if (dot(way, ahead) > 0.8f * off * look) return *player;
    const float along = std::max(off, look) / look;
    return {game.pos.x + ahead.x * along, game.pos.y + ahead.y * along, game.pos.z + ahead.z * along};
}
// False: a camera that can't be turned (it looks at where it stands, or stands at the pivot). `tilt` is kept short of
// straight up and down, and put back into `pose` as far as it went.
inline bool photo_camera(const LookAt& game, const Vec3& pivot, PhotoPose& pose, LookAt& out) {
    const Vec3 back = game.pos - game.at, from = game.pos - pivot;
    const float look = std::sqrt(dot(back, back)), far_off = std::sqrt(dot(from, from));
    if (!std::isfinite(look) || look < 1e-3f || !std::isfinite(far_off) || far_off < 1e-3f) return false;
    constexpr float kSteepest = 1.5f;  // (86 degrees)
    const float own = std::asin(std::clamp(back.y / look, -1.0f, 1.0f));
    const float tilt = std::abs(own + pose.tilt) <= kSteepest || pose.tilt == 0.0f ? own + pose.tilt : std::clamp(own + pose.tilt, -kSteepest, kSteepest);
    pose.tilt = tilt - own;
    // (Looked at from straight above, its own up says which way it faces.)
    const bool above = back.x * back.x + back.z * back.z < 1e-6f * look * look;
    const float face = above ? std::atan2(-game.up.x * (back.y > 0 ? 1.0f : -1.0f), -game.up.z * (back.y > 0 ? 1.0f : -1.0f)) : std::atan2(back.x, back.z);
    struct Axes {
        Vec3 right, up, to;
        Axes(float turn, float tilt) : right{std::cos(turn), 0, -std::sin(turn)}, to{std::sin(turn) * std::cos(tilt), std::sin(tilt), std::cos(turn) * std::cos(tilt)} { up = cross(to, right); }
        Vec3 put(float r, float u, float t) const { return {right.x * r + up.x * u + to.x * t, right.y * r + up.y * u + to.y * t, right.z * r + up.z * u + to.z * t}; }
    };
    // The camera and the pivot as one stiff piece: what is at the pivot stays where it is in the picture.
    const Axes was(face, own), now(face + pose.turn, tilt);
    const auto turned = [&](Vec3 v, float scale, float side, float up) {
        return now.put(dot(v, was.right) * scale + side, dot(v, was.up) * scale + up, dot(v, was.to) * scale);
    };
    const Vec3 place = turned(from, pose.distance, pose.side * far_off, pose.up * far_off), sight = turned(back, pose.distance, 0, 0);
    out.pos = {pivot.x + place.x, pivot.y + place.y, pivot.z + place.z};
    out.at = out.pos - sight;
    out.up = turned(game.up, 1, 0, 0);
    return true;
}

// The field of view between two steps' (radians): the newer one across a cut (more than 6 degrees in a step), or when
// either isn't one.
inline float lerp_fovy(float prev, float curr, float alpha) {
    if (!(prev > 0.0f && curr > 0.0f && std::fabs(curr - prev) <= 0.105f) || !std::isfinite(alpha)) return curr;
    return prev + (curr - prev) * std::clamp(alpha, 0.0f, 1.0f);
}

// ---- models: the bones between two steps ------------------------------------------------------------------------

// A bone's world matrix as nn::g3d keeps it: three axes and the position, each in a vector of four.
struct Bone {
    float m[4][4];
};
static_assert(sizeof(Bone) == 64);

struct BoneLerpLimits {
    float max_move = 300.0f;  // world units in one step: further is a jump (a door, a restart), not a movement
};
// `count` bones between their last two steps, into `out`. False when the model jumped (its first bone moved further
// than the limit): then nothing is written. An axis that turned a right angle or more in the step, or that was or is
// scaled away, leaves its bone at the newer step; the others keep their length while they turn.
inline bool lerp_bones(const Bone* prev, const Bone* curr, size_t count, float alpha, Bone* out,
                       const BoneLerpLimits& lim = {}) {
    if (count == 0 || !std::isfinite(alpha)) return false;
    float moved = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float d = curr[0].m[3][i] - prev[0].m[3][i];
        moved += d * d;
    }
    if (!(moved <= lim.max_move * lim.max_move)) return false;
    const float t = std::clamp(alpha, 0.0f, 1.0f);
    for (size_t b = 0; b < count; ++b) {
        const Bone p = prev[b], c = curr[b];  // (copies: `out` may be one of the two)
        Bone o = c;
        bool turned = true;
        for (int a = 0; a < 3 && turned; ++a) {
            float pp = 0.0f, cc = 0.0f, pc = 0.0f, oo = 0.0f;
            for (int i = 0; i < 3; ++i) {
                o.m[a][i] = p.m[a][i] + (c.m[a][i] - p.m[a][i]) * t;
                pp += p.m[a][i] * p.m[a][i];
                cc += c.m[a][i] * c.m[a][i];
                pc += p.m[a][i] * c.m[a][i];
                oo += o.m[a][i] * o.m[a][i];
            }
            turned = pc > 0.0f && oo > 0.0f;
            if (!turned) break;
            const float length = std::sqrt(pp) + (std::sqrt(cc) - std::sqrt(pp)) * t;
            const float scale = length / std::sqrt(oo);
            for (int i = 0; i < 3; ++i) o.m[a][i] *= scale;
        }
        if (!turned) o = c;
        for (int i = 0; i < 3; ++i) o.m[3][i] = p.m[3][i] + (c.m[3][i] - p.m[3][i]) * t;
        out[b] = o;
    }
    return true;
}

// ---- display: aspect and resolution -----------------------------------------------------------------------------

inline constexpr float kAspect169 = 16.0f / 9.0f;

// What the game is asked to draw for a display. The game's own numbers (al::GameFrameworkNx::initAgl from
// Application::init): a 1920x1080 virtual screen for layouts, a 1920x1080 frame buffer docked, 1280x720 handheld.
inline constexpr uint32_t kDockedHeight = 1080, kHandheldHeight = 720;
struct DisplayPlan {
    uint32_t width = 1920, height = 1080;  // the frame buffer (docked, or handheld for a handheld plan)
    float aspect = kAspect169;             // for the 3D projections (Hor+: the vertical field of view is kept)
    bool wide = false;                     // wider than 16:9
};

// `display_aspect`: the window's width / height (0 or near 16:9: the game's own); narrower than 16:9 keeps 16:9
// (letterboxed by the presenter). `scale`: the frame buffer's height in units of the game's own (`base_height`:
// 1080 docked, 720 handheld; 1 = the game's own size), up to kMaxScale.
inline constexpr float kMaxScale = 6.0f;
inline constexpr float kMinScale = 0.25f;
inline uint32_t even_extent(double size) {
    constexpr uint32_t largest_even = UINT32_MAX - 1;
    if (!std::isfinite(size) || size <= 0.0) return 0;
    return uint32_t(std::min(std::round(size), double(largest_even))) & ~1u;
}

inline DisplayPlan plan_display(float display_aspect, float scale = 1.0f, uint32_t base_height = kDockedHeight) {
    DisplayPlan p;
    scale = std::isfinite(scale) ? std::clamp(scale, kMinScale, kMaxScale) : 1.0f;
    const float aspect = std::isfinite(display_aspect) && display_aspect > kAspect169 * 1.01f
                       ? std::min(display_aspect, 4.0f) : kAspect169;
    p.height = even_extent(double(base_height) * scale);
    // (From the lines asked for, not the even ones: a 3024x1701 picture is 3024 wide, not 3022, and none is wider than its place.)
    p.width = even_extent(std::floor(double(base_height) * scale * aspect + 0.01));
    p.aspect = aspect;
    p.wide = aspect > kAspect169 * 1.01f;
    return p;
}

// ---- the effect textures' memory --------------------------------------------------------------------------------
// The game's render passes take their temporary textures (HDR, bloom, radial blur, depth of field reductions ...)
// from agl::utl::DynamicTextureAllocator, whose pool agl::Initialize gives 100 MiB (initAgl's agl::InitArg) for the
// game's 1920x1080. Those textures grow with the frame buffer's area, so a larger frame buffer needs a pool larger by
// as much, or an allocation fails and the game faults (a null texture). The pool (and the guest heap it comes from)
// is grown with the area; past kMaxTexturePool the internal resolution is limited instead.
inline constexpr uint64_t kGameTexturePool = 0x6400000;   // 100 MiB
// What the game takes of it at 1920x1080: the highest offset any of its textures reached, 52.74 MiB over 2500
// frames of the first level docked, and a quarter more for passes that level doesn't use (66 MiB). The 100 MiB is
// the game's allowance, not its use; scaling it would ask half as much again as the textures need. With the 3D
// scene at the frame buffer's size the use does follow the area: 440.87 MiB at 5760x3240 (x3), nine times 49 MiB.
inline constexpr uint64_t kGameTextureUse = 66ull << 20;
// 2047 MiB: agl takes the pool's size as a signed 32-bit int (DynamicTextureAllocator::initialize sign-extends it;
// 2 GiB or more is a huge request and the game halts).
inline constexpr uint64_t kMaxTexturePool = 0x7FF00000;
// The pool there is: the one made for the settings at the start, or the game's own where that couldn't be made (or
// wasn't needed). What is drawn must fit it, whatever the window became since.
constexpr uint64_t usable_pool(bool own_heap, uint64_t bytes) { return own_heap ? bytes : kGameTexturePool; }
inline constexpr double kGameArea = 1920.0 * 1080.0;

// The pool a docked frame buffer of w x h needs: the game's use scaled by the area, never less than the game's own
// pool, in whole MiB.
inline uint64_t texture_pool_for(uint32_t width, uint32_t height) {
    const double bytes = double(kGameTextureUse) * double(width) * double(height) / kGameArea;
    constexpr uint64_t mask = (1ull << 20) - 1;
    constexpr uint64_t max_aligned = UINT64_MAX & ~mask;
    if (bytes >= double(max_aligned)) return max_aligned;
    return std::max(kGameTexturePool, (uint64_t(std::ceil(bytes)) + mask) & ~mask);
}

// ---- the shadow maps' part of it ----
// agl::sdw::ShadowMap::allocDepthBuffer takes the map from the same pool every frame: up to three layers (cascades) of
// a square, 32 bits a texel at most. The courses ask for 1024 or 2048 a side; at 400% that is 768 MiB of a pool made
// for 100, and an allocation that fails is a null texture: a crash as the course begins.
inline constexpr uint64_t kShadowBytes = 3 * 4;      // a texel of the square, in every layer
inline constexpr int kLargestGameShadow = 2048;
inline constexpr int kLargestShadow = 8192;
// The scene's textures without the shadows, measured as kGameTextureUse was (52.74 MiB with a map of 1024), and a tenth.
inline constexpr uint64_t kGameSceneUse = 46ull << 20;

// The pool for the frame buffer and for shadow maps of `scale` times the game's (1: the game's own, which it holds).
inline uint64_t pool_with_shadows(uint32_t w, uint32_t h, int scale) {
    const uint64_t pool = texture_pool_for(w, h);
    if (scale <= 1 || pool >= kMaxTexturePool) return pool;
    const uint64_t side = uint64_t(std::min(kLargestGameShadow * std::min(scale, 4), kLargestShadow));
    const uint64_t use = uint64_t(double(kGameTextureUse) * double(w) * double(h) / kGameArea);
    constexpr uint64_t mask = (1ull << 20) - 1;
    return std::min(std::max(pool, (use + side * side * kShadowBytes + mask) & ~mask), kMaxTexturePool);
}
// The largest square there is room for in `pool` beside a frame buffer of w x h, a multiple of 8.
inline int shadow_room(uint64_t pool, uint32_t w, uint32_t h) {
    const double scene = double(kGameSceneUse) * double(w) * double(h) / kGameArea;
    const double left = double(pool) - scene;
    return left > 0 ? int(std::min(std::sqrt(left / double(kShadowBytes)), double(kLargestShadow))) & ~7 : 0;
}

// The 3D scene's buffer along one axis: the game's size (its dynamic resolution's level, at most `native`, the game's
// own frame buffer) as much larger as the frame buffer is than `native`, in whole 8-pixel blocks as the game's. `smaller`: it
// follows a smaller frame buffer too (the player asked for fewer lines than the picture has; without that the scene of a
// small window is drawn in the game's own lines and shrunk, as ever).
inline int32_t scene_buffer_size(int32_t game, uint32_t native, uint32_t frame, bool smaller = false) {
    if (game <= 0 || !native || !frame || frame == native || (frame < native && !smaller)) return game;
    // At the game's full level the frame buffer's own size, whatever it divides by: a scene of 1696 lines stretched to a
    // frame buffer's 1700 is soft all over.
    if (uint32_t(game) == native) return int32_t(std::min<uint32_t>(INT32_MAX, std::max(frame, 8u)));
    if (frame < native) {
        const int64_t lines = (int64_t(game) * frame + native - 1) / native;
        return int32_t(std::min<int64_t>((lines + 7) / 8 * 8, game));  // (up: shrunk by a hair is sharper than stretched)
    }
    const int64_t size = int64_t(game) * frame / native / 8 * 8;
    return int32_t(std::min<int64_t>(std::max<int64_t>(size, game), std::min<uint32_t>(INT32_MAX, frame)));
}

// The part of its lines and columns the 3D scene is drawn at when the graphics card can't keep up (the setting
// adaptive_resolution): from the card's smoothed time for a picture and the time there is for one. In a few steps, each
// kept for a while: a size of its own costs the scene's images anew.
class SceneShare {
public:
    static constexpr float kStep = 0.1f, kLeast = 0.5f;
    static constexpr int kSettle = 45;  // pictures until a size's time is known (it is smoothed over some twenty)
    static constexpr int kCalm = 240;   // and with time to spare before a larger one is tried

    // Once a picture; the share from now on.
    float update(double gpu_ms, double budget_ms) {
        if (!(gpu_ms > 0) || !(budget_ms > 0)) return value();  // (a card without timestamps: as it is)
        if (since_up_ < kBounce) ++since_up_;
        if (settling_ > 0) return --settling_, value();
        const double load = gpu_ms / budget_ms;
        if (load > 0.9 && steps_ < kMost) {
            // The time goes with the lines times the columns, at most: down to where it would be three quarters.
            const double now = 1 - double(kStep) * steps_, wanted = now * std::sqrt(0.75 / load);
            const int steps = int(std::ceil((1 - wanted) / double(kStep) - 1e-6));
            steps_ = std::clamp(steps, steps_ + 1, kMost);
            settling_ = kSettle, calm_ = 0;
            // The last step up didn't last: the time doesn't go with the size as thought here. The next one waits longer.
            patience_ = since_up_ < kBounce ? std::min(patience_ * 4, 64) : 1;
            since_up_ = kBounce;
        } else if (steps_ > 0) {
            // Up a step only if the time it would take leaves some over, or it would come straight back down.
            const double now = 1 - double(kStep) * steps_, next = now + double(kStep);
            calm_ = load * (next * next) / (now * now) < 0.75 ? calm_ + 1 : 0;
            if (calm_ >= kCalm * patience_) --steps_, settling_ = kSettle, calm_ = 0, since_up_ = 0;
        }
        return value();
    }
    void reset() { *this = {}; }
    float value() const { return 1 - kStep * float(steps_); }

private:
    static constexpr int kMost = 5;  // steps down to kLeast
    static constexpr int kBounce = 600;  // pictures: a step down this soon after one up undoes it
    int steps_ = 0, settling_ = 0, calm_ = 0, patience_ = 1, since_up_ = kBounce;
};
// Whether the graphics card is too slow for the picture as it is set, so that the player can be told what helps: pictures
// that come late for a quarter of a minute while the card needs the time there is for one. Late ones alone say nothing
// of the card (the processor, a full PC), and neither does its time alone: it clocks down when it has little to do.
class CardTooSlow {
public:
    // Once a picture, with the time since the one before; `gpu_ms` 0: not known. True: tell it, once.
    bool look(double since_ms, double gpu_ms, double budget_ms) {
        if (told_ || !(since_ms > 0) || since_ms > kPause || !(budget_ms > 0)) return false;
        mean_ = mean_ > 0 ? mean_ + (since_ms - mean_) * 0.05 : since_ms;
        const auto count = [since_ms](double& ms, bool yes) { ms = std::clamp(yes ? ms + since_ms : ms - 2 * since_ms, 0.0, kLong); };
        count(late_, mean_ > 1.1 * budget_ms);
        count(slow_, asks_card() && gpu_ms > 0.9 * budget_ms);
        return told_ = slow_ >= kLong;
    }
    // The card's own time is wanted: nothing is measured while the pictures come in time.
    bool asks_card() const { return !told_ && late_ >= kLate; }
    void pause() { mean_ = 0; }  // (a menu, the background: the next picture's time says nothing)

private:
    static constexpr double kPause = 250, kLate = 2000, kLong = 15000;
    double mean_ = 0, late_ = 0, slow_ = 0;
    bool told_ = false;
};
// One side of the scene's buffer at a share of it, in whole 8-pixel blocks.
inline int32_t shared_size(int32_t size, float share) {
    if (size <= 8 || !(share < 1)) return size;
    return std::max(8, int32_t(float(size) * std::max(share, SceneShare::kLeast) + 0.5f) & ~7);
}

// ---- effects measured in the scene's pixels -----------------------------------------------------------------------
// The glow and the depth of field blur over a number of their pictures' own pixels, so in a scene of more lines than the
// console's they reach less far on the screen, and in one of fewer farther. How many times the console's lines a view
// has: `lines` it is drawn at, `console` the console would have drawn it at (1 where either isn't known).
inline float effect_lines(uint32_t lines, uint32_t console) {
    if (!lines || !console || lines == console) return 1.0f;
    return std::clamp(float(lines) / float(console), 0.25f, 16.0f);
}

// One side of an eye's picture for the goggles, 680x680 on the console: as much larger as the frame buffer (`lines`, the
// docked one's) has more lines than the console's 1080, in whole 8-pixel blocks. Never smaller.
inline constexpr uint32_t kVrEye = 680;
inline uint32_t vr_eye_size(uint32_t lines) {
    return lines <= kDockedHeight ? kVrEye : std::max(kVrEye, uint32_t(uint64_t(kVrEye) * lines / kDockedHeight) & ~7u);
}
// The memory of the two of them (4 bytes a pixel, in blocks of 128 rows, and agl's tables): 0 for the console's.
inline uint64_t vr_eyes_bytes(uint32_t eye) {
    if (eye <= kVrEye) return 0;
    const uint64_t side = (uint64_t(eye) + 127) & ~uint64_t(127);
    return 2 * side * side * 4 * 17 / 16 + (4ull << 20);
}

// agl::pfx::DepthOfField's blur level: each whole one halves the blurred picture's size once more, so twice the lines
// want one level more. Kept above 0 (0 draws nothing) and within what the engine takes. `whole_matters`: a parameter
// set with an indirect texture draws another way under level 1; it stays on its side.
inline float dof_blur_level(float level, float lines, bool whole_matters) {
    constexpr float kLeast = 0.01f, kMost = 14.0f;
    if (!(level > 0) || !(lines > 0) || lines == 1.0f) return level;
    const float same = std::clamp(level + std::log2(lines), std::min(kLeast, level), std::max(kMost, level));
    if (!whole_matters) return same;
    return level < 1 ? std::min(same, 0.999f) : std::max(same, 1.0f);
}

// The largest scale (at most `scale`, in steps of 1%) whose docked plan for `display_aspect` needs at most `pool`
// bytes of effect textures.
// Whether a frame buffer of plan `p` can be had: its effect textures within `pool`, and each side within the
// graphics card's largest image (`largest`, maxImageDimension2D; 0: not known). Past it the card can't make the
// frame buffer at all (a phone's 8192 at 400% of a 2400x1080 screen, a 32:9 4K monitor's 7680x2160 x3 on 16384).
inline bool plan_fits(const DisplayPlan& p, uint64_t pool, uint32_t largest) {
    return p.width && p.height && texture_pool_for(p.width, p.height) <= pool &&
           (!largest || (p.width <= largest && p.height <= largest));
}

inline float scale_for_pool(float display_aspect, float scale, uint64_t pool, uint32_t largest = 0) {
    scale = std::isfinite(scale) ? std::clamp(scale, kMinScale, kMaxScale) : 1.0f;
    if (plan_fits(plan_display(display_aspect, scale), pool, largest)) return scale;
    int first = int(kMinScale * 100), last = int(std::lround(scale * 100.0f));
    while (first < last) {
        const int middle = first + (last - first + 1) / 2;
        const float candidate = std::min(scale, float(middle) / 100.0f);
        if (plan_fits(plan_display(display_aspect, candidate), pool, largest)) first = middle;
        else last = middle - 1;
    }
    return float(first) / 100.0f;
}

// The frame buffer for a picture of `picture_height` lines on the display (0: unknown, the game's 1080) at `factor`
// times its size: whole factors (integer scaling) or any, the largest the effect textures' `pool` allows. Sized from
// the picture, the frame buffer is the picture's size times the factor exactly (3440x1440 x3: 10320x4320), so a whole
// factor shrinks to the display by whole pixels and 1 is the display's own resolution.
struct ScalePick {
    float scale = 1.0f;   // the frame buffer's height / 1080 (plan_display's scale)
    float factor = 1.0f;  // of the picture
    float asked = 1.0f;   // the factor asked for (whole: rounded)
    bool limited = false; // the pool allowed less than asked
};
inline ScalePick pick_scale(float display_aspect, uint32_t picture_height, float factor, bool whole, uint64_t pool,
                            uint32_t largest = 0) {
    const float base = picture_height ? float(picture_height) / float(kDockedHeight) : 1.0f;
    ScalePick r;
    factor = std::isfinite(factor) ? std::max(factor, kMinScale) : 1.0f;
    r.asked = whole ? std::max(1.0f, std::round(factor)) : factor;
    if (whole) {
        const int max_factor = int(std::min(r.asked, kMaxScale / base));
        const int min_factor = std::max(1, int(std::ceil(kMinScale / base)));
        if (max_factor >= min_factor && plan_fits(plan_display(display_aspect, base * float(min_factor)), pool, largest)) {
            int lo = min_factor, hi = max_factor;
            while (lo < hi) {
                const int middle = lo + (hi - lo + 1) / 2;
                if (plan_fits(plan_display(display_aspect, base * float(middle)), pool, largest)) lo = middle;
                else hi = middle - 1;
            }
            r.factor = float(lo);
            r.scale = base * r.factor;
            r.limited = r.factor < r.asked;
            return r;
        }
    }
    const double requested_scale = std::min(double(base) * r.asked, double(kMaxScale));
    r.scale = scale_for_pool(display_aspect, float(requested_scale), pool, largest);
    r.factor = r.scale / base;
    r.limited = r.factor < r.asked - 0.005f;
    return r;
}

// A projection the game sets: the aspect replaced when it is the game's 16:9 one and the display is wider, and the
// vertical field of view scaled (1 = the game's own; kept within 10..160 degrees).
struct Perspective {
    float near_z, far_z, fovy, aspect;
};
inline Perspective adjust_perspective(Perspective p, const DisplayPlan& plan, float fov_scale = 1.0f, unsigned draw_distance = 1) {
    if (plan.wide && std::fabs(p.aspect - kAspect169) < 0.01f) p.aspect = plan.aspect;
    if (fov_scale != 1.0f && p.fovy > 0.0f) p.fovy = std::clamp(p.fovy * fov_scale, 0.1745f, 2.7925f);
    const float far_z = p.far_z * float(std::clamp(draw_distance, 1u, 16u));
    if (p.far_z > p.near_z && p.near_z > 0.0f && std::isfinite(far_z)) p.far_z = far_z;
    return p;
}

// The display buffer (the NVN window textures sead::GameFrameworkNx::initializeGraphicsSystem makes, which the
// frame buffer is copied into and the host shows): the game's own 1920x1080, as wide as the plan. Other sizes and a
// 16:9 plan are left as they are. Returns false when nothing changes. (The overrides make it the frame buffer's
// size instead: display_buffer_size.)
inline bool widen_display(float& width, float height, const DisplayPlan& plan) {
    if (!plan.wide || !std::isfinite(width) || !std::isfinite(height) || height <= 0.0f ||
        std::fabs(width / height - kAspect169) > 0.01f) return false;
    const float w = float(even_extent(double(height) * plan.aspect));
    if (w <= width) return false;
    width = w;
    return true;
}

// ---- the HUD on a wider screen ----------------------------------------------------------------------------------
// The layouts are made for a 1920x1080 virtual screen. Their projections (al::initDrawInfo's perspective, the eui
// screens' ortho) are widened by hud_widen so a 16:9 layout keeps its shape in the middle of a wider picture; then,
// what covers the screen is made as wide as the picture, and with HudPlace::edges the parts of the HUD at the sides move
// out to its edges (plan_pane).
enum class HudPlace : uint8_t { edges, centre };

// How much wider than 16:9 the picture is (1: not).
inline float hud_widen(const DisplayPlan& plan) { return plan.wide ? plan.aspect / kAspect169 : 1.0f; }

// A layout's extent on screen, widened about its centre when it is the 16:9 screen's shape (layouts drawn into a
// texture of another shape keep theirs). nn::font::Rectangle: left, top, right, bottom.
struct LayoutRect {
    float left, top, right, bottom;
};
inline bool widen_layout_rect(LayoutRect& r, float widen) {
    const float w = r.right - r.left, h = r.bottom - r.top;
    if (widen <= 1.0f || h == 0.0f || std::fabs(std::fabs(w / h) - kAspect169) > 0.01f) return false;
    const float cx = (r.left + r.right) * 0.5f;
    r.left = cx + (r.left - cx) * widen;
    r.right = cx + (r.right - cx) * widen;
    return true;
}
// The same for a layout size (width, height), centred on the origin (eui::SetupDrawInfoOrtho).
inline bool widen_layout_size(float& width, float height, float widen) {
    if (widen <= 1.0f || height <= 0.0f || std::fabs(width / height - kAspect169) > 0.01f) return false;
    width *= widen;
    return true;
}

// The game's 1280x720 layouts have hardly a pane that is anchored to a side or as large as the screen by itself: nearly all
// hang from a small empty pane in the middle. So what belongs to an edge of the screen is named here (1.3.0's layouts, all
// of them read; docs/engine-map.md lists what becomes of each), and only pictures are judged by their size.
enum class PaneKind : uint8_t { other, picture, window };
struct PaneName {
    std::string_view parent, name;
};
// Moved out with its side of the screen (HudPlace::edges).
inline constexpr PaneName kEdgePanes[] = {
    {"StageSceneLayout", "CountrerPlayer"}, {"StageSceneLayout", "CounterCoin"}, {"StageSceneLayout", "CheckpointCounterItem"},
    {"StageSceneLayout", "CounterItem"}, {"StageSceneLayout", "CounterTime"}, {"StageSceneLayout", "GuideMenu"},
    {"StageSceneLayout", "HitGuideMenu"}, {"BorderPane", "Txt1P"}, {"BorderPane", "Txt2P"}, {"AmiiboGuideMessage", "GuideMenu"},
    {"FilterAiming", "A"}, {"FilterAiming", "B"}, {"View", "X"}, {"BG", "GuideT00"}, {"BG", "GuideT01"}, {"BG", "GuideAmiibo"},
    {"SeasonSelect", "GuideT00"}, {"SeasonSelect", "GuideT01"}, {"RootPane", "GuideT00"}, {"RootPane", "GuideT01"},
    {"RootPane", "Item"}, {"RootPane", "Job"}, {"RootPane", "Name"}, {"RootPane", "Button"}, {"ButtonBack", "Button"},
    {"Text", "TxtNintendo"}, {"Text", "TxtVer."}};
// As far apart as the screen is wide: the curtain that comes in from the right, the pages of the controls beside each other.
inline constexpr PaneName kSpreadPanes[] = {
    {"RootPane", "Curtain"}, {"WindowControlInfo", "Mover"}, {"Mover", "Page_1PHandheld"},
    {"Mover", "Page_2PShare"}, {"Mover", "Page_2PJourney1"}, {"Mover", "Page_2PJourney2"}};
// Pictures that cover the screen without lying across it as they are: the curtain's, one for each half.
inline constexpr PaneName kCoverPanes[] = {
    {"Curtain", "PicPerforations"}, {"CurtainSubOrig", "PicCurtainBase"}, {"CurtainSubGold", "PicCurtainBaseGold"},
    {"Master", "img_bg1P"}, {"Master", "img_bg2P"}, {"Window", "PicBase"}, {"Window_00", "PicBase_00"},
    {"TouchRotate1P", "PicBase_00"}, {"TouchRotate2P", "PicBase_01"}};
// Drawings that cover the screen: the title's sky with the castle in it, the same at the start, and the dots it comes in by.
// They keep their shape, and beside them the drawing goes on as in a mirror; as far as only sky is mirrored, stretched beyond.
inline constexpr PaneName kDrawnPanes[] = {
    {"Sky", "PicBGSky"}, {"RootPane", "PicWipe00"}, {"RootPane", "PicWipe01"}, {"RootPane", "PicWipe"}, {"WindowBoot", "PicWindowBoot"}};
inline constexpr float kMostMirrored = 1.6f;
// Its round hole keeps its shape too; the black beside it goes on by itself.
inline constexpr PaneName kHolePanes[] = {{"Canon", "PicCAiming"}};
template <size_t N>
constexpr bool pane_named(const PaneName (&list)[N], std::string_view parent, std::string_view name) {
    for (const PaneName& p : list)
        if (p.name == name && p.parent == parent) return true;
    return false;
}

// A pane as plan_pane sees it: where it is on the layout's screen and how large there (its own and its parents' scales in).
struct PaneView {
    std::string_view parent, name;
    PaneKind kind = PaneKind::other;
    float x = 0.0f;                     // its translation, from the middle of the screen
    float width = 0.0f, height = 0.0f;
    float moved = 0.0f;                 // how far its parents are moved already
    int origin = 0;                     // its own: x is its middle (0), its left (1) or its right edge (2)
    bool tiled = false;                 // a picture with a pattern laid over it by its corners (perforations)
};
// What to do with it on a screen `widen` times as wide as the layout.
struct PaneAction {
    float width = 1.0f;     // its width times this
    float scale = 1.0f;     // it and what hangs from it, both ways
    float move = 0.0f;      // in the layout's units
    float shown = 1.0f;     // how much more of its texture is seen across, about the middle
    bool mirror = false;    // past the texture's edge it goes on mirrored
    float frame = 0.0f;     // a window's frame wider by this at both sides, what is within it as it was
    bool descend = true;    // its own panes are to be looked at too
};
inline PaneAction plan_pane(const PaneView& p, float layout_w, float layout_h, float widen, HudPlace place) {
    PaneAction a;
    if (!(widen > 1.0f) || !(layout_w > 0.0f) || !(layout_h > 0.0f)) return a;
    const float half = layout_w * 0.5f;
    if (pane_named(kEdgePanes, p.parent, p.name)) {
        // By the whole extra width from a third of the screen's width out, by less nearer the middle, so that one that comes
        // flying in doesn't jump.
        if (place == HudPlace::edges) a.move = std::clamp(p.x / (0.35f * layout_w), -1.0f, 1.0f) * half * (widen - 1.0f);
        a.descend = false;
        return a;
    }
    const float spread = p.x * (widen - 1.0f) - p.moved;  // to `widen` times its place, wherever its parents have gone
    if (pane_named(kSpreadPanes, p.parent, p.name)) a.move = spread;
    if (p.kind == PaneKind::picture) {
        const float left = p.origin == 1 ? p.x : p.origin == 2 ? p.x - p.width : p.x - p.width * 0.5f, right = left + p.width;
        // A drawing with words or arrows on it keeps its shape: the pages of the controls.
        if (p.parent.starts_with("Page_")) return a;
        // Across the whole picture: a fade, a dim, a bar at the top or bottom; not a spotlight, larger than the screen and round.
        const bool across = left <= -0.99f * half && right >= 0.99f * half &&
                            (p.height <= layout_h * 1.15f || p.width >= p.height * 1.5f);
        const bool cover = !across && p.width >= 0.99f * half && pane_named(kCoverPanes, p.parent, p.name);
        if (across || cover) {
            a.width = widen, a.move = spread;
            a.mirror = pane_named(kDrawnPanes, p.parent, p.name);
            if (a.mirror) a.shown = std::min(widen, kMostMirrored);
            else if (p.tiled || pane_named(kHolePanes, p.parent, p.name)) a.shown = widen;
        }
    } else if (p.kind == PaneKind::window) {
        if (std::fabs(p.width / layout_w - 1.0f) < 0.01f && std::fabs(p.height / layout_h - 1.0f) < 0.01f) {
            a.width = widen;  // the frame about the screen
        } else if (p.width >= layout_w * 1.15f && p.height >= layout_h * 1.15f && std::fabs(p.x) <= half * 0.5f) {
            // A round hole in black that closes: closed it is 1.2 times the screen's width (512 units, three times as large),
            // and beside it the picture was still to be seen. Larger as a whole, or the hole would be an oval.
            a.scale = std::max(1.0f, widen / 1.2f);
            a.descend = false;
        } else if (p.width >= layout_w * 1.15f && p.height >= layout_h * 1.15f && std::fabs(p.x) < half) {
            // The dim about a page of the book: its hole is beside the middle and stays at its page, the dim reaches further.
            a.frame = std::max(0.0f, half * widen + std::fabs(p.x) - p.width * 0.5f);
            a.descend = false;
        }
    }
    return a;
}

// The places in the texture of a picture's corners (left and right at the top, then at the bottom; across, down) for `shown`
// times as much of it from left to right, about the middle.
inline void widen_corners(float (&corner)[8], float shown) {
    for (int row = 0; row < 8; row += 4)
        for (int k = row; k < row + 2; ++k) {
            const float mid = (corner[k] + corner[k + 2]) * 0.5f, half = (corner[k + 2] - corner[k]) * 0.5f * shown;
            corner[k] = mid - half, corner[k + 2] = mid + half;
        }
}

// A layout moved as a whole (a coin's number, a player's sign), between its places at two logic steps. False when it
// jumped, further than `most` in a step: it is then where it is.
inline bool lerp_place(const float (&prev)[2], const float (&curr)[2], float alpha, float most, float (&out)[2]) {
    out[0] = curr[0], out[1] = curr[1];
    const float dx = curr[0] - prev[0], dy = curr[1] - prev[1];
    if (!(alpha >= 0.0f && alpha < 0.999f) || !(std::fabs(dx) <= most && std::fabs(dy) <= most)) return false;
    if (std::fabs(dx) < 0.01f && std::fabs(dy) < 0.01f) return false;
    out[0] = std::lerp(prev[0], curr[0], alpha), out[1] = std::lerp(prev[1], curr[1], alpha);
    return true;
}
// The cursor's picture goes six tenths of the way to where it points each step, and there at once when that is no more
// than a unit away (TouchEffect::movement). Where the next step puts it for a target that has moved by `t0` and then `t1` in
// the last two steps: it is taken to go on by the smaller of the two, and to stand once it stood or turned back.
inline float cursor_next(float at, float target, float t0, float t1) {
    if (t0 * t1 > 0.0f) target += std::fabs(t0) < std::fabs(t1) ? t0 : t1;
    const float way = target - at;
    return std::fabs(way) > 1.0f ? at + way * 0.6f : target;
}

// agl::sdw::ShadowMap::setSize's square: the game's own times `scale` (1, 2 or 4), at most `room` a side but never less
// than the game's, a multiple of 8 as setSize rounds it.
inline int shadow_size(int game, int scale, int room = kLargestShadow) {
    if (game <= 0 || scale <= 1) return game;
    const int size = int(std::min(int64_t(game) * std::min(scale, 4), int64_t{std::min(room, kLargestShadow)})) & ~7;
    return game >= kLargestShadow ? size : std::max(size, game);
}

// The right stick from mouse motion: counts since the last read, as a deflection (-most..most each way).
inline void mouse_to_stick(double dx, double dy, float counts_for_full, float& sx, float& sy, double most = 1.0) {
    if (!std::isfinite(counts_for_full) || counts_for_full <= 0.0f) counts_for_full = 1.0f;
    if (std::isfinite(dx)) sx = float(std::clamp(sx + dx / counts_for_full, -most, most));
    if (std::isfinite(dy)) sy = float(std::clamp(sy - dy / counts_for_full, -most, most));  // mouse down = stick down
}

// What a stick at x, y turns the course's camera by with a sensitivity: as the game has it, the larger axis alone and
// nothing within 0.3 of the middle, but the sensitivity after that, so that a lower one only turns slower.
struct StickTurn {
    float x = 0, y = 0;
    bool any = false;
};
inline StickTurn camera_stick_turn(float x, float y, float gain) {
    constexpr float kRest = 0.3f;
    if (std::fabs(x) <= kRest && std::fabs(y) <= kRest) return {};
    if (std::fabs(x) < std::fabs(y)) return {0, y * gain, true};
    return {x * gain, 0, true};
}
// The camera's pitch turned by `by` degrees, its sum with `base` within low..high (one already outside only comes back).
inline float camera_pitch(float pitch, float by, float base, float low, float high) {
    const float to = base + pitch + by;
    if (to < low) return by < 0 ? std::min(pitch, low - base) : pitch + by;
    if (to > high) return by > 0 ? std::max(pitch, high - base) : pitch + by;
    return pitch + by;
}

// A blend towards a target by `rate` each step, made `steps` times with the same target in one: the rate that
// does it at once (agl::pfx::AutoExposure's BlendRateUp/Down on a frame of several steps). Rates outside 0..1 are
// the game's own and are left.
inline float blend_for_steps(float rate, int steps) {
    if (steps <= 1 || !(rate > 0.0f) || !(rate < 1.0f)) return rate;
    return -std::expm1(float(steps) * std::log1p(-rate));
}

}  // namespace nx::game
