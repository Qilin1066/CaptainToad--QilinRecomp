#include "qilin/host/analog.hpp"
#include <cstdio>
#include <cmath>
int main() {
    using namespace qilin::host;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    check(!axis_pressed(16000, 50, false), "resting below threshold");
    check(axis_pressed(17000, 50, false), "crossing press threshold");
    check(axis_pressed(15500, 50, true), "jitter does not release a held input");
    check(!axis_pressed(14000, 50, true), "releasing below hysteresis");
    check(!axis_pressed(15500, 50, false), "jitter cannot press it again");
    check(axis_pressed(32768, 95, false), "negative stick endpoint (negated INT16_MIN)");
    check(!axis_pressed(0, 5, true), "centre always releases");
    check(pointer_axis(8000, 25) == 0, "pointer drift removed");
    check(pointer_axis(-32768, 25) == -1 && pointer_axis(32767, 25) == 1, "both endpoints normalised");
    check(std::fabs(pointer_axis(20000, 25) + pointer_axis(-20000, 25)) < 1e-6f, "pointer symmetry");
    check(std::isfinite(pointer_axis(32767, 100)), "invalid dead zone cannot divide by zero");
    check(stick_axes(5000, 5000, 25, true) == std::pair{0.0f, 0.0f}, "radial stick drift removed");
    const auto [x, y] = stick_axes(32767, -32768, 25, true);
    check(std::fabs(x + y) < 1e-6f && std::fabs(std::hypot(x, y) - 1.0f) < 1e-6f,
          "diagonal stick travel is symmetric and capped at one");
    const auto [diagonal_x, diagonal_y] = stick_axes(6000, 6000, 25, true);
    check(diagonal_x > 0 && diagonal_x == diagonal_y, "a diagonal outside the circular dead zone registers");
    check(stick_axes(20000, -8000, 25, false) == std::pair{pointer_axis(20000, 25), 0.0f},
          "per-axis mode keeps its previous response");
    const auto [linear_x, linear_y] = stick_axes(16000, 8000, 0, false);
    const auto [soft_x, soft_y] = stick_axes(16000, 8000, 0, false, 200);
    const auto [fast_x, fast_y] = stick_axes(16000, 8000, 0, false, 50);
    check(std::fabs(soft_x - linear_x * linear_x) < 1e-6f && std::fabs(soft_x - 2.0f * soft_y) < 1e-6f &&
          fast_x > linear_x && std::fabs(fast_x - 2.0f * fast_y) < 1e-6f && linear_x == 2.0f * linear_y,
          "curve presets change partial travel without turning the stick direction");
    check(stick_axes(32767, -32768, 25, true, 300) == std::pair{x, y} &&
          stick_axes(5000, 5000, 25, true, 50) == std::pair{0.0f, 0.0f},
          "a response curve keeps the circular dead zone and full input");
    const StickPair physical{{{6000, -9000}, {-7000, 12000}}};
    check(route_sticks(physical, true, true) == StickPair{{physical[1], physical[0]}} &&
          route_sticks(physical, true, false) == physical && route_sticks(physical, false, true) == physical,
          "optional stick swapping preserves availability and physical axis directions");
    return failures ? 1 : 0;
}
