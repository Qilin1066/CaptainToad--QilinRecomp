#include "nx/hid/hid.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace nx::hid {

using namespace qilin::host;

std::vector<MotionReading> PadSource::take_motion(int) { return {}; }
void PadSource::drain_motion(int player, std::vector<MotionReading>& out) {
    const auto readings = take_motion(player);
    out.assign(readings.begin(), readings.end());
}
bool PadSource::connected(int player) const { return player == 0; }
bool PadSource::mouse(float&, float&, bool&, bool&) const { return false; }
bool PadSource::focused() const { return true; }
bool PadSource::split(PadState&, PadState&) const { return false; }
bool PadSource::split_pad(int player, PadState* out) const {
    PadState keyboard, controller;
    if (!split(keyboard, controller)) return false;
    if (out) *out = player == 0 ? keyboard : player == 1 ? controller : PadState{};
    return true;
}

int32_t stick_axis(float v) {
    if (std::isnan(v)) return 0;
    return int32_t(std::lround(std::clamp(v, -1.0f, 1.0f) * float(kStickMax)));
}

namespace {

// The stick's directions as buttons, past `press` (half way on the console).
uint64_t stick_directions(AnalogStickState s, int32_t press, uint64_t left, uint64_t up, uint64_t right, uint64_t down) {
    uint64_t b = 0;
    if (s.x < -press) b |= left;
    if (s.x > press) b |= right;
    if (s.y > press) b |= up;
    if (s.y < -press) b |= down;
    return b;
}

bool held(const PadState& p, uint32_t bit) { return (p.buttons & bit) != 0; }

}  // namespace

NpadInput map_pad(const PadState& pad, uint32_t style, NpadJoyHoldType hold, bool by_position, int32_t press) {
    NpadInput in;
    const uint32_t dpad = pad.buttons & ~pad.stick_buttons;
    const AnalogStickState ls{stick_axis(pad.left_x), stick_axis(pad.left_y)};
    const AnalogStickState rs{stick_axis(pad.right_x), stick_axis(pad.right_y)};
    // The pad's face buttons by where they are (an Xbox pad's names: A bottom, B right, X left, Y top).
    const bool bottom = held(pad, kPadA), right = held(pad, kPadB), left = held(pad, kPadX), top = held(pad, kPadY);
    uint64_t& b = in.buttons;
    const bool single = style == kStyleJoyLeft || style == kStyleJoyRight;

    if (single && hold == NpadJoyHoldType::Horizontal) {
        // One Joy-Con held sideways: its own buttons and stick turned a quarter, the rail's SL and SR on top.
        if (style == kStyleJoyLeft) {  // stick on the left, the arrow buttons to its right
            if (bottom) b |= kNpadLeft;
            if (right) b |= kNpadDown;
            if (left) b |= kNpadUp;
            if (top) b |= kNpadRight;
            if (held(pad, kPadLB)) b |= kNpadLeftSL;
            if (held(pad, kPadRB)) b |= kNpadLeftSR;
            if (held(pad, kPadLT)) b |= kNpadL;
            if (held(pad, kPadRT)) b |= kNpadZL;
            if (held(pad, kPadStart) || held(pad, kPadBack)) b |= kNpadMinus;
            if (held(pad, kPadL3) || held(pad, kPadR3)) b |= kNpadStickL;
            in.left = {ls.y, -ls.x};
        } else {  // the buttons on the right, the stick to their left
            if (bottom) b |= kNpadA;
            if (right) b |= kNpadX;
            if (left) b |= kNpadB;
            if (top) b |= kNpadY;
            if (held(pad, kPadLB)) b |= kNpadRightSL;
            if (held(pad, kPadRB)) b |= kNpadRightSR;
            if (held(pad, kPadLT)) b |= kNpadR;
            if (held(pad, kPadRT)) b |= kNpadZR;
            if (held(pad, kPadStart) || held(pad, kPadBack)) b |= kNpadPlus;
            if (held(pad, kPadL3) || held(pad, kPadR3)) b |= kNpadStickR;
            in.right = {-ls.y, ls.x};
        }
    } else {
        const bool want_left = style != kStyleJoyRight, want_right = style != kStyleJoyLeft;
        if (want_right) {
            if (by_position ? right : bottom) b |= kNpadA;
            if (by_position ? bottom : right) b |= kNpadB;
            if (by_position ? top : left) b |= kNpadX;
            if (by_position ? left : top) b |= kNpadY;
            if (held(pad, kPadRB)) b |= kNpadR;
            if (held(pad, kPadRT)) b |= kNpadZR;
            if (held(pad, kPadStart)) b |= kNpadPlus;
            if (held(pad, kPadR3)) b |= kNpadStickR;
            in.right = rs;
            // One Joy-Con has one stick: the pad's left one is it too, and its only one where the right one points
            // (a controller without motion sensors).
            if (style == kStyleJoyRight && (!pad.motion || (rs.x == 0 && rs.y == 0))) in.right = ls;
            if (style == kStyleJoyRight && held(pad, kPadL3)) b |= kNpadStickR;
        }
        if (want_left) {
            if (dpad & kPadUp) b |= kNpadUp;
            if (dpad & kPadDown) b |= kNpadDown;
            if (dpad & kPadLeft) b |= kNpadLeft;
            if (dpad & kPadRight) b |= kNpadRight;
            if (held(pad, kPadLB)) b |= kNpadL;
            if (held(pad, kPadLT)) b |= kNpadZL;
            if (held(pad, kPadBack)) b |= kNpadMinus;
            if (held(pad, kPadL3)) b |= kNpadStickL;
            in.left = ls;
        }
    }
    b |= stick_directions(in.left, press, kNpadStickLLeft, kNpadStickLUp, kNpadStickLRight, kNpadStickLDown);
    b |= stick_directions(in.right, press, kNpadStickRLeft, kNpadStickRUp, kNpadStickRRight, kNpadStickRDown);
    return in;
}

