// nn::hid and nn::nfp for Captain Toad, driven by the family's pad layer (docs/runtime-interfaces.md, 5a).
//
// The runtime core sets a PadSource once; the library's NX_HLE functions (the game's hid and nfp imports) read it
// when the game polls. Everything that maps the host's input to what the game sees is a plain function here, so
// it's tested without the game.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "qilin/host/pad.hpp"
#include "nx/hid/types.hpp"

namespace nx::hid {

// Screen points (touch, mouse) are over the picture last presented, -1 to 1 each way, y up; beyond 1 is off it
// (Display::mouse_moved's convention).
struct PadSource {
    virtual ~PadSource() = default;
    // A player's controller (0: the first). Its kPadClick bit (the mouse's) is ignored: the mouse is the touch screen.
    virtual qilin::host::PadState pad(int player) const = 0;
    // A finger on a real touch screen, if one is down: where.
    virtual bool touch(float& x, float& y) const = 0;
    // Rumble amplitudes, 0 to 1: the low band (the heavy motor) and the high band (the light one).
    virtual void rumble(int player, float lo, float hi) = 0;
    // A player's motion readings since the last call, oldest first (none: the mouse stands in).
    virtual std::vector<qilin::host::MotionReading> take_motion(int player);
    virtual void drain_motion(int player, std::vector<qilin::host::MotionReading>& out);
    // Whether a player has a controller (by default only the first does).
    virtual bool connected(int player) const;
    // The mouse over the window: where, and its left and right buttons. False when there's none.
    virtual bool mouse(float& x, float& y, bool& left, bool& right) const;
    // Whether the window has the keyboard and mouse (the mouse is left alone otherwise).
    virtual bool focused() const;
    // The first player's input in two, for a second player when there's no second controller: the keyboard alone
    // and the first controller alone. False when that can't be (no controller, or a second one is there).
    virtual bool split(qilin::host::PadState& keyboard, qilin::host::PadState& controller) const;
    // Read only one split player's input, or query split availability with a null output.
    // Sources whose reads consume input override this directly. The default adapts split().
    virtual bool split_pad(int player, qilin::host::PadState* out) const;
};

// A PadState bit beyond the host's PadButton ones: the player's motion sensor is recentred (the settings' recentre
// control). The game never sees it.
constexpr uint32_t kPadRecentre = 1u << 24;
// Null: no source; the first player is then connected with nothing pressed.
void set_pad_source(PadSource* source);

struct Config {
    // The console in handheld mode: the first player is the Handheld npad (the touch screen's mode). Otherwise a
    // Pro Controller on npad No1 (docked: the game aims with the six-axis sensor).
    bool handheld = true;
    // Face buttons by position (the pad's bottom button is the Switch's B), else by label (A is A).
    bool by_position = true;
    // A right-stick touch pointer for the first player: pointer_toggle turns it on and off, the right stick moves
    // it (at stick_pointer_speed picture widths a second at full tilt) and pointer_touch touches. The game doesn't
    // see those while it's on (nor the toggle ever).
    bool stick_pointer = true;
    uint32_t pointer_toggle = qilin::host::kPadR3;
    uint32_t pointer_touch = qilin::host::kPadRB;
    float stick_pointer_speed = 0.75f;
    // The mouse turns the first player's six-axis sensor while its right button is held (mouse_gyro_turns: turns for the
    // mouse moved across the whole picture), beside a controller's own motion and the stick pointer.
    bool mouse_gyro = true;
    float mouse_gyro_turns = 0.25f;
    // Rumble on the host's controllers.
    bool rumble = true;
    // A controller's own gyro and accelerometer are its player's six-axis sensor (off: as if it had none).
    bool motion = true;
    // A controller without motion sensors turns its player's six-axis sensor with its right stick while the game
    // reads it as one Joy-Con held sideways (two players: that style has one stick, the host's left one), at
    // stick_motion_turns turns a second at full tilt.
    bool stick_motion = true;
    float stick_motion_turns = 0.5f;
    float stick_press = 0.5f;  // of a stick's way: past it the game is told of the stick pushed that way as of a button
    // A button of the player's (a PadButton bit, 0: none) that stays pressed: pressed once it is held, once more let go.
    uint32_t kept_button = 0;
    // While this button is held (0: none) the left stick is the right one, for a player with one stick to use.
    uint32_t camera_button = 0;
    // Two players wanted with one controller: the keyboard plays the first and the controller the second.
    bool keyboard_player = true;
};
void set_config(const Config& config);
Config config();

// The stick pointer, while it's on: where (for the core to draw a cursor).
bool stick_pointer(float& x, float& y);
// Whether the stick pointer is on, docked too (where the stick aims through the six-axis sensor).
bool stick_pointer_on();

// A player's six-axis sensor recentred (-1: everyone's): a real sensor keeps its tilt (gravity says it) and faces
// ahead again; an emulated one is level and ahead.
void recentre_motion(int player = -1);
// Whether the first player's motion is this device's own (a phone, which can sit in goggles): the console's own sensor
// (VR's, for the head) then turns as the device does. A controller in the hands is level when the head is upright.
void motion_of_this_device(bool own);
// The game's assist mode: player two points at the screen (its cursor belongs there all the time) and player one plays.
bool assisted();

// How the players sit now, for the log and the menu: how many the game wants (2 in its two-player mode), and
// whether the keyboard is the first player and the controller the second (Config::keyboard_player).
struct Seating {
    int wanted = 1;
    bool keyboard_split = false;
};
Seating seating();

// Back to the state at start (tests; and the core, if the game is restarted).
void reset();

// ---- Mapping (pure) ----------------------------------------------------------------------------------------------

// The controller's buttons and sticks as one npad style held one way.
struct NpadInput {
    uint64_t buttons = 0;
    AnalogStickState left{}, right{};
};
// `press`: how far (of kStickMax) a stick counts as pressed that way, as the console says beside its angle.
NpadInput map_pad(const qilin::host::PadState& pad, uint32_t style, NpadJoyHoldType hold, bool by_position,
                  int32_t press = kStickMax / 2);
int32_t stick_axis(float v);  // -1..1 to -kStickMax..kStickMax

// A screen point to touch screen pixels (0..1279, 0..719, y down). False when it's off the picture.
bool touch_point(float x, float y, int32_t& px, int32_t& py);

// One motion reading in the Switch's units and axes (types.hpp: G and turns per second).
struct MotionSample {
    Float3 acceleration{0, 0, -1};
    Float3 angular_velocity{0, 0, 0};
};
MotionSample from_host(const qilin::host::MotionReading& reading);
// The mouse moved by (dx, dy) screen units (2 = the picture's width) over dt seconds: the controller turned that
// way, as if pointing with it (right: about -z; up: about +x).
MotionSample from_mouse(float dx, float dy, float dt, float turns_per_width);
// A sample in a sideways controller's frame (x right, y away from the player: a single Joy-Con held horizontally as
// the host reports it, SDL's mini-gamepad axes, or any other pad standing in for one) to that Joy-Con's own frame,
// which nn::hid's six-axis state is in whatever the hold (only sticks and buttons follow the hold type). A left
// Joy-Con sideways has its top to the player's left and its rail away; a right one its top to the right.
MotionSample sideways_joycon(const MotionSample& s, bool right);

// The sensor's orientation: gyro integrated, drift pulled towards the accelerometer's gravity.
// A gyroscope lying still still reports a slow turn, different on every controller and with its temperature: the aim
// crept to one side, as nothing else corrects a turn about the vertical. While the controller lies untouched (every
// axis steady for a while, the accelerometer too: a hand is never that still) what it reports is that error, taken off
// from then on, as the console's own zero drift correction does.
class GyroRest {
public:
    void reset() { *this = GyroRest{}; }
    // One reading, corrected.
    MotionSample correct(MotionSample s, float dt);
    Float3 error() const { return error_; }
private:
    void begin();
    float low_[6] = {}, high_[6] = {};
    double sum_[3] = {};
    double seconds_ = 0;
    unsigned count_ = 0;
    bool known_ = false;
    Float3 error_{0, 0, 0};
};

class MotionFusion {
public:
    // `correct`: the sample's acceleration is a real reading (the mouse's isn't), so drift is pulled towards it.
    void update(const MotionSample& sample, float dt, bool correct = true);
    void reset();
    Float3 angle() const { return angle_; }
    void direction(Float3 out[3]) const;
    Float3 gravity() const;  // gravity's direction in the sensor's frame, as its accelerometer would report it
    std::array<float, 4> quaternion() const;  // w x y z
    // The aim turned by hand (the mouse, a stick) on top of the sensor's own: `yaw` turns about the world's vertical, so that
    // it never tips over however often the aim goes round in circles, and `pitch` about the sensor's own side (`side`: its
    // x, or what is that in a sideways Joy-Con). The pitch is kept apart, as the pull towards gravity would take it back,
    // and ends short of straight up and down, where left and right change places.
    // Returns the pitch it did turn by.
    float aim(float yaw, float pitch, Float3 side = {1, 0, 0});
    // What the sensor felt or turned by (its own frame, without the aim's pitch), as the sensor aimed that way would.
    Float3 pitched(Float3 v) const;
    // Facing ahead again: the turn about the world's vertical taken out (and the angle's z), the tilt kept. `level`:
    // everything taken out (a sensor without a real accelerometer, whose tilt nothing corrects).
    void recentre(bool level);
private:
    void settle(Float3 down);
    void directions(const std::array<float, 4>& q, Float3 out[3]) const;
    Float3 felt() const;  // gravity in the sensor's frame without the aim's pitch
    float q_[4] = {1, 0, 0, 0};
    Float3 angle_{0, 0, 0};
    float pitch_ = 0;  // the aim's, in turns, about side_
    Float3 side_{1, 0, 0};
    bool settled_ = false;  // begun from a real reading
};

}  // namespace nx::hid
