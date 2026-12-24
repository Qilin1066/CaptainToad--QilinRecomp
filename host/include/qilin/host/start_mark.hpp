// A start that never shows the game's first picture leaves a file, <game>.starting, in the data
// folder; it goes at the first picture. The start after one leaves other programs' Vulkan overlays
// and recorders out of the game (Gpu::leave_out_overlays): one that misbehaves can keep a window
// black, or end the game, with nothing said. From Ridge Racer 7's.
//
// QILIN_VULKAN_LAYERS=off always leaves them out, =on never does.
#pragma once

#include <filesystem>
#include <string>

namespace qilin::host {

// Before the window is made: decides, writes the file, and returns why the overlays are left out
// (for the log; empty: they aren't). `folder`: the data folder.
std::string begin_start(const std::filesystem::path& folder);
// The first picture has been shown (or the player has closed the window before it): the file goes.
// Costs nothing after the first call.
void start_done();

}  // namespace qilin::host
