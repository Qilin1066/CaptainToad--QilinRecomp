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
    p.width = even_extent(double(p.height) * aspect);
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

// The 3D scene's buffer along one axis: the game's size (its dynamic resolution's level, at most `native`, the game's
// own frame buffer) as much larger as the frame buffer is than `native`, in whole 8-pixel blocks as the game's.
inline int32_t scene_buffer_size(int32_t game, uint32_t native, uint32_t frame) {
    if (game <= 0 || !native || frame <= native) return game;
    const int64_t size = int64_t(game) * frame / native / 8 * 8;
    return int32_t(std::min<int64_t>(std::max<int64_t>(size, game), std::min<uint32_t>(INT32_MAX, frame)));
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
// with HudPlace::edges, the parts of the HUD at the sides move out to the screen's edges (layout_plan).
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

// A pane under a screen-sized layout, as layout_pane sees it. `origin_h`: where in its parent its position is
// measured from (nn::ui2d's parent-relative origin: 0 centre, 1 left, 2 right).
struct PaneView {
    float x = 0.0f;              // its translation
    float width = 0.0f, height = 0.0f;  // its size times its scale
    int origin_h = 0;
    bool has_children = false;
};
// What to do with it on a screen `widen` times as wide as the layout (`layout_w` x `layout_h`).
struct PaneAction {
    bool widen = false;    // a screen-sized pane: as wide as the screen (an overlay covers it all; a container's
                           // panes anchored left or right reach its edges)
    bool descend = false;  // a screen-sized container: the same for its own panes
    float shift = 0.0f;    // edges: a pane at a side moved out by the extra width on that side
};
inline PaneAction layout_pane(const PaneView& p, float layout_w, float layout_h, float widen, HudPlace place) {
    PaneAction a;
    if (widen <= 1.0f || layout_w <= 0.0f) return a;
    const bool screen_sized = p.width >= layout_w * 0.99f && p.height >= layout_h * 0.99f;
    if (screen_sized) {
        // Centred, only what covers the screen (a fade, a dim) widens: a container would carry its anchored panes
        // out of the 16:9 middle.
        a.widen = place == HudPlace::edges || !p.has_children;
        a.descend = place == HudPlace::edges && p.has_children;
        return a;
    }
    // Edges: what sits in a side quarter of the screen (and is narrower than half of it: not a bar across the
    // middle), measured from the centre, moves out with that side. Panes anchored to a side already follow the
    // widened parent.
    if (place == HudPlace::edges && p.origin_h == 0 && std::fabs(p.x) >= layout_w * 0.25f && p.width < layout_w * 0.5f)
        a.shift = (p.x > 0.0f ? 0.5f : -0.5f) * layout_w * (widen - 1.0f);
    return a;
}

// agl::sdw::ShadowMap::setSize's square: the game's own times `scale` (1, 2 or 4), at most 8192 a side, a multiple
// of 8 as setSize rounds it.
inline int shadow_size(int game, int scale) {
    if (game <= 0 || scale <= 1) return game;
    return int(std::min(int64_t(game) * std::min(scale, 4), int64_t{8192})) & ~7;
}

// The right stick from mouse motion: counts since the last read, as a deflection (-1..1 each way).
inline void mouse_to_stick(double dx, double dy, float counts_for_full, float& sx, float& sy) {
    if (!std::isfinite(counts_for_full) || counts_for_full <= 0.0f) counts_for_full = 1.0f;
    if (std::isfinite(dx)) sx = float(std::clamp(sx + dx / counts_for_full, -1.0, 1.0));
    if (std::isfinite(dy)) sy = float(std::clamp(sy - dy / counts_for_full, -1.0, 1.0));  // mouse down = stick down
}

// A blend towards a target by `rate` each step, made `steps` times with the same target in one: the rate that
// does it at once (agl::pfx::AutoExposure's BlendRateUp/Down on a frame of several steps). Rates outside 0..1 are
// the game's own and are left.
inline float blend_for_steps(float rate, int steps) {
    if (steps <= 1 || !(rate > 0.0f) || !(rate < 1.0f)) return rate;
    return -std::expm1(float(steps) * std::log1p(-rate));
}

}  // namespace nx::game
