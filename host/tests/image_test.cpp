#include "qilin/host/capture.hpp"
#include "qilin/host/image.hpp"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}
}

int main() {
    namespace fs = std::filesystem;
    using namespace qilin::host;
    const auto folder = fs::temp_directory_path() /
        ("qilin-image-test-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(folder)) return 1;
    const auto file = folder / fs::path(u8"image-\u4fdd\u5b58.png");
    const std::array<uint8_t, 24> input{
        10, 20, 30, 255, 41, 50, 62, 0, 70, 80, 90, 1,
        90, 80, 70, 127, 20, 40, 60, 140, 60, 40, 20, 250
    };
    std::vector<uint8_t> pixels;
    std::string error = "old error";
    uint32_t width = 0, height = 0;
    check(save_png(file, 3, 2, input, error) && error.empty(), "write RGBA to a Unicode path");
    check(load_png(file, width, height, pixels, error) && width == 3 && height == 2 &&
              pixels == std::vector<uint8_t>(input.begin(), input.end()) && error.empty(),
          "read back both rows with alpha preserved");
    check(!save_png(file, 3, 2, std::span(input).first(23), error) && !error.empty(),
          "a short source cannot replace the image");
    check(!save_png(file, 3, 1, input, error) && !error.empty(), "an oversized source is refused");
    check(load_png(file, width, height, pixels, error) &&
              pixels == std::vector<uint8_t>(input.begin(), input.end()), "failed writes preserve the complete image");

    auto native = file.native();
    native.push_back(fs::path::value_type{});
    native += fs::path(".ignored").native();
    check(!load_png(fs::path(native), width, height, pixels, error) &&
              width == 3 && height == 2 && pixels == std::vector<uint8_t>(input.begin(), input.end()),
          "an embedded NUL in a path is rejected without changing the previous image");

    const auto rgb = png_rgb(input, 3, 2);
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(rgb.data()), std::streamsize(rgb.size()));
    auto opaque = input;
    for (size_t alpha = 3; alpha < opaque.size(); alpha += 4) opaque[alpha] = 255;
    check(load_png(file, width, height, pixels, error) &&
              pixels == std::vector<uint8_t>(opaque.begin(), opaque.end()), "RGB captures decode with opaque alpha");
    if (rgb.size() > 24) {
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(rgb.data()), 24);
        check(!load_png(file, width, height, pixels, error) && width == 3 && height == 2 &&
                  pixels == std::vector<uint8_t>(opaque.begin(), opaque.end()), "a truncated header leaves the previous image intact");
    }
#if defined(_WIN32)
    {
        const auto deep = folder / std::wstring(180, L'a') / std::wstring(180, L'b');
        auto native_dir = deep;
        native_dir.make_preferred();
        const fs::path extended(L"\\\\?\\" + native_dir.native());
        const auto image = deep / fs::path(u8"long-\u4fdd\u5b58.png");
        std::error_code setup;
        fs::create_directories(extended, setup);
        const std::vector<uint8_t> sample{17, 34, 51, 127};
        std::vector<uint8_t> came;
        std::string why;
        uint32_t w = 0, h = 0;
        const bool roundtrip = !setup && save_png(image, 1, 1, sample.data(), why) &&
            load_png(image, w, h, came, why) && w == 1 && h == 1 && came == sample;
        if (!roundtrip) std::fprintf(stderr, "long PNG: %s\n", why.c_str());
        check(roundtrip, "PNG round trip past the Windows path limit");
        fs::remove_all(extended.parent_path(), setup);
    }
#endif
    std::error_code ignored;
    fs::remove(file, ignored);
    fs::remove(folder, ignored);
    return failures != 0;
}
