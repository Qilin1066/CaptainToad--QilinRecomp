// nn::pl's shared font functions for the game (hle_pl.cpp registers them with NX_HLE).
#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace nx::font {

// The folders to look in for fonts (shared_font.h), before the game first asks: the data folder's "fonts".
// `language`: the console's language code, asked as the first font is looked for (nullptr: not Japanese).
void set_font_dirs(std::vector<std::filesystem::path> dirs, std::string (*language)() = nullptr);

// The types the game has text for (fonts_needed), before read_ahead: another is answered with the standard font unless the
// player's own folder has one for it. All of them where this isn't called.
void set_fonts_needed(const std::array<bool, 6>& needed);

// Begins to read the fonts the game asks for as it starts, on a thread of its own (some 60 MB in Windows' folder).
void read_ahead();

}  // namespace nx::font
