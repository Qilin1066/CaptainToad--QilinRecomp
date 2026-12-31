// A start that never shows the game's first picture leaves a file, <game>.starting, in the data
// folder; it goes once pictures have been shown for a minute. (Not at the first: one taken by the window
// can still be black on the screen, and the player who saw nothing closes it or ends it.) The start after one leaves other programs' Vulkan overlays
// and recorders out of the game (Gpu::leave_out_overlays): one that misbehaves can keep a window
// black, or end the game, with nothing said. From Ridge Racer 7's.
//
// QILIN_VULKAN_LAYERS=off always leaves them out, =on never does.
#pragma once

#include <chrono>
#include <filesystem>
#include <string>

namespace qilin::host {

// Before the window is made: decides, writes the file, and returns why the overlays are left out
// (for the log; empty: they aren't). `folder`: the data folder.
std::string begin_start(const std::filesystem::path& folder);
// A picture has been handed to the window: a minute after the first the file goes. Costs nothing after that.
void start_shows(std::chrono::steady_clock::time_point now);
// The player has seen the game (its menu's own Quit): the file goes now.
void start_done();

}  // namespace qilin::host
