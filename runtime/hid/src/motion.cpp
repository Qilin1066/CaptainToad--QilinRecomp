#include "nx/hid/hid.hpp"

#include <cmath>

namespace nx::hid {

namespace {
constexpr float kTwoPi = 6.28318530717958647692f;
// How hard the accelerometer pulls the orientation back (rad/s per unit of error): drift is gone in a few seconds
// and a shake does little.
constexpr float kCorrection = 0.5f;
}  // namespace

void MotionFusion::reset() {
    q_[0] = 1, q_[1] = q_[2] = q_[3] = 0;
    angle_ = {0, 0, 0};
}

Float3 MotionFusion::gravity() const {
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    // The world's down, (0, 0, -1), seen from the sensor: minus the rotation's third row.
    return {-2.0f * (x * z - w * y), -2.0f * (y * z + w * x), -(1.0f - 2.0f * (x * x + y * y))};
}

void MotionFusion::direction(Float3 out[3]) const {
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    out[0] = {1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y + w * z), 2.0f * (x * z - w * y)};
    out[1] = {2.0f * (x * y - w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z + w * x)};
    out[2] = {2.0f * (x * z + w * y), 2.0f * (y * z - w * x), 1.0f - 2.0f * (x * x + y * y)};
}

void MotionFusion::recentre(bool level) {
    if (level) {
        reset();
        return;
    }
    // Where the controller's top (its y) points, seen from above; its right side (x) when the top points up or down.
    Float3 d[3];
    direction(d);
    float heading;
    if (d[1].x * d[1].x + d[1].y * d[1].y > 0.1f) heading = std::atan2(-d[1].x, d[1].y);  // y to +y
    else heading = std::atan2(d[0].y, d[0].x);                                           // x to +x
    // Turned back by that about the world's z: q' = (cos(-h/2), 0, 0, sin(-h/2)) (x) q.
    const float c = std::cos(-heading * 0.5f), s = std::sin(-heading * 0.5f);
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    q_[0] = c * w - s * z;
    q_[1] = c * x - s * y;
    q_[2] = c * y + s * x;
    q_[3] = c * z + s * w;
    angle_.z = 0;
}

void MotionFusion::update(const MotionSample& s, float dt, bool correct) {
    if (!(dt > 0)) return;
    angle_.x += s.angular_velocity.x * dt;
    angle_.y += s.angular_velocity.y * dt;
    angle_.z += s.angular_velocity.z * dt;
    float wx = s.angular_velocity.x * kTwoPi, wy = s.angular_velocity.y * kTwoPi, wz = s.angular_velocity.z * kTwoPi;
    if (correct) {
        const Float3 a = s.acceleration;
        const float len = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
        if (len > 0.5f && len < 1.5f) {  // about 1 G: the controller isn't being swung
            const Float3 m{a.x / len, a.y / len, a.z / len};
            const Float3 v = gravity();
            // Turn the estimate towards the measurement: their cross product, as an extra angular velocity.
            wx += kCorrection * (m.y * v.z - m.z * v.y);
            wy += kCorrection * (m.z * v.x - m.x * v.z);
            wz += kCorrection * (m.x * v.y - m.y * v.x);
        }
    }
    // q' = q (x) (1, w dt / 2), in the sensor's own frame; then normalised.
    const float hx = wx * dt * 0.5f, hy = wy * dt * 0.5f, hz = wz * dt * 0.5f;
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    float n[4] = {w - x * hx - y * hy - z * hz, x + w * hx + y * hz - z * hy, y + w * hy - x * hz + z * hx,
                  z + w * hz + x * hy - y * hx};
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2] + n[3] * n[3]);
    if (len < 1e-6f) {
        reset();
        return;
    }
    for (int k = 0; k < 4; ++k) q_[k] = n[k] / len;
}

}  // namespace nx::hid
