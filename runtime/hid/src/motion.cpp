#include "nx/hid/hid.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace nx::hid {

namespace {
constexpr double kPi = 3.14159265358979323846;
// How hard the accelerometer pulls the orientation back (rad/s per unit of error): drift is gone in a few seconds
// and a shake does little.
constexpr float kCorrection = 0.5f;

// GyroRest: how long every axis stays within how much (turns a second: one degree a second; G), and the largest error
// a gyroscope has (three degrees a second): more is a turn.
constexpr double kRestSeconds = 1.5;
constexpr unsigned kRestReadings = 30;
constexpr float kRestTurn = 1.0f / 360.0f, kRestPull = 0.02f, kLargestError = 3.0f / 360.0f;
constexpr float kSteepestAim = 75.0f / 360.0f;  // MotionFusion::aim's pitch, up and down
}  // namespace

void GyroRest::begin() {
    count_ = 0;
    seconds_ = 0;
    std::fill(std::begin(sum_), std::end(sum_), 0.0);
}

MotionSample GyroRest::correct(MotionSample s, float dt) {
    const float now[6] = {s.angular_velocity.x, s.angular_velocity.y, s.angular_velocity.z,
                          s.acceleration.x, s.acceleration.y, s.acceleration.z};
    if (!count_) {
        std::copy(std::begin(now), std::end(now), std::begin(low_));
        std::copy(std::begin(now), std::end(now), std::begin(high_));
    }
    bool still = true;
    for (int k = 0; k < 6; ++k) {
        low_[k] = std::min(low_[k], now[k]);
        high_[k] = std::max(high_[k], now[k]);
        still = still && high_[k] - low_[k] <= (k < 3 ? kRestTurn : kRestPull) && (k >= 3 || std::abs(now[k]) <= kLargestError);
    }
    if (!still) {
        begin();
    } else {
        for (int k = 0; k < 3; ++k) sum_[k] += now[k];
        ++count_;
        seconds_ += dt;
        if (seconds_ >= kRestSeconds && count_ >= kRestReadings) {
            const double by = known_ ? 0.25 : 1.0, n = count_;
            error_.x += float((sum_[0] / n - error_.x) * by);
            error_.y += float((sum_[1] / n - error_.y) * by);
            error_.z += float((sum_[2] / n - error_.z) * by);
            known_ = true;
            begin();
        }
    }
    s.angular_velocity.x -= error_.x;
    s.angular_velocity.y -= error_.y;
    s.angular_velocity.z -= error_.z;
    return s;
}

void MotionFusion::reset() {
    q_[0] = 1, q_[1] = q_[2] = q_[3] = 0;
    angle_ = {0, 0, 0};
    pitch_ = 0;
    settled_ = false;
}

// The least turn that gives the sensor the gravity it feels: from (0, 0, -1), the world's down, to `down`.
void MotionFusion::settle(Float3 down) {
    float w = 1.0f - down.z, x = -down.y, y = down.x;
    if (w < 1e-4f) w = 0, x = 1, y = 0;  // face down: half a turn about its own x
    const float len = std::sqrt(w * w + x * x + y * y);
    q_[0] = w / len, q_[1] = x / len, q_[2] = y / len, q_[3] = 0;
}

std::array<float, 4> MotionFusion::quaternion() const {
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    if (pitch_ == 0) return {w, x, y, z};
    const float half = float(kPi) * pitch_, c = std::cos(half), s = std::sin(half);
    const float a = s * side_.x, b = s * side_.y, d = s * side_.z;  // q (x) (c, a, b, d)
    return {w * c - x * a - y * b - z * d, w * a + x * c + y * d - z * b, w * b - x * d + y * c + z * a, w * d + x * b - y * a + z * c};
}

float MotionFusion::aim(float yaw, float pitch, Float3 side) {
    if (!std::isfinite(yaw) || !std::isfinite(pitch)) return 0;
    const float half = float(kPi) * yaw, c = std::cos(half), s = std::sin(half);
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];  // (c, 0, 0, s) (x) q
    q_[0] = c * w - s * z, q_[1] = c * x - s * y, q_[2] = c * y + s * x, q_[3] = c * z + s * w;
    side_ = side;
    const float before = pitch_;
    pitch_ = std::clamp(pitch_ + pitch, -kSteepestAim, kSteepestAim);
    const float turned = pitch_ - before;
    angle_.x += side.x * turned, angle_.y += side.y * turned, angle_.z += side.z * turned + yaw;
    return turned;
}

// conj(p) v p, p the pitch's own turn as in quaternion().
Float3 MotionFusion::pitched(Float3 v) const {
    if (pitch_ == 0) return v;
    const float turn = -2.0f * float(kPi) * pitch_, c = std::cos(turn), s = std::sin(turn);
    const Float3 k = side_;
    const float along = (k.x * v.x + k.y * v.y + k.z * v.z) * (1 - c);
    return {v.x * c + (k.y * v.z - k.z * v.y) * s + k.x * along, v.y * c + (k.z * v.x - k.x * v.z) * s + k.y * along,
            v.z * c + (k.x * v.y - k.y * v.x) * s + k.z * along};
}

Float3 MotionFusion::gravity() const {
    Float3 d[3];
    direction(d);
    return {-d[0].z, -d[1].z, -d[2].z};
}

Float3 MotionFusion::felt() const {
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    // The world's down, (0, 0, -1), seen from the sensor: minus the rotation's third row.
    return {-2.0f * (x * z - w * y), -2.0f * (y * z + w * x), -(1.0f - 2.0f * (x * x + y * y))};
}

void MotionFusion::direction(Float3 out[3]) const { directions(quaternion(), out); }

void MotionFusion::directions(const std::array<float, 4>& q, Float3 out[3]) const {
    const float w = q[0], x = q[1], y = q[2], z = q[3];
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
    pitch_ = 0;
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
            // The first reading of a controller: taken to be held as it feels. Begun as if it lay on a table, one held
            // upright (or picked up while it connected) aimed wrong for several seconds, until the pull below had
            // brought it round.
            if (!settled_) settle(m);
            settled_ = true;
            const Float3 v = felt();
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