bool touch_point(float x, float y, int32_t& px, int32_t& py) {
    const bool on = std::abs(x) <= 1.0f && std::abs(y) <= 1.0f;
    if (std::isnan(x)) x = 0.0f;
    if (std::isnan(y)) y = 0.0f;
    x = std::clamp(x, -1.0f, 1.0f);
    y = std::clamp(y, -1.0f, 1.0f);
    px = std::clamp(int32_t((x + 1.0f) * 0.5f * float(kTouchWidth)), 0, kTouchWidth - 1);
    py = std::clamp(int32_t((1.0f - y) * 0.5f * float(kTouchHeight)), 0, kTouchHeight - 1);
    return on;
}

namespace {
constexpr float kGravity = 9.80665f;
constexpr float kTwoPi = 6.28318530717958647692f;
bool finite_axes(const float* axes) {
    return std::isfinite(axes[0]) && std::isfinite(axes[1]) && std::isfinite(axes[2]);
}
}  // namespace

MotionSample from_host(const MotionReading& r) {
    // The host's axes (x right, y out of the face, z towards the player) to the Switch's (x right, y away from the
    // player, z out of the face); its accelerometer reports gravity's direction, the host's the push against it.
    MotionSample s;
    if (finite_axes(r.accel))
        s.acceleration = {-r.accel[0] / kGravity, r.accel[2] / kGravity, -r.accel[1] / kGravity};
    if (finite_axes(r.gyro))
        s.angular_velocity = {r.gyro[0] / kTwoPi, -r.gyro[2] / kTwoPi, r.gyro[1] / kTwoPi};
    return s;
}

MotionSample sideways_joycon(const MotionSample& s, bool right) {
    const auto turn = [right](Float3 v) {
        return right ? Float3{-v.y, v.x, v.z} : Float3{v.y, -v.x, v.z};
    };
    return {turn(s.acceleration), turn(s.angular_velocity)};
}

MotionSample from_mouse(float dx, float dy, float dt, float turns_per_width) {
    MotionSample s;
    if (!(dt > 0.0f) || !std::isfinite(dt)) return s;
    const double k = double(turns_per_width) * 0.5 / dt;  // the picture is 2 units wide
    const double pitch = dy * k, yaw = -dx * k;
    constexpr double largest = std::numeric_limits<float>::max();
    if (std::abs(pitch) <= largest && std::abs(yaw) <= largest)
        s.angular_velocity = {float(pitch), 0.0f, float(yaw)};
    return s;
}

}  // namespace nx::hid
