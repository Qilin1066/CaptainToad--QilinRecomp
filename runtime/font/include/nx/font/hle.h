// nn::pl's shared font functions for the game (hle_pl.cpp registers them with NX_HLE).
#pragma once

#include <filesystem>
#include <vector>

namespace nx::font {

// The folders to look in for fonts (shared_font.h), before the game first asks: the data folder's "fonts".
void set_font_dirs(std::vector<std::filesystem::path> dirs);

}  // namespace nx::font
