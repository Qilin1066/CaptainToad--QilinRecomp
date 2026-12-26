// iPadOS and iOS (QILIN_IOS builds only): what the system needs that the
// desktops don't, as Toy Commander's. docs/platforms.md has the design
// ("The game on iPadOS").
//
// Runtime code: no std::format.
#pragma once

#include <cstddef>
#include <filesystem>

#if defined(QILIN_IOS)
#include <TargetConditionals.h>
#if !defined(__APPLE__) || !TARGET_OS_IOS
#error "QILIN_IOS is for iPadOS and iOS builds only (CMAKE_SYSTEM_NAME=iOS)"
#endif
#endif

namespace qilin::host::ios {

// First thing in main: SDL's hints for a full-screen game (landscape, the
// home indicator hidden and the screen's edges kept for the game), SDL's
// video (for messages before the window opens), the data folder made, and
// the log (stderr) moved into it as `log_name` (the one before it kept as
// `old_log_name`), unless QILIN_LOG=console.
void start(const char* log_name, const char* old_log_name);
// The log file start() opened (empty with QILIN_LOG=console, or if it
// couldn't be made: stderr is then left as it was).
const std::filesystem::path& log_file();

// QILIN_IOS_SELFTEST=1 (CI, in the Simulator): the start-up runs as far as
// it can without the game's data, logging instead of showing messages, then
// opens the window and draws with MoltenVK (self_test_display).
bool self_test();

// The app's Documents folder: what the Files app shows as On My iPad, <the
// game's name>. The game's data goes there.
std::filesystem::path documents();

// A message with one button, waited for. In the self test: logged only.
void tell(const char* title, const char* text);
// A message with two buttons: true for `yes`. In the self test: logged, false.
bool ask(const char* title, const char* text, const char* yes, const char* no);
// For rt::on_fatal and die(): what stopped the game, shown before the app ends.
void show_fatal(const char* message);

// The folder stays out of the device's backup: Documents is backed up whole (to iCloud's 5 GB, by default), and the game's
// files are gigabytes that the player has already. The saves, in the data folder, stay in it.
void leave_out_of_backup(const std::filesystem::path& folder);

// The main thread's stack is 1 MB on iOS, too little for the game (the
// desktops give it 8 or 16 MB): runs body(arg) on a stack of `bytes` of its
// own, still on the main thread (UIKit's and SDL's), and returns what it
// returns. body must not throw.
int run_on_big_stack(int (*body)(void*), void* arg, size_t bytes);

// The self test's second half: the window, MoltenVK's device and a few
// frames presented. Ends the program (exit 0), or through die().
[[noreturn]] void self_test_display();

}  // namespace qilin::host::ios
