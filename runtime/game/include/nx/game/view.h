// Camera interpolation and the display arithmetic for aspect and resolution: pure, tested in
// runtime/game/tests/game_test.cpp. The overrides (overrides.cpp) apply them to the game's own objects.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nx::game {

struct Vec3 {
    float x, y, z;
};
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline Vec3 normalize(Vec3 v) {
    const float len = std::sqrt(dot(v, v));
    return len > 1e-6f ? Vec3{v.x / len, v.y / len, v.z / len} : v;
}
inline Vec3 lerp(Vec3 a, Vec3 b, float t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }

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
    const Vec3 moved = curr.pos - prev.pos;
    if (dot(moved, moved) > lim.max_move * lim.max_move) return false;
    const Vec3 dir_prev = normalize(prev.at - prev.pos), dir_curr = normalize(curr.at - curr.pos);
    if (dot(dir_prev, dir_curr) < lim.min_turn_cos) return false;
    const float t = std::clamp(alpha, 0.0f, 1.0f);
    out.pos = lerp(prev.pos, curr.pos, t);
    out.at = lerp(prev.at, curr.at, t);
    out.up = normalize(lerp(prev.up, curr.up, t));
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
// 1080 docked, 720 handheld; 1 = the game's own size).
inline DisplayPlan plan_display(float display_aspect, float scale = 1.0f, uint32_t base_height = kDockedHeight) {
    DisplayPlan p;
    scale = std::clamp(scale, 0.25f, 4.0f);
    const float aspect = display_aspect > kAspect169 * 1.01f ? std::min(display_aspect, 4.0f) : kAspect169;
    p.height = uint32_t(std::lround(float(base_height) * scale)) & ~1u;
    p.width = uint32_t(std::lround(float(p.height) * aspect)) & ~1u;
    p.aspect = aspect;
    p.wide = aspect > kAspect169 * 1.01f;
    return p;
}

// A projection the game sets: the aspect replaced when it is the game's 16:9 one and the display is wider, and the
// vertical field of view scaled (1 = the game's own; kept within 10..160 degrees).
struct Perspective {
    float near_z, far_z, fovy, aspect;
};
inline Perspective adjust_perspective(Perspective p, const DisplayPlan& plan, float fov_scale = 1.0f) {
    if (plan.wide && std::fabs(p.aspect - kAspect169) < 0.01f) p.aspect = plan.aspect;
    if (fov_scale != 1.0f && p.fovy > 0.0f) p.fovy = std::clamp(p.fovy * fov_scale, 0.1745f, 2.7925f);
    return p;
}

// The right stick from mouse motion: counts since the last read, as a deflection (-1..1 each way).
inline void mouse_to_stick(float dx, float dy, float counts_for_full, float& sx, float& sy) {
    if (counts_for_full <= 0.0f) counts_for_full = 1.0f;
    sx = std::clamp(sx + dx / counts_for_full, -1.0f, 1.0f);
    sy = std::clamp(sy - dy / counts_for_full, -1.0f, 1.0f);  // mouse down = stick down
}

}  // namespace nx::game
