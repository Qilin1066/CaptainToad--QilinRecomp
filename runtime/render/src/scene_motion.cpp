#include "scene_motion.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace nx::render::detail {

SceneFrameTiming scene_frame_timing(uint64_t now_ns, uint64_t previous_ns, double grid_hz, bool fixed_time) {
    const uint64_t elapsed = now_ns >= previous_ns ? now_ns - previous_ns : 0;
    const bool reset = previous_ns && !fixed_time && (now_ns < previous_ns || elapsed > 100'000'000);
    const double nominal_ms = 1000.0 / (grid_hz > 0.0 && std::isfinite(grid_hz) ? grid_hz : 60.0);
    const double milliseconds = fixed_time || !previous_ns || reset ? nominal_ms : double(elapsed) / 1e6;
    return {float(std::clamp(milliseconds, 1.0, 100.0)), reset};
}

namespace {

using Matrix = std::array<std::array<double, 4>, 4>;

Matrix multiply(const Matrix& a, const Matrix& b) {
    Matrix product{};
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = 0; j < 4; ++j)
            for (size_t k = 0; k < 4; ++k)
                product[i][j] += a[i][k] * b[k][j];
    return product;
}

std::optional<Matrix> inverse(Matrix a) {
    Matrix result{};
    std::array<double, 4> scales{};
    for (size_t i = 0; i < 4; ++i) {
        result[i][i] = 1;
        for (double value : a[i]) {
            if (!std::isfinite(value)) return std::nullopt;
            scales[i] = std::max(scales[i], std::abs(value));
        }
        if (scales[i] == 0) return std::nullopt;
    }
    for (size_t column = 0; column < 4; ++column) {
        size_t pivot = column;
        double relative = std::abs(a[column][column]) / scales[column];
        for (size_t row = column + 1; row < 4; ++row) {
            const double candidate = std::abs(a[row][column]) / scales[row];
            if (candidate > relative) {
                relative = candidate;
                pivot = row;
            }
        }
        if (!(relative > 4 * std::numeric_limits<double>::epsilon())) return std::nullopt;
        const double divisor = a[pivot][column];
        std::swap(a[column], a[pivot]);
        std::swap(result[column], result[pivot]);
        std::swap(scales[column], scales[pivot]);
        for (size_t i = 0; i < 4; ++i) {
            a[column][i] /= divisor;
            result[column][i] /= divisor;
        }
        for (size_t row = 0; row < 4; ++row) {
            if (row == column) continue;
            const double factor = a[row][column];
            if (factor == 0) continue;
            for (size_t i = 0; i < 4; ++i) {
                a[row][i] -= factor * a[column][i];
                result[row][i] -= factor * result[column][i];
            }
        }
    }
    return result;
}

Matrix world_to_image(const SceneCapture& scene, uint32_t width, uint32_t height, bool minus_w) {
    Matrix clip{};
    for (size_t row = 0; row < 4; ++row) {
        for (size_t column = 0; column < 4; ++column) {
            for (size_t axis = 0; axis < 3; ++axis)
                clip[row][column] += double(scene.projection[row * 4 + axis]) * scene.camera[axis * 4 + column];
        }
        clip[row][3] += scene.projection[row * 4 + 3];
    }
    const double half_width = 0.5 * width, half_height = 0.5 * height;
    // NVN's clip-space +Y points up. Vulkan replays it into a viewport with negative height.
    for (size_t column = 0; column < 4; ++column) {
        clip[0][column] = half_width * (clip[0][column] + clip[3][column]);
        clip[1][column] = half_height * (clip[3][column] - clip[1][column]);
        if (minus_w) clip[2][column] = 0.5 * (clip[2][column] + clip[3][column]);
    }
    return clip;
}

std::optional<Reprojection> reproject(const Matrix& previous, const Matrix& image_to_world) {
    const Matrix matrix = multiply(previous, image_to_world);
    Reprojection result{};
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = 0; j < 4; ++j) {
            const double value = matrix[i][j];
            if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max()) return std::nullopt;
            result[i * 4 + j] = static_cast<float>(value);
        }
    return result;
}

}  // namespace

bool SceneHistory::observe(const SceneCapture& current, uint64_t current_frame, uint32_t depth_width, uint32_t depth_height,
                           bool current_minus_w, std::optional<Reprojection>& motion) {
    motion.reset();
    if (frame == current_frame) return false;
    const auto image_to_world = depth_width && depth_height
                                    ? inverse(world_to_image(current, depth_width, depth_height, current_minus_w))
                                    : std::nullopt;
    if (image_to_world && frame != 0 && frame + 1 == current_frame && width == depth_width && height == depth_height &&
        scene.view == current.view && minus_w == current_minus_w && scene.color == current.color && scene.depth == current.depth &&
        scene.output_width == current.output_width && scene.output_height == current.output_height &&
        std::abs(scene.fov_y - current.fov_y) <= 0.04f) {
        motion = reproject(world_to_image(scene, width, height, minus_w), *image_to_world);
    }
    // Keep the frame number for duplicate captures even if its projection cannot seed the next frame's motion.
    *this = {current, current_frame, image_to_world ? depth_width : 0, depth_height, current_minus_w};
    return true;
}

}  // namespace nx::render::detail
