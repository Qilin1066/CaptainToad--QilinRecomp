#include "scene_motion.hpp"

#include <algorithm>
#include <cmath>

namespace nx::render::detail {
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
    for (size_t i = 0; i < 4; ++i) result[i][i] = 1;
    for (size_t column = 0; column < 4; ++column) {
        size_t pivot = column;
        for (size_t row = column + 1; row < 4; ++row)
            if (std::abs(a[row][column]) > std::abs(a[pivot][column])) pivot = row;
        const double divisor = a[pivot][column];
        if (!std::isfinite(divisor) || std::abs(divisor) < 1e-12) return std::nullopt;
        std::swap(a[column], a[pivot]);
        std::swap(result[column], result[pivot]);
        for (size_t i = 0; i < 4; ++i) {
            a[column][i] /= divisor;
            result[column][i] /= divisor;
        }
        for (size_t row = 0; row < 4; ++row) {
            if (row == column) continue;
            const double factor = a[row][column];
            for (size_t i = 0; i < 4; ++i) {
                a[row][i] -= factor * a[column][i];
                result[row][i] -= factor * result[column][i];
            }
        }
    }
    return result;
}

Matrix world_to_image(const SceneCapture& scene, uint32_t width, uint32_t height, bool minus_w) {
    Matrix view{}, projection{};
    view[3][3] = 1;
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = 0; j < 4; ++j) {
            if (i < 3) view[i][j] = scene.camera[i * 4 + j];
            projection[i][j] = scene.projection[i * 4 + j];
        }
    const double half_width = 0.5 * width, half_height = 0.5 * height;
    const double depth_scale = minus_w ? 0.5 : 1.0;
    // NVN's clip-space +Y points up. Vulkan replays it into a viewport with negative height.
    const Matrix viewport{{{half_width, 0, 0, half_width}, {0, -half_height, 0, half_height},
                           {0, 0, depth_scale, 1.0 - depth_scale}, {0, 0, 0, 1}}};
    return multiply(viewport, multiply(projection, view));
}

}  // namespace

std::optional<Reprojection> scene_reprojection(const SceneCapture& current, const SceneCapture& previous,
                                               uint32_t width, uint32_t height, bool minus_w) {
    if (!width || !height || current.view != previous.view) return std::nullopt;
    const auto image_to_world = inverse(world_to_image(current, width, height, minus_w));
    if (!image_to_world) return std::nullopt;
    const Matrix matrix = multiply(world_to_image(previous, width, height, minus_w), *image_to_world);
    Reprojection result{};
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = 0; j < 4; ++j) {
            const float value = float(matrix[i][j]);
            if (!std::isfinite(value)) return std::nullopt;
            result[i * 4 + j] = value;
        }
    return result;
}

}  // namespace nx::render::detail
