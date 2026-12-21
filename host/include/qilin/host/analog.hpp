// Analogue inputs without SDL: shared by the host and regression tests.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace qilin::host {
// Separate press and release thresholds prevent a noisy axis repeatedly
// pressing a dodge or a trigger at the threshold. Percentages of full travel.
inline bool axis_pressed(int value, unsigned threshold, bool held) {
    const int press = static_cast<int>(std::clamp(threshold, 5u, 95u)) * 32767 / 100;
    const int release = std::max(0, press - 32767 * 5 / 100);
    return value > (held ? release : press);
}
inline float pointer_axis(int value, unsigned deadzone) {
    const float zone = float(std::min(deadzone, 95u)) / 100.0f;
    const float f = std::clamp(float(value) / 32767.0f, -1.0f, 1.0f);
    return std::fabs(f) <= zone ? 0.0f : (f - std::copysign(zone, f)) / (1.0f - zone);
}

inline std::pair<float, float> stick_axes(int x, int y, unsigned deadzone, bool circular, unsigned curve = 100) {
    float u, v, travel;
    if (circular) {
        u = std::clamp(float(x) / 32767.0f, -1.0f, 1.0f);
        v = std::clamp(float(y) / 32767.0f, -1.0f, 1.0f);
        const float zone = float(std::min(deadzone, 95u)) / 100.0f;
        const float radius = std::sqrt(u * u + v * v);
        if (radius <= zone) return {0.0f, 0.0f};
        travel = (std::min(radius, 1.0f) - zone) / (1.0f - zone);
        const float scale = travel / radius;
        u *= scale;
        v *= scale;
    } else {
        u = pointer_axis(x, deadzone);
        v = pointer_axis(y, deadzone);
        travel = std::max(std::fabs(u), std::fabs(v));
    }
    if (curve != 100 && travel > 0.0f && travel < 1.0f) {
        const float exponent = float(std::clamp(curve, 50u, 300u)) / 100.0f;
        const float scale = std::pow(travel, exponent) / travel;
        u *= scale;
        v *= scale;
    }
    return {u, v};
}

using StickPair = std::array<std::pair<int, int>, 2>;
inline StickPair route_sticks(StickPair input, bool swap, bool has_both_sticks) {
    if (swap && has_both_sticks) std::swap(input[0], input[1]);
    return input;
}
}  // namespace qilin::host
