// Input scripts for replays (docs/testing.md): one input per line, timed by frames (presents) or by what the game
// showed, played back by Player (player.hpp) as the game's pad, touch screen and motion sensors.
//
//     # frame 120: press A (12 frames); 30 frames after that, hold A and B for 20
//     120 A
//     +30 A B for 20
//     5s lstick 0,1 for 1s          # seconds are 60 frames
//     mark:level_start+10 touch 640,360 for 4
//     hash:0123456789ABCDEF ZR      # once a picture with that hash is shown
//     +0 p2 connect                 # the second player's controller
//     +60 control hide_hud for 30   # one of the program's own controls held (kControls)
//     +0 mouse 4,-1.5 for 60        # the mouse moved, in counts a frame (what turns the camera with mouse_camera)
//     2000 shot title               # title.png (TOAD_SHOTS)
//     3600 end
//
// A line starts no earlier than the line before it: "+N" counts from that line's start, and a mark or a hash is
// looked for from there on.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nx::replay {

inline constexpr uint32_t kFramesPerSecond = 60;
inline constexpr uint32_t kDefaultHold = 12;  // a fifth of a second
inline constexpr int kMaxPlayers = 8;
inline constexpr int32_t kTouchWidth = 1280, kTouchHeight = 720;

// The Switch's buttons, by their names on a Pro Controller (the script's; Player maps them to the host pad's).
enum SwitchButton : uint32_t {
    kSwA = 1u << 0, kSwB = 1u << 1, kSwX = 1u << 2, kSwY = 1u << 3,
    kSwL = 1u << 4, kSwR = 1u << 5, kSwZL = 1u << 6, kSwZR = 1u << 7,
    kSwPlus = 1u << 8, kSwMinus = 1u << 9,
    kSwUp = 1u << 10, kSwDown = 1u << 11, kSwLeft = 1u << 12, kSwRight = 1u << 13,
    kSwLStick = 1u << 14, kSwRStick = 1u << 15,
};
// "A", "zl", "LStick"...: case doesn't matter. 0 for none.
uint32_t button_by_name(std::string_view name);

struct When {
    enum class Kind : uint8_t {
        kFrame,  // at frame `frames`
        kAfter,  // `frames` after the line before started
        kMark,   // `frames` after the game reported `mark` (Player::mark)
        kHash,   // `frames` after a picture hashing to `hash` was shown
    };
    Kind kind = Kind::kFrame;
    uint64_t frames = 0;
    std::string mark;
    uint64_t hash = 0;
};

enum class Action : uint8_t { kButtons, kLeftStick, kRightStick, kTouch, kGyro, kAccel, kShot, kEnd, kConnect, kDisconnect, kControl, kMouse };

// The program's own controls a script can hold, by the settings' names for them.
inline constexpr std::string_view kControls[] = {"hide_hud", "fast_forward"};

struct Line {
    int number = 0;  // in the file, from 1
    When when;
    int player = 0;  // p1 is 0
    Action action = Action::kButtons;
    uint32_t buttons = 0;  // SwitchButton bits
    // Sticks: x, y (-1 to 1, y up). Gyro: turns a second about the Switch's x, y, z. Accel: G on them. Mouse: counts.
    float value[3]{};
    int32_t touch_x = 0, touch_y = 0;  // touch screen pixels, 0..1279 and 0..719, y down
    uint32_t hold = kDefaultHold;      // frames held (inputs only)
    std::string name;                  // shot's file name (empty: by frame), or the control's
};

struct Script {
    std::vector<Line> lines;
};

// False with "line N: why" in `error` at the first line that isn't one.
bool parse_script(std::string_view text, Script& out, std::string& error);
bool load_script(const std::filesystem::path& file, Script& out, std::string& error);
// Marks and screenshot names use letters, digits, underscores, hyphens and periods.
bool valid_script_name(std::string_view name);

// A time: frames ("120") or seconds ("2.5s", 150 frames). False if it isn't one.
bool parse_time(std::string_view text, uint64_t& frames);

// Frames to hash or picture: "all", or a list of "N", "A-B" and "every:N" (N, 2N, ...), comma separated.
struct FrameSet {
    bool all = false;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;  // inclusive
    std::vector<uint64_t> every;
    bool contains(uint64_t frame) const;
    // Call after the last edit to use the sorted lookup for repeated selection.
    void normalize();
    bool contains_normalized(uint64_t frame) const;
    bool empty() const { return !all && ranges.empty() && every.empty(); }

private:
    bool matches_interval(uint64_t frame) const;
};
bool parse_frames(std::string_view text, FrameSet& out, std::string& error);

}  // namespace nx::replay
