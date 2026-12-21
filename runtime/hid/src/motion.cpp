#include "nx/hid/hid.hpp"

#include <cmath>

namespace nx::hid {

namespace {
constexpr double kPi = 3.14159265358979323846;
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
    if (!(dt > 0) || !std::isfinite(dt)) return;
    const Float3 angle{angle_.x + s.angular_velocity.x * dt, angle_.y + s.angular_velocity.y * dt,
                       angle_.z + s.angular_velocity.z * dt};
    if (!std::isfinite(angle.x) || !std::isfinite(angle.y) || !std::isfinite(angle.z)) return;
    const double half_turn = kPi * dt;
    double hx = s.angular_velocity.x * half_turn;
    double hy = s.angular_velocity.y * half_turn;
    double hz = s.angular_velocity.z * half_turn;
    if (correct) {
        const Float3 a = s.acceleration;
        const float len = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
        if (len > 0.5f && len < 1.5f) {  // about 1 G: the controller isn't being swung
            const Float3 m{a.x / len, a.y / len, a.z / len};
            const Float3 v = gravity();
            // Turn the estimate towards the measurement: their cross product, as an extra angular velocity.
            const double correction = kCorrection * double(dt) / 2;
            hx += correction * (m.y * v.z - m.z * v.y);
            hy += correction * (m.z * v.x - m.x * v.z);
            hz += correction * (m.x * v.y - m.y * v.x);
        }
    }
    // Apply the rotation over the whole sample interval, in the sensor's
    // own frame. Small sensor steps use the first terms of cos(t) and sinc(t).
    const double half_angle_squared = hx * hx + hy * hy + hz * hz;
    double real, scale;
    if (half_angle_squared < 0.0001) {
        real = 1 - half_angle_squared / 2;
        scale = 1 - half_angle_squared / 6;
    } else {
        const double half_angle = std::sqrt(half_angle_squared);
        real = std::cos(half_angle);
        scale = std::sin(half_angle) / half_angle;
    }
    const float qr = static_cast<float>(real);
    const float qx = static_cast<float>(hx * scale);
    const float qy = static_cast<float>(hy * scale);
    const float qz = static_cast<float>(hz * scale);
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    const float n[] = {w * qr - x * qx - y * qy - z * qz, x * qr + w * qx + y * qz - z * qy,
                       y * qr + w * qy - x * qz + z * qx, z * qr + w * qz + x * qy - y * qx};
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2] + n[3] * n[3]);
    if (!std::isfinite(len) || len < 1e-6f) return;
    angle_ = angle;
    for (int k = 0; k < 4; ++k) q_[k] = n[k] / len;
}

}  // namespace nx::hid
