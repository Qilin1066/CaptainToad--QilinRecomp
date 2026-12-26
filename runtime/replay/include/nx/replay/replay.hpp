// Replays and frame capture for the program (docs/testing.md): what the runtime core calls. One per process.
//
//   TOAD_REPLAY=1 | <script>   deterministic run: the guest's clocks fixed (clock.hpp), input from the script
//                              (script.hpp) or none, nothing from the host's controllers
//   TOAD_REPLAY_FRAMES=n       the run ends at frame n (presents), once its picture is captured
//   TOAD_PICTURE_HASHES=<file> each picture shown, hashed (capture.hpp); "1": into the log
//   TOAD_HASH_FRAMES=<frames>  only those (script.hpp's FrameSet: "1,60,100-200,every:60"); default all
//   TOAD_SHOTS=<dir>           PNG files: the script's shot lines, and TOAD_SHOT_FRAMES=<frames>
//   TOAD_HEADLESS=1            no window (implied by hashes and pictures: read_back is headless only)
//
// The core's side:
//   main:             start_from_env(); a headless Display when headless(); hid::set_pad_source(pad_source())
//                     when active(), with hid::Config's stick_pointer and mouse_gyro off; attach_display() once
//                     the main loop runs, before the game starts
//   nn::os / nn::time: system_tick() and posix_seconds() when active(); calendar time in UTC
//   present (guest):  on_present() after nx::render::present(); waits, while pictures are captured, until the
//                     main thread has captured it (lockstep: every frame's picture is the frame's)
//   main loop:        after nx::render::pump(): shown(nx::render::presented(), read_back, width, height);
//                     exit once finished(), reporting a failure if capture_failed() is true
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nx/hid/hid.hpp"

namespace nx::replay {

struct Settings {
    bool active = false;      // TOAD_REPLAY
    std::string script;       // its file; empty: no input
    uint64_t end_frame = 0;   // TOAD_REPLAY_FRAMES
    std::string hashes;       // TOAD_PICTURE_HASHES
    std::string hash_frames;  // TOAD_HASH_FRAMES
    std::string shot_dir;     // TOAD_SHOTS
    std::string shot_frames;  // TOAD_SHOT_FRAMES
    bool shot_index = false;  // TOAD_SHOT_INDEX
    uint64_t shot_limit = 0, shot_byte_limit = 0;
    bool headless = false;    // TOAD_HEADLESS
    bool by_position = true;  // hid::Config::by_position (the script names the Switch's buttons)
};
using Getenv = std::function<const char*(const char*)>;
// The settings from the environment (`get`: std::getenv; tests pass their own). False with `error` if a value
// isn't one.
bool settings_from(const Getenv& get, Settings& out, std::string& error);
// Apply the replay options on the command line over the environment and pass other options to the game.
bool settings_from_args(const Getenv& get, std::span<const std::string> args, Settings& out,
                       std::vector<std::string>& game_args, std::string& error);
// Read the real environment and remove replay arguments before opening any output.
bool settings_from_environment(Settings& settings, std::string& error, std::vector<std::string>* args = nullptr);

// Where messages go (default: stderr, "replay: ..."). The core passes its log.
void set_log(void (*log)(const char* line));

// Takes the settings: the script loaded, the hash file opened. False (`error`) if they can't be.
bool start(const Settings& settings, std::string& error);
// Start parsed settings and report errors and active capture options to the replay log.
bool start_reported(const Settings& settings);
// The same from the environment; logs and returns false on a bad setting (the core stops then).
bool start_from_env(std::vector<std::string>* args = nullptr);
// Back to nothing (tests).
void stop();

bool active();     // a replay: fixed clocks, scripted input
bool capturing();  // pictures wanted (hashes, PNGs, or a script waiting for a hash)
bool headless();   // no window wanted
nx::hid::PadSource* pad_source();  // the script's controllers (null unless active)

// Where the script's "control" lines go: called on the game's thread, once a control (script.hpp's kControls) goes down
// or up. Set before the game starts.
void set_control_sink(void (*sink)(std::string_view name, bool held));
// And its "mouse" lines: once a frame while the script moves it.
void set_mouse_sink(void (*sink)(float dx, float dy));

// ---- the guest's clocks (active only) ----
uint64_t system_tick();  // 19.2 MHz
int64_t posix_seconds();
// The core's thread scheduler under a replay (runtime/src/guest_sched.cpp): the tick without a reading, and time moved on
// to `tick` while every guest thread waits for it (a sleep, a timeout, the next vsync). Never backwards.
uint64_t clock_now();
void clock_advance_to(uint64_t tick);

// ---- the frames ----
void on_present();                // the guest's thread, after each present
void mark(std::string_view name);  // the game reached a named point (scripts' mark:name)
uint64_t frame();                 // presents so far
bool capture_failed();            // at least one requested picture or output could not be captured

// The main thread draws (shown() will be called): on_present then waits for requested captures and completion.
void attach_display();
// The main thread, after each pump: `presented` presents shown so far; `read_back` gives the last one's picture
// (RGBA8, width x height), called only when it's wanted.
void shown(uint64_t presented, const std::function<std::vector<uint8_t>()>& read_back, uint32_t width, uint32_t height);
// The end frame reached and captured: the core exits (0).
bool finished();

}  // namespace nx::replay
