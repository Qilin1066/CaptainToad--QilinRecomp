#pragma once
// The window's icon where the program file can't hold one (Linux): the launcher's, a light play triangle on a rounded
// blue square (tools/player-kit/launcher/make_icon.py), drawn at the size asked for.
#include <algorithm>
#include <cstdint>
#include <vector>

namespace qilin::host {

// `size` x `size` pixels, red, green, blue and alpha bytes.
inline std::vector<uint8_t> window_icon(int size) {
    constexpr int kTop[3] = {0x2F, 0x6F, 0xE0}, kBottom[3] = {0x16, 0x2E, 0x7A}, kMark[3] = {0xF4, 0xF7, 0xFF};
    constexpr int kSamples = 4;  // each way
    const auto in_square = [](double x, double y) {
        constexpr double lo = 0.03, hi = 0.97, radius = 0.22;
        const double dx = x - std::clamp(x, lo + radius, hi - radius), dy = y - std::clamp(y, lo + radius, hi - radius);
        return x >= lo && x <= hi && y >= lo && y <= hi && dx * dx + dy * dy <= radius * radius;
    };
    const auto in_triangle = [](double x, double y) {  // (0.37, 0.26), (0.37, 0.74), (0.76, 0.5)
        return x >= 0.37 && y - 0.26 >= (x - 0.37) * (0.24 / 0.39) && 0.74 - y >= (x - 0.37) * (0.24 / 0.39);
    };
    std::vector<uint8_t> out;
    if (size < 1) return out;
    out.reserve(size_t(size) * size_t(size) * 4);
    for (int py = 0; py < size; ++py)
        for (int px = 0; px < size; ++px) {
            int cover = 0, mark = 0;
            for (int s = 0; s < kSamples * kSamples; ++s) {
                const double x = (px + (s % kSamples + 0.5) / kSamples) / size, y = (py + (s / kSamples + 0.5) / kSamples) / size;
                if (!in_square(x, y)) continue;
                ++cover;
                mark += in_triangle(x, y);
            }
            const double down = double(py) / std::max(size - 1, 1), light = cover ? double(mark) / cover : 0;
            for (int c = 0; c < 3; ++c) {
                const double base = kTop[c] + (kBottom[c] - kTop[c]) * down;
                out.push_back(cover ? uint8_t(base + (kMark[c] - base) * light + 0.5) : uint8_t(0));
            }
            out.push_back(uint8_t(255 * cover / (kSamples * kSamples)));
        }
    return out;
}

}  // namespace qilin::host
