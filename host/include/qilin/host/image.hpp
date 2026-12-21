// PNG files of RGBA8 pictures, through SDL's own reader and writer (SDL 3.4): the
// texture packs' files (toad/src/texture.cpp), as Toy Commander and Billy Hatcher
// QilinRecomp read and write them.
#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

// `rgba`: width * height pixels, rows top to bottom, each pixel's bytes red, green,
// blue, alpha. False, with the reason in `error`, if it can't be written or read.
// At most 16384 pixels each way.
bool save_png(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint8_t* rgba, std::string& error);
bool save_png(const std::filesystem::path& file, uint32_t width, uint32_t height, std::span<const uint8_t> rgba, std::string& error);
bool load_png(const std::filesystem::path& file, uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba, std::string& error);

}  // namespace qilin::host
