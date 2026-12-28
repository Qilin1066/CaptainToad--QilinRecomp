// The hid library without the game: the pad, mouse and motion mapping, the vibration file player and graph, and
// the game's hid and nfp functions called as the game calls them, on a fake pad source.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

#include "nx/hid/hid.hpp"
#include "nx/hid/vibration.hpp"
#include "qilin/host/press_latch.hpp"
#include "runtime_stub.hpp"

using namespace nx::hid;
using qilin::host::MotionReading;
using qilin::host::PadState;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}
bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }
bool near3(Float3 v, float x, float y, float z, float eps = 1e-3f) {
    return near(v.x, x, eps) && near(v.y, y, eps) && near(v.z, z, eps);
}

struct Fake : PadSource {
    PadState pads[4]{};
    bool present[4] = {true, false, false, false};
    bool finger = false;
    float fx = 0, fy = 0;
    std::vector<MotionReading> motion;
    bool has_mouse = false, left = false, right = false, focus = true;
    float mx = 0, my = 0;
    int rumbles = 0, rumble_player = -1;
    float lo = -1, hi = -1;
    bool can_split = false;
    PadState keyboard{}, controller{};
    mutable qilin::host::PressLatch keyboard_tap, controller_tap;
    uint64_t tap_ms = 0;

    PadState pad(int player) const override { return player >= 0 && player < 4 ? pads[player] : PadState{}; }
    bool touch(float& x, float& y) const override {
        if (!finger) return false;
        x = fx, y = fy;
        return true;
    }
    void rumble(int player, float l, float h) override { ++rumbles, rumble_player = player, lo = l, hi = h; }
    std::vector<MotionReading> take_motion(int player) override {
        if (player != 0) return {};
        auto out = motion;
        motion.clear();
        return out;
    }
    bool connected(int player) const override { return player >= 0 && player < 4 && present[player]; }
    bool split(PadState& k, PadState& c) const override {
        if (!can_split) return false;
        split_pad(0, &k);
        split_pad(1, &c);
        return true;
    }
    bool split_pad(int player, PadState* out) const override {
        if (!can_split) return false;
        if (!out) return true;
        if (player == 0) {
            *out = keyboard;
            out->buttons |= keyboard_tap.read(tap_ms);
        } else if (player == 1) {
            *out = controller;
            out->buttons |= controller_tap.read(tap_ms);
        } else {
            *out = {};
        }
        return true;
    }
    bool focused() const override { return focus; }
    bool mouse(float& x, float& y, bool& l, bool& r) const override {
        if (!has_mouse) return false;
        x = mx, y = my, l = left, r = right;
        return true;
    }
};

nx::CPU cpu{};
uint64_t hle(const char* name, uint64_t x0 = 0, uint64_t x1 = 0, uint64_t x2 = 0, uint64_t x3 = 0) {
    nx::HleFn fn = nx::hle_lookup(name);
    if (!fn) {
        std::printf("FAIL not registered: %s\n", name);
        ++failures;
        return ~0ull;
    }
    cpu.x[0] = x0, cpu.x[1] = x1, cpu.x[2] = x2, cpu.x[3] = x3;
    fn(cpu);
    return cpu.x[0];
}
template <typename T>
uint64_t addr(T* p) { return reinterpret_cast<uint64_t>(p); }

constexpr const char* kGetHandheld = "_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj";
constexpr const char* kGetFullKey = "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj";
constexpr const char* kGetStyleSet = "_ZN2nn3hid15GetNpadStyleSetERKj";
constexpr const char* kTouch = "_ZN2nn3hid19GetTouchScreenStateILm1EEEvPNS0_16TouchScreenStateIXT_EEE";

void mapping_tests() {
    PadState p;
    p.buttons = qilin::host::kPadA | qilin::host::kPadY | qilin::host::kPadStart;
    NpadInput in = map_pad(p, kStyleFullKey, NpadJoyHoldType::Vertical, true);
    check(in.buttons == (kNpadB | kNpadX | kNpadPlus), "face buttons by position: bottom is B, top is X");
    in = map_pad(p, kStyleFullKey, NpadJoyHoldType::Vertical, false);
    check(in.buttons == (kNpadA | kNpadY | kNpadPlus), "face buttons by label");

    p = {};
    p.left_x = 0.4f, p.right_y = 0.6f;
    in = map_pad(p, kStyleFullKey, NpadJoyHoldType::Vertical, true);
    check(in.buttons == kNpadStickRUp, "a stick past half way is pressed that way too");
    in = map_pad(p, kStyleFullKey, NpadJoyHoldType::Vertical, true, kStickMax / 4);
    check(in.buttons == (kNpadStickLRight | kNpadStickRUp), "or past where the player's setting says");
    in = map_pad(p, kStyleFullKey, NpadJoyHoldType::Vertical, true, kStickMax * 3 / 4);
    check(in.buttons == 0, "and not before it");

    p = {};
    p.buttons = qilin::host::kPadUp | qilin::host::kPadLeft | qilin::host::kPadLB | qilin::host::kPadRT;
    p.stick_buttons = qilin::host::kPadUp;  // the stick pressed Up, the D-pad Left
    p.left_y = 0.8f;
    in = map_pad(p, kStyleJoyDual, NpadJoyHoldType::Vertical, true);
    check(in.buttons == (kNpadLeft | kNpadL | kNpadZR | kNpadStickLUp), "the stick's D-pad bits are its own, not the D-pad's");
    check(in.left.y == nx::hid::stick_axis(0.8f) && in.left.x == 0, "left stick");

    check(stick_axis(1.0f) == kStickMax && stick_axis(-1.0f) == -kStickMax && stick_axis(2.0f) == kStickMax,
          "stick range is +-32767, clamped");
    check(stick_axis(0.5f) == 16384 && stick_axis(0.0f) == 0, "stick scale");

    p = {};
    p.right_x = -1.0f;
    in = map_pad(p, kStyleFullKey, NpadJoyHoldType::Vertical, true);
    check(in.right.x == -kStickMax && (in.buttons & kNpadStickRLeft), "right stick and its direction bit");

    // One Joy-Con held sideways.
    p = {};
    p.buttons = qilin::host::kPadA | qilin::host::kPadLB;
    p.left_x = 1.0f;  // pushed right
    in = map_pad(p, kStyleJoyRight, NpadJoyHoldType::Horizontal, true);
    check(in.buttons == (kNpadA | kNpadRightSL | kNpadStickRUp), "sideways Joy-Con (R): bottom button A, LB is SL");
    check(in.right.x == 0 && in.right.y == kStickMax, "sideways Joy-Con (R): right is its stick's up");
    p.left_x = 0, p.left_y = 1.0f;  // pushed up
    in = map_pad(p, kStyleJoyRight, NpadJoyHoldType::Horizontal, true);
    check(in.right.x == -kStickMax && in.right.y == 0, "sideways Joy-Con (R): up is its stick's left");
    p.left_x = 1.0f, p.left_y = 0;
    in = map_pad(p, kStyleJoyLeft, NpadJoyHoldType::Horizontal, true);
    check(in.buttons == (kNpadLeft | kNpadLeftSL | kNpadStickLDown), "sideways Joy-Con (L): bottom button is Left");
    check(in.left.x == 0 && in.left.y == -kStickMax, "sideways Joy-Con (L): right is its stick's down");
    in = map_pad(p, kStyleJoyLeft, NpadJoyHoldType::Vertical, true);
    check((in.buttons & (kNpadA | kNpadB)) == 0 && in.right.x == 0, "upright Joy-Con (L) has only the left half");

    int32_t x, y;
    check(touch_point(-1, 1, x, y) && x == 0 && y == 0, "touch: top left is (0, 0)");
    check(touch_point(1, -1, x, y) && x == 1279 && y == 719, "touch: bottom right is (1279, 719)");
    check(touch_point(0, 0, x, y) && x == 640 && y == 360, "touch: the middle");
    check(touch_point(0.5f, 0.5f, x, y) && x == 960 && y == 180, "touch: y goes down");
    check(!touch_point(1.2f, 0, x, y) && x == 1279, "touch: off the picture, clamped");
    const auto invalid = std::numeric_limits<float>::quiet_NaN();
    check(stick_axis(invalid) == 0, "an unavailable stick axis is centered");
    check(!touch_point(invalid, 0.5f, x, y) && x == 640 && y == 180, "an unavailable coordinate cannot create a touch");
}

void motion_tests() {
    constexpr float g = 9.80665f, two_pi = 6.2831853f;
    MotionReading r;
    r.accel[1] = g;  // lying face up: the push against gravity is out of the face
    MotionSample s = from_host(r);
    check(near3(s.acceleration, 0, 0, -1), "accelerometer: face up reads -1 G on z");
    r = {};
    r.gyro[1] = two_pi;  // a turn a second about the face's axis, anticlockwise seen from above
    s = from_host(r);
    check(near3(s.angular_velocity, 0, 0, 1), "gyro: rad/s about the face's axis to turns/s about z");
    r = {};
    r.gyro[2] = two_pi;  // about the axis towards the player
    s = from_host(r);
    check(near3(s.angular_velocity, 0, -1, 0), "gyro: the player's axis is -y");
    r = {};
    r.gyro[0] = -two_pi / 2;
    r.accel[2] = g;  // standing on its bottom edge, face to the player
    s = from_host(r);
    check(near3(s.angular_velocity, -0.5f, 0, 0) && near3(s.acceleration, 0, 1, 0), "x is shared; upright reads +1 G on y");
    const auto invalid = std::numeric_limits<float>::quiet_NaN();
    const auto infinite = std::numeric_limits<float>::infinity();
    r.gyro[2] = invalid;
    s = from_host(r);
    check(near3(s.angular_velocity, 0, 0, 0) && near3(s.acceleration, 0, 1, 0), "a bad gyro reading preserves valid acceleration");
    r.gyro[2] = 0;
    r.accel[2] = infinite;
    s = from_host(r);
    check(near3(s.angular_velocity, -0.5f, 0, 0) && near3(s.acceleration, 0, 0, -1), "bad acceleration preserves valid gyro");

    // A sideways Joy-Con: tipping the far edge up (the pad's +x turn) is a turn about the Joy-Con's own y (left
    // Joy-Con: its +y points to the player's left, so -y; right: its +y points right, so +y); a turn about the
    // face's axis stays about z; at rest flat, gravity is the same.
    MotionSample pad;
    pad.angular_velocity = {1, 0, 0.5f};
    pad.acceleration = {0, 1, 0};  // standing up, the far edge on top
    s = sideways_joycon(pad, false);
    check(near3(s.angular_velocity, 0, -1, 0.5f) && near3(s.acceleration, 1, 0, 0), "sideways left Joy-Con: its own axes");
    s = sideways_joycon(pad, true);
    check(near3(s.angular_velocity, 0, 1, 0.5f) && near3(s.acceleration, -1, 0, 0), "sideways right Joy-Con: its own axes");
    check(near3(sideways_joycon(MotionSample{}, true).acceleration, 0, 0, -1), "flat: gravity unchanged");

    s = from_mouse(0.5f, 0, 0.1f, 0.25f);  // a quarter of the picture's width in 0.1 s
    check(near3(s.angular_velocity, 0, 0, -0.625f), "mouse right turns about -z (0.0625 turns in 0.1 s)");
    s = from_mouse(0, 0.5f, 0.1f, 0.25f);
    check(near(s.angular_velocity.x, 0.625f), "mouse up turns about +x");
    check(near3(from_mouse(0, 0.5f, invalid, 0.25f).angular_velocity, 0, 0, 0), "a bad mouse timestamp gives no rotation");
    check(near3(from_mouse(0, 0.5f, std::numeric_limits<float>::min(), 100.0f).angular_velocity, 0, 0, 0),
          "an unrepresentable mouse rotation gives no rotation");

    MotionFusion f;
    MotionSample yaw;
    yaw.angular_velocity = {0, 0, 0.25f};
    for (int k = 0; k < 100; ++k) f.update(yaw, 0.01f, false);
    Float3 d[3];
    f.direction(d);
    check(near3(d[0], 0, 1, 0, 1e-2f) && near3(d[2], 0, 0, 1, 1e-2f), "a quarter turn about z: x points along y");
    check(near(f.angle().z, 0.25f), "angle: turns integrated");
    check(near3(f.gravity(), 0, 0, -1, 1e-2f), "yaw leaves gravity alone");
    MotionFusion coarse;
    coarse.update(yaw, 1.0f, false);
    Float3 coarse_axes[3];
    coarse.direction(coarse_axes);
    check(near3(coarse_axes[0], d[0].x, d[0].y, d[0].z, 1e-4f) &&
          near3(coarse_axes[1], d[1].x, d[1].y, d[1].z, 1e-4f),
          "one long gyro sample and many small samples integrate the same rotation");
    MotionSample rapid;
    rapid.angular_velocity = {8, 0, 0};
    coarse.reset();
    coarse.update(rapid, 0.0625f, false);
    coarse.direction(coarse_axes);
    check(near3(coarse_axes[0], 1, 0, 0) && near3(coarse_axes[1], 0, -1, 0) &&
          near3(coarse_axes[2], 0, 0, -1), "a rapid half turn rotates all orientation axes correctly");
    const auto before = f.angle();
    MotionSample broken;
    broken.angular_velocity = {invalid, 1, 0};
    f.update(broken, 0.01f, false);
    f.update(yaw, infinite, false);
    f.direction(d);
    check(near3(f.angle(), before.x, before.y, before.z) && near3(d[0], 0, 1, 0, 1e-2f),
          "invalid motion leaves the previous orientation and angle intact");
    f.update(yaw, 0.04f, false);
    check(near(f.angle().z, 0.26f), "the next valid sensor sample continues from the last good angle");

    f.reset();
    MotionSample up;
    up.acceleration = {0, -1, 0};  // gravity towards its bottom: standing up
    for (int k = 0; k < 2000; ++k) f.update(up, 0.01f, true);
    f.direction(d);
    check(d[1].z > 0.95f, "the accelerometer pulls the orientation to standing up");
    f.reset();
    for (int k = 0; k < 2000; ++k) f.update(up, 0.01f, false);
    f.direction(d);
    check(near3(d[1], 0, 1, 0), "without correction the accelerometer is ignored");

    // Recentre: turned a fifth of a turn about the vertical and tipped up an eighth about x, then recentred.
    {
    for (const Float3 held : {Float3{0, -1, 0}, Float3{1, 0, 0}, Float3{0, 0, 1}, Float3{0.6f, 0, -0.8f}, Float3{0, 0, -1}}) {
        MotionFusion first;  // however it is held when it connects: right from its first reading
        MotionSample reading;
        reading.acceleration = held;
        first.update(reading, 0.005f);
        const Float3 down = first.gravity();
        check(std::abs(down.x - held.x) < 0.01f && std::abs(down.y - held.y) < 0.01f && std::abs(down.z - held.z) < 0.01f,
              "a controller's first reading gives how it is held");
    }
    // The aim turned by hand: round in circles without tipping over, and never past straight up.
    {
        MotionFusion hand;
        for (int k = 0; k < 36000; ++k) {
            const float t = float(k) * 0.0174533f;
            hand.aim(0.001f * std::cos(t), 0.001f * std::sin(t));
        }
        hand.direction(d);
        check(std::abs(d[0].z) < 1e-3f && std::abs(d[1].x) < 0.01f && std::abs(d[1].z) < 0.01f, "a hundred circles of the mouse: level and ahead");
        for (int k = 0; k < 100; ++k) hand.aim(0, 0.01f);
        hand.direction(d);
        check(near(d[1].z, std::sin(75 * 0.0174533f), 1e-3f) && d[1].y > 0, "up as far as it goes: not over the top");
        hand.aim(0, -75.0f / 360.0f);
        hand.direction(d);
        check(near(d[1].z, 0, 1e-3f), "and back down at once");
    }
    MotionFusion rc;
    MotionSample turn;
    turn.angular_velocity = {0, 0, 0.2f};
    for (int k = 0; k < 1000; ++k) rc.update(turn, 0.001f, false);
    MotionSample pitch;
    pitch.angular_velocity = {0.125f, 0, 0};
    for (int k = 0; k < 1000; ++k) rc.update(pitch, 0.001f, false);
    const Float3 g0 = rc.gravity();
    rc.direction(d);
    check(std::fabs(d[1].x) > 0.5f, "recentre: turned away first");
    rc.recentre(false);
    rc.direction(d);
    check(near(d[1].x, 0, 1e-3f) && d[1].y > 0.6f && near(d[1].z, std::sin(0.785398f), 2e-3f), "recentre: facing ahead, still tipped up");
    check(near3(rc.gravity(), g0.x, g0.y, g0.z), "recentre: the tilt (gravity) as it was");
    check(near(rc.angle().z, 0) && near(rc.angle().x, 0.125f), "recentre: the angle's turn about z taken out");
    MotionFusion upright;  // its top straight up: the right side says the heading
    MotionSample stand;
    stand.angular_velocity = {0.25f, 0, 0};
    for (int k = 0; k < 1000; ++k) upright.update(turn, 0.001f, false);
    for (int k = 0; k < 1000; ++k) upright.update(stand, 0.001f, false);
    upright.recentre(false);
    upright.direction(d);
    check(near(d[0].y, 0, 1e-3f) && d[0].x > 0.99f, "recentre: pointing up, the right side faces right again");
    rc.recentre(true);
    rc.direction(d);
    check(near3(d[0], 1, 0, 0) && near3(d[1], 0, 1, 0), "recentre level: everything taken out");
    }
}

std::vector<uint8_t> bnvib(const std::vector<std::array<uint8_t, 4>>& samples, int loop_start = -1, int loop_end = 0,
                           int interval = -1) {
    std::vector<uint8_t> f;
    const auto put32 = [&](uint32_t v) { for (int k = 0; k < 4; ++k) f.push_back(uint8_t(v >> (8 * k))); };
    const uint32_t meta = loop_start < 0 ? 4 : interval < 0 ? 0xc : 0x10;
    put32(meta);
    f.push_back(3), f.push_back(0), f.push_back(200), f.push_back(0);
    if (loop_start >= 0) put32(uint32_t(loop_start)), put32(uint32_t(loop_end));
    if (interval >= 0) put32(uint32_t(interval));
    put32(uint32_t(samples.size() * 4));
    for (const auto& s : samples) f.insert(f.end(), s.begin(), s.end());
    return f;
}

void vibration_file_tests() {
    const uint8_t s0[4] = {255, 0x20, 0, 0x3f};
    VibrationValue v = decode_vibration_sample(s0);
    check(near(v.amplitude_low, 1) && near(v.frequency_low, 20) && near(v.amplitude_high, 0) &&
              near(v.frequency_high, 20 * std::exp2(31.0f / 32), 1e-3f),
          "sample: amplitude /255, frequency (10 << top 3 bits) * 2^(low 5 bits / 32)");
    const uint8_t s1[4] = {51, 0x60, 102, 0xa0};
    v = decode_vibration_sample(s1);
    check(near(v.amplitude_low, 0.2f) && near(v.frequency_low, 80) && near(v.amplitude_high, 0.4f) && near(v.frequency_high, 320),
          "sample: the 80 and 320 Hz codes");

    auto file = bnvib({{10, 0, 0, 0}, {20, 0, 0, 0}, {30, 0, 0, 0}});
    VibrationFile parsed;
    check(parse_vibration_file(file, parsed) && parsed.info.sample_length == 3 && !parsed.info.is_loop &&
              parsed.info.loop_end == 3, "file: three samples, no loop");
    auto bad = file;
    bad[4] = 2;
    check(!parse_vibration_file(bad, parsed), "file: another format is refused");
    bad = file;
    bad.pop_back();
    check(!parse_vibration_file(bad, parsed), "file: short data is refused");
    check(!parse_vibration_file(bnvib({{1, 0, 0, 0}}, 0, 2), parsed), "file: a loop past the end is refused");
    bad = file;
    --bad[8];  // The data size is listed after eight bytes of header.
    check(!parse_vibration_file(bad, parsed) && parsed.samples == nullptr && parsed.info.sample_length == 0,
          "file: a partial last sample is refused and leaves no metadata behind");

    VibrationFilePlayer p;
    check(p.load(file) && !p.playing(), "player: loaded, stopped");
    VibrationValue cur = kVibrationNeutral;
    cur = p.next(cur);
    check(cur == kVibrationNeutral, "player: nothing until played");
    p.play();
    float amps[5];
    for (float& a : amps) a = (cur = p.next(cur)).amplitude_low * 255.0f;
    check(near(amps[0], 10) && near(amps[1], 20) && near(amps[2], 30) && near(amps[3], 0) && !p.playing(),
          "player: the samples in order, then neutral and stopped");
    check(cur == kVibrationNeutral, "player: neutral at the end");
    p.play();
    check(!p.load(bad) && !p.loaded() && !p.playing(), "player: a failed load clears the playing state");
    const auto empty = bnvib({});
    check(p.load(empty), "player: a file can contain no samples");
    p.play();
    check(!p.playing(), "player: an empty file never starts playback");
    const auto zero_loop = bnvib({{10, 0, 0, 0}, {20, 0, 0, 0}}, 1, 1, 1);
    check(p.load(zero_loop), "player: an empty loop keeps the playable samples");
    p.set_position(INT32_MIN);
    p.play();
    check(near(p.next(cur).amplitude_low * 255.0f, 10) && near(p.next(cur).amplitude_low * 255.0f, 20) &&
              p.next(cur) == kVibrationNeutral && !p.playing(),
          "player: a negative seek and an empty loop cannot keep the motors active");

    VibrationFilePlayer loop;
    const auto looped = bnvib({{10, 0, 0, 0}, {20, 0, 0, 0}, {30, 0, 0, 0}}, 0, 2, 2);  // the player reads it in place
    loop.load(looped);
    loop.play();
    std::vector<int> seq;
    cur = kVibrationNeutral;
    for (int k = 0; k < 9; ++k) seq.push_back(int(std::lround((cur = loop.next(cur)).amplitude_low * 255.0f)));
    check(seq == std::vector<int>{10, 20, 0, 0, 10, 20, 0, 0, 10}, "player: loop 0..2 with a pause of 2");
    loop.stop();
    check(!loop.playing() && loop.next(cur) == cur, "player: stopped keeps its value");
    loop.set_position(1);
    loop.play();
    check(int(std::lround(loop.next(cur).amplitude_low * 255.0f)) == 20, "player: from the position set");
    const auto loop_from_second = bnvib({{10, 0, 0, 0}, {20, 0, 0, 0}}, 1, 2, 2);
    check(loop.load(loop_from_second), "player: load a loop that starts after the first sample");
    loop.set_position(2);
    loop.play();
    check(loop.next(cur) == kVibrationNeutral, "player: loop interval starts with silence");
    loop.set_loop(false);
    check(loop.next(cur) == kVibrationNeutral && near(loop.next(cur).amplitude_low * 255.0f, 10),
          "player: disabling the loop during its pause resumes from the beginning of the file");

    const VibrationValue a{0.2f, 100, 0.1f, 300}, b{0.6f, 200, 0.05f, 400};
    const VibrationValue ab[2] = {a, b};
    v = mix(VibrationMixMode::AmplitudeSum, ab);
    check(near(v.amplitude_low, 0.8f) && near(v.frequency_low, 175) && near(v.amplitude_high, 0.15f) &&
              near(v.frequency_high, 1000.0f / 3, 1e-2f), "mix: sum, frequency weighted by amplitude");
    v = mix(VibrationMixMode::MaxAmplitudePerSubband, ab);
    check(v == VibrationValue{0.6f, 200, 0.1f, 300}, "mix: the stronger per band");
    v = mix(VibrationMixMode::MaxAmplitude, ab);
    check(v == b, "mix: the stronger value whole");
    check(mix(VibrationMixMode::None, ab) == kVibrationNeutral, "mix: none is neutral");
    v = modulate(a, {0.5f, 2, 0, 1});
    check(v == VibrationValue{0.1f, 200, 0, 300}, "modulation scales amplitude and frequency");
}

void npad_tests(Fake& fake) {
    Config cfg;
    cfg.handheld = true;
    set_config(cfg);
    reset();
    const uint32_t handheld = kNpadHandheld, no1 = kNpadNo1;
    check(hle(kGetStyleSet, addr(&handheld)) == kStyleHandheld, "handheld: the console's npad is the first player");
    check(hle(kGetStyleSet, addr(&no1)) == 0, "handheld: No1 is a second player, not there");

    fake.pads[0] = {};
    fake.pads[0].buttons = qilin::host::kPadB | qilin::host::kPadClick;
    fake.pads[0].left_x = 1.0f;
    NpadState st[16]{};
    check(hle(kGetHandheld, addr(st), 16, addr(&handheld)) == 1, "one sample at first");
    check(st[0].buttons == (kNpadA | kNpadStickLRight) && st[0].left.x == kStickMax, "B (right) is A; the mouse's click isn't a button");
    check(st[0].attributes == (kNpadConnected | kNpadWired | kNpadLeftConnected | kNpadLeftWired | kNpadRightConnected | kNpadRightWired),
          "handheld attributes");
    check(nx::hid_buttons() == st[0].buttons, "hid_buttons is what the game read");
    // A read within 4 ms of the last sample with the same input takes no new one (the console samples every 5 ms).
    // (Tried again where the computer was too busy to read it that quickly.)
    uint64_t quick = 0;
    for (int tries = 0; tries < 200; ++tries) {
        const auto began = std::chrono::steady_clock::now();
        reset();
        hle(kGetHandheld, addr(st), 16, addr(&handheld));
        quick = hle(kGetHandheld, addr(st), 16, addr(&handheld));
        if (std::chrono::steady_clock::now() - began < std::chrono::milliseconds(4)) break;
    }
    check(quick == 1, "a quick read of the same input: the newest stands");
    const auto later = [] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); };
    later();
    hle(kGetHandheld, addr(st), 16, addr(&handheld));
    fake.pads[0].buttons = 0;
    check(hle(kGetHandheld, addr(st), 16, addr(&handheld)) == 3, "a sample per read, kept");
    check(st[0].sampling_number == 3 && st[1].sampling_number == 2 && st[2].sampling_number == 1 && st[0].buttons == kNpadStickLRight &&
              (st[1].buttons & kNpadA), "newest first");
    check(hle(kGetHandheld, addr(st), 2, addr(&handheld)) == 2, "no more than asked for");
    for (int k = 0; k < 20; ++k) later(), hle(kGetHandheld, addr(st), 16, addr(&handheld));
    later();
    check(hle(kGetHandheld, addr(st), 16, addr(&handheld)) == 16 &&
              st[0].sampling_number == 24 && st[15].sampling_number == 9, "sixteen kept in order after wrap");
    fake.pads[0].buttons = qilin::host::kPadB;
    hle(kGetHandheld, addr(st), 16, addr(&handheld));
    cfg.by_position = false;
    set_config(cfg);
    hle(kGetHandheld, addr(st), 16, addr(&handheld));
    check((st[0].buttons & kNpadB) && (st[1].buttons & kNpadA), "each stored sample keeps the mapping used when read");
    cfg.by_position = true;
    set_config(cfg);
    check(hle(kGetFullKey, addr(st), 1, addr(&handheld)) == 1 && st[0].attributes == 0 && st[0].buttons == 0,
          "another style's states read as not connected");

    cfg.handheld = false;
    set_config(cfg);
    reset();
    check(hle(kGetStyleSet, addr(&handheld)) == 0 && hle(kGetStyleSet, addr(&no1)) == kStyleFullKey, "docked: a Pro Controller on No1");
    hle("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", kStyleJoyDual | kStyleJoyLeft | kStyleJoyRight);
    check(hle(kGetStyleSet, addr(&no1)) == kStyleJoyDual, "without Pro Controllers: Joy-Con, as a pair");
    hle("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj", addr(&no1));
    check(hle(kGetStyleSet, addr(&no1)) == kStyleJoyLeft, "single assignment: No1 keeps a pair's left Joy-Con");
    check(hle("_ZN2nn3hid20GetNpadJoyAssignmentERKj", addr(&no1)) == 1, "assignment read back");
    const uint32_t no2 = 1;
    check(hle(kGetStyleSet, addr(&no2)) == 0, "a player without a controller");
    fake.present[1] = true;
    check(hle(kGetStyleSet, addr(&no2)) == kStyleJoyDual, "a second controller");
    const char* get_left = "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj";
    hle(get_left, addr(st), 16, addr(&no1));
    const auto before_swap = st[0].sampling_number;
    hle("_ZN2nn3hid18SwapNpadAssignmentERKjS2_", addr(&no1), addr(&no2));
    check(nx::hid_buttons() == 0 && hle(get_left, addr(st), 16, addr(&no1)) == 1 &&
              st[0].sampling_number == before_swap + 1,
          "swapped slots start with fresh input history and preserve the sampling sequence");
    fake.present[1] = false;
    check(hle(kGetStyleSet, addr(&no2)) == kStyleJoyDual && hle(kGetStyleSet, addr(&no1)) == 0, "swapped: the first player is on No2");
    reset();
    const uint32_t ids[] = {kNpadNo1};
    hle("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", addr(ids), 1);
    check(hle(kGetStyleSet, addr(&no1)) == kStyleFullKey && hle(kGetStyleSet, addr(&handheld)) == 0, "supported ids");
    const uint32_t invalid_ids[] = {0xffffu};
    hle("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", addr(invalid_ids), 1);
    check(hle(kGetStyleSet, addr(&no1)) == 0, "an explicit list of unavailable IDs exposes no controller");
    hle("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", 0, 1);
    check(hle(kGetStyleSet, addr(&no1)) == kStyleFullKey, "an absent list restores all controller IDs");
    hle(kGetFullKey, addr(st), 1, addr(&no1));
    check(nx::hid_buttons() != 0, "the first player has a cached button press");
    hle("_ZN2nn3hid14DisconnectNpadERKj", addr(&no1));
    check(hle(kGetStyleSet, addr(&no1)) == 0 && nx::hid_buttons() == 0, "disconnect clears controller and cached buttons");
    hle(kGetFullKey, addr(st), 1, addr(&no1));
    check(hle(kGetStyleSet, addr(&no1)) == 0, "a button held since before doesn't connect it again");
    fake.pads[0].buttons = 0;
    hle(kGetFullKey, addr(st), 1, addr(&no1));
    fake.pads[0].buttons = qilin::host::kPadA;
    hle(kGetFullKey, addr(st), 1, addr(&no1));
    check(hle(kGetStyleSet, addr(&no1)) == kStyleFullKey, "a button connects it again");
    fake.pads[0] = {};

    NpadControllerColor l{}, r{};
    check(hle("_ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorES2_RKj", addr(&l), addr(&r), addr(&no1)) == 0 &&
              l.main == 0xff2d2d2du, "controller colours");

    uint8_t arg[kControllerSupportArgSize];
    std::memset(arg, 0xcc, sizeof arg);
    hle("_ZN2nn3hid20ControllerSupportArg10SetDefaultEv", addr(arg));
    check(arg[0] == 0 && arg[1] == 4 && arg[2] == 1 && arg[3] == 1 && arg[4] == 1 && arg[5] == 0 && arg[sizeof arg - 1] == 0,
          "ControllerSupportArg defaults");
    ControllerSupportResultInfo res{};
    constexpr const char* applet = "_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE";
    check(hle(applet, addr(&res), addr(arg)) == 0 &&
              res.player_count == 1 && res.selected_id == kNpadNo1, "controller applet: one player, No1");
    fake.present[2] = true;
    check(hle(applet, addr(&res), addr(arg)) == 0 && res.player_count == 2 && res.selected_id == kNpadNo1,
          "controller applet counts occupied slots after a gap");
    const uint32_t no3 = 2;
    arg[5] = 1;  // single mode: the counts are ignored, one controller stays
    check(hle(applet, addr(&res), addr(arg)) == 0 && res.player_count == 1 && res.selected_id == kNpadNo1 &&
              hle(kGetStyleSet, addr(&no1)) == kStyleFullKey && hle(kGetStyleSet, addr(&no3)) == 0,
          "controller applet in single mode keeps player one's controller and disconnects the others");
    arg[5] = 0;
    fake.pads[2].buttons = qilin::host::kPadA;
    hle(kGetFullKey, addr(st), 1, addr(&no3));
    fake.pads[2] = {};
    check(hle(kGetStyleSet, addr(&no3)) == kStyleFullKey, "a controller the single mode disconnected comes back when pressed");
    hle("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", addr(&no3), 1);
    check(hle(applet, addr(&res), addr(arg)) == 0 && res.player_count == 1 && res.selected_id == no3,
          "controller applet selects a supported controller when the first port is unavailable");
    fake.present[2] = false;

    DebugPadState dbg{};
    hle("_ZN2nn3hid16GetDebugPadStateEPNS0_13DebugPadStateE", addr(&dbg));
    check(dbg.attributes == 0 && dbg.sampling_number == 1, "no debug pad");
}

void touch_tests(Fake& fake) {
    Config cfg;
    set_config(cfg);
    reset();
    TouchScreenState<1> t{};
    fake.has_mouse = true;
    fake.mx = 0, fake.my = 0, fake.left = true;
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].x == 640 && t.touches[0].y == 360 && t.touches[0].attributes == kTouchStart,
          "mouse press: a touch at the middle, starting");
    fake.mx = 2.0f;  // dragged off the picture
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].x == 1279 && t.touches[0].attributes == 0 && t.sampling_number == 2, "dragged off: held at the edge");
    fake.left = false;
    hle(kTouch, addr(&t));
    check(t.count == 0, "released");
    fake.left = true;
    hle(kTouch, addr(&t));
    check(t.count == 0, "a press off the picture isn't a touch");
    fake.left = false;
    fake.finger = true, fake.fx = -1, fake.fy = 1;
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].x == 0 && t.touches[0].y == 0, "a real finger");
    fake.mx = -0.5f;
    fake.left = true;
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].attributes == 0, "the active finger keeps its touch while mouse input changes");
    fake.finger = false;
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].x == 320 && t.touches[0].attributes == kTouchStart && t.touches[0].delta_time == 0,
          "switching from a finger to the mouse starts a new gesture");
    fake.mx = std::numeric_limits<float>::quiet_NaN();
    hle(kTouch, addr(&t));
    check(t.count == 0, "invalid coordinates end a mouse touch instead of jumping to the middle");
    fake.has_mouse = false;
    fake.focus = false;
    fake.finger = true;
    hle(kTouch, addr(&t));
    check(t.count == 0, "finger input is suppressed while the game window lacks focus");
    fake.finger = false;
    fake.focus = true;

    fake.has_mouse = fake.left = true;
    fake.mx = 0.0f;
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].attributes == kTouchStart, "a mouse contact is active before replacing the source");
    const int64_t previous_sample = t.sampling_number;
    Fake replacement;
    replacement.has_mouse = replacement.left = true;
    replacement.mx = 2.0f;
    set_pad_source(&replacement);
    hle(kTouch, addr(&t));
    check(t.count == 0 && t.sampling_number == previous_sample + 1,
          "a replacement mouse pressed outside the picture cannot extend the previous source's drag");
    replacement.mx = -0.5f;
    hle(kTouch, addr(&t));
    check(t.count == 1 && t.touches[0].x == 320 && t.touches[0].attributes == kTouchStart && t.touches[0].delta_time == 0 &&
              t.sampling_number == previous_sample + 2, "the replacement mouse starts its own contact without resetting sampling");
    set_pad_source(&fake);
    fake.has_mouse = fake.left = false;

    // The stick pointer: R3 turns it on, the right stick moves it, RB touches.
    const uint32_t handheld = kNpadHandheld;
    NpadState st{};
    float px = 0, py = 0;
    fake.pads[0].buttons = qilin::host::kPadR3;
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    check(stick_pointer(px, py) && (st.buttons & kNpadStickR) == 0, "R3 turns the pointer on (and isn't the game's)");
    fake.pads[0].buttons = 0;
    fake.pads[0].right_x = 1.0f;
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    stick_pointer(px, py);
    check(px > 0.03f && py == 0 && st.right.x == 0, "the right stick moves it (and isn't the game's)");
    const float existing_x = px;
    fake.pads[0].right_x = std::numeric_limits<float>::quiet_NaN();
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    stick_pointer(px, py);
    check(px == existing_x && py == 0, "a missing right-stick axis leaves the pointer where it was");
    fake.pads[0].right_x = 0;
    fake.pads[0].buttons = qilin::host::kPadRB;
    hle(kTouch, addr(&t));
    int32_t ex, ey;
    touch_point(px, py, ex, ey);
    check(t.count == 1 && std::abs(t.touches[0].x - ex) <= 2 && t.touches[0].y == 360, "RB touches where it points");
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    check((st.buttons & kNpadR) == 0, "RB isn't the game's meanwhile");
    fake.focus = false;
    hle(kTouch, addr(&t));
    check(t.count == 0, "the stick cannot keep touching across a focus loss");
    fake.focus = true;
    fake.pads[0].buttons = qilin::host::kPadR3;
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    fake.pads[0].buttons = qilin::host::kPadRB;
    hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    check(!stick_pointer(px, py) && (st.buttons & kNpadR), "R3 again: off, RB is R");
    fake.pads[0] = {};

    // A button that stays pressed, and one that makes the left stick the right one: for hands that can't hold or have one stick.
    Config own;
    own.stick_pointer = false;
    own.kept_button = own.camera_button = qilin::host::kPadLB;
    set_config(own);
    const auto read = [&](uint32_t buttons, float x) {
        fake.pads[0].buttons = buttons, fake.pads[0].left_x = x;
        hle(kGetHandheld, addr(&st), 1, addr(&handheld));
    };
    read(0, 1.0f);
    check(st.left.x > 0 && st.right.x == 0, "one stick: it moves");
    read(qilin::host::kPadLB, 1.0f);
    check(st.left.x == 0 && st.right.x > 0 && !(st.buttons & kNpadL), "its button held: it turns the camera, and the button isn't the game's");
    own.camera_button = 0;
    own.kept_button = qilin::host::kPadX;
    set_config(own);
    read(0, 0);
    check(!(st.buttons & kNpadY), "nothing pressed yet");
    read(qilin::host::kPadX, 0), read(0, 0), read(0, 0);
    check((st.buttons & kNpadY) != 0, "pressed once: it stays pressed");
    fake.focus = false;
    read(0, 0);
    check(!(st.buttons & kNpadY), "not while the window is in the background");
    fake.focus = true;
    read(0, 0);
    check((st.buttons & kNpadY) != 0, "back again: still pressed");
    read(qilin::host::kPadX, 0);
    check((st.buttons & kNpadY) != 0, "pressed again: held by the finger");
    read(0, 0);
    check(!(st.buttons & kNpadY), "and let go with it");
    read(qilin::host::kPadX, 0), read(0, 0);
    fake.present[0] = false;
    read(0, 0);
    fake.present[0] = true;
    read(0, 0);
    check(!(st.buttons & kNpadY), "a controller that went and came back has nothing pressed");
    fake.pads[0] = {};
    set_config(Config{});
}

void focus_edge_tests(Fake& fake) {
    Config cfg;
    cfg.kept_button = qilin::host::kPadX;
    set_config(cfg);
    reset();
    const uint32_t handheld = kNpadHandheld;
    NpadState state{};
    const auto read = [&] { hle(kGetHandheld, addr(&state), 1, addr(&handheld)); };

    fake.pads[0].buttons = qilin::host::kPadR3 | qilin::host::kPadX;
    read();
    check(stick_pointer_on() && (state.buttons & kNpadY), "a press enables the pointer and the kept button");
    fake.focus = false;
    read();
    check(!(state.buttons & kNpadY), "the kept button is suppressed in the background");
    fake.focus = true;
    read();
    check(stick_pointer_on(), "holding the pointer toggle through focus loss does not toggle it again");
    fake.pads[0].buttons = 0;
    read();
    check((state.buttons & kNpadY) != 0, "holding the kept button through focus loss leaves its latch set");

    fake.pads[0].buttons = qilin::host::kPadR3 | qilin::host::kPadX;
    read();
    fake.pads[0].buttons = 0;
    read();
    check(!stick_pointer_on() && !(state.buttons & kNpadY), "releasing and pressing again still toggles both features");

    cfg.handheld = false;
    set_config(cfg);
    const uint32_t second = 1;
    const auto read_second = [&] { hle(kGetFullKey, addr(&state), 1, addr(&second)); };
    fake.present[1] = true;
    fake.pads[1].buttons = qilin::host::kPadX;
    read_second();
    check((state.buttons & kNpadY) != 0, "the second player presses the kept button before disconnecting");
    fake.focus = false;
    fake.present[1] = false;
    read_second();
    check(state.attributes == 0, "the disconnected second player is unavailable while unfocused");
    fake.focus = true;
    fake.present[1] = true;
    read_second();
    fake.pads[1].buttons = 0;
    read_second();
    check((state.buttons & kNpadY) != 0, "the replacement controller's first press sets its kept button");
    fake.present[1] = false;
    set_config(Config{});
    reset();
}

void sixaxis_tests(Fake& fake) {
    Config cfg;
    set_config(cfg);
    reset();
    const uint32_t handheld = kNpadHandheld;
    uint32_t handles[4]{};
    constexpr const char* get_handles =
        "_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE";
    check(hle(get_handles, addr(handles), 4, addr(&handheld), 0) == 0, "an unspecified style has no sensor handles");
    check(hle(get_handles, addr(handles), 4, addr(&handheld), kStyleHandheld) == 2, "handheld: two sensors");
    check(unpack(handles[0]).style_index == kIndexHandheld && unpack(handles[0]).device == 0 && unpack(handles[1]).device == 1,
          "handles: style and side");
    constexpr const char* get = "_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE";
    MotionReading a, b;
    a.ns = 1'000'000'000, b.ns = 1'005'000'000;
    a.accel[1] = b.accel[1] = 9.80665f;
    b.gyro[1] = 6.2831853f;
    fake.motion = {a, b};
    SixAxisSensorState s[32]{};
    check(hle(get, addr(s), 32, addr(&handles[0])) == 2, "two readings, two samples");
    check(s[0].sampling_number == 2 && s[1].sampling_number == 1, "newest first");
    check(near3(s[0].angular_velocity, 0, 0, 1) && near3(s[0].acceleration, 0, 0, -1) && s[0].delta_time_ns == 5'000'000,
          "in the Switch's units, with the readings' interval");
    check(near(s[0].angle.z, 0.005f) && s[0].attributes == 1, "angle integrated; connected");
    check(hle(get, addr(s), 32, addr(&handles[1])) == 2, "the other Joy-Con's handle reads the same controller");
    check(hle("_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE", addr(&handles[0])) == 0, "turning isn't at rest");

    MotionReading lying = a;
    lying.ns = b.ns + 1'000'000;
    fake.motion = {lying};
    check(hle("_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE", addr(&handles[0])) == 1,
          "lying still again: at rest, without the states being read first");
    fake.motion.clear();

    for (uint64_t k = 1; k <= 40; ++k) {
        a.ns = b.ns + k * 5'000'000;
        fake.motion.push_back(a);
    }
    check(hle(get, addr(s), 32, addr(&handles[0])) == 32 && s[0].sampling_number == 43 && s[31].sampling_number == 12,
          "a sensor burst keeps the 32 newest samples across wraparound");
    MotionReading fresh = a;
    fresh.ns += 5'000'000;
    MotionReading invalid = fresh;
    invalid.gyro[0] = std::numeric_limits<float>::quiet_NaN();
    fake.motion = {b, a, invalid, fresh};
    check(hle(get, addr(s), 32, addr(&handles[0])) == 32 && s[0].sampling_number == 44 &&
              s[0].delta_time_ns == 5'000'000 && near3(s[0].angular_velocity, 0, 0, 0),
          "stale, repeated and nonfinite sensor samples leave the good packet and its clock intact");

    Fake replaced;
    replaced.pads[0].motion = true;
    a.ns += 1'000'000'000;
    replaced.motion = {a};
    set_pad_source(&replaced);
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && s[0].delta_time_ns == 5'000'000,
          "a new controller begins a new sensor clock");
    a.ns = 0;
    b.ns = 10'000'000;
    set_pad_source(&fake);
    fake.motion = {a, b};
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && s[0].delta_time_ns == 10'000'000,
          "a sensor timestamp of zero is used to measure the next sample");

    MotionReading previous = b;
    previous.device = 11;
    previous.ns = 3'000'000'000;
    fake.motion = {previous};
    check(hle(get, addr(s), 32, addr(&handles[0])) == 1 && s[0].angle.z > 0,
          "the assigned sensor starts its own history and updates orientation");
    const int64_t previous_number = s[0].sampling_number;
    MotionReading replacement = a;
    replacement.device = 22;
    replacement.ns = 2'000'000'000;
    fake.motion = {replacement};
    check(hle(get, addr(s), 32, addr(&handles[0])) == 1 && s[0].sampling_number == previous_number + 1 &&
              s[0].delta_time_ns == 5'000'000 && near3(s[0].angle, 0, 0, 0),
          "a replacement sensor uses its own clock and orientation in the same player slot");

    // An available sensor stays in control even while its readings are delayed.
    reset();
    fake.pads[0].motion = true;
    fake.has_mouse = true, fake.right = false, fake.mx = 0, fake.my = 0;
    hle(get, addr(s), 1, addr(&handles[0]));
    std::this_thread::sleep_for(std::chrono::milliseconds(55));
    fake.mx = 0.7f;
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && near3(s[0].angular_velocity, 0, 0, 0),
          "a sensor that starts without packets eventually produces a neutral state");
    std::this_thread::sleep_for(std::chrono::milliseconds(55));
    fake.mx = -0.7f;
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && near3(s[0].angular_velocity, 0, 0, 0),
          "a delayed hardware sensor does not hand orientation to the mouse");
    // Its right button held, the mouse aims beside a controller that has sensors of its own (one lying on the desk).
    fake.right = true, fake.mx = 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(55));
    hle(get, addr(s), 1, addr(&handles[0]));
    fake.mx = -0.2f, fake.my = 0.1f;
    MotionReading desk;
    desk.accel[1] = 9.80665f;
    desk.ns = 5'000'000'000;
    fake.motion = {desk};
    desk.ns += 5'000'000;
    fake.motion.push_back(desk);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(hle(get, addr(s), 2, addr(&handles[0])) == 2 && s[0].angular_velocity.z > 0 && s[1].angular_velocity.z > 0 &&
              s[0].angular_velocity.x > 0 && near(s[0].angle.z, 0.025f, 1e-3f) && near(s[0].angle.x, 0.0125f, 1e-3f),
          "the mouse turns the aim of a controller with sensors, by as much as without");
    fake.right = false;
    const float pointed = s[0].direction[1].z;
    for (int k = 0; k < 1000; ++k) desk.ns += 5'000'000, fake.motion.push_back(desk);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    hle(get, addr(s), 1, addr(&handles[0]));
    check(near(s[0].direction[1].z, pointed, 1e-3f) && near(s[0].angular_velocity.z, 0), "and it stays there when let go");
    // Aimed far up by the mouse and turned by the player's hands: what the game is told of the turn and of gravity is what
    // the orientation it is told does.
    const auto feed = [&](int count, float gx, float gy, float gz) {
        for (int k = 0; k < count; ++k) {
            desk.ns += 5'000'000;
            desk.gyro[0] = gx, desk.gyro[1] = gy, desk.gyro[2] = gz;
            fake.motion.push_back(desk);
        }
    };
    const auto turn_apart = [&] {  // the largest difference of a sample's turn from that between the orientations, turns/s
        float most = 0;
        const auto dot = [](const Float3& u, const Float3& w) { return u.x * w.x + u.y * w.y + u.z * w.z; };
        for (int k = 0; k < 8; ++k) {
            const Float3 *now = s[k].direction, *was = s[k + 1].direction;
            const auto by = [&](int axis, int other) {  // how far one axis went towards another
                const Float3 half{(now[other].x + was[other].x) / 2, (now[other].y + was[other].y) / 2, (now[other].z + was[other].z) / 2};
                const Float3 moved{now[axis].x - was[axis].x, now[axis].y - was[axis].y, now[axis].z - was[axis].z};
                return dot(moved, half) / (6.2831853f * 0.005f);
            };
            const Float3 told = s[k].angular_velocity;
            most = std::max({most, std::abs(told.x - by(1, 2)), std::abs(told.y - by(2, 0)), std::abs(told.z - by(0, 1))});
        }
        return most;
    };
    const auto gravity_apart = [&] {
        const Float3 pull = s[0].acceleration;
        const Float3* axes = s[0].direction;
        return std::max({std::abs(pull.x + axes[0].z), std::abs(pull.y + axes[1].z), std::abs(pull.z + axes[2].z)});
    };
    fake.right = true, fake.my = 0;
    feed(10, 0, 0, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    hle(get, addr(s), 1, addr(&handles[0]));
    fake.my = 1.2f;
    feed(10, 0, 0, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(hle(get, addr(s), 9, addr(&handles[0])) == 9 && s[0].direction[1].z > 0.5f && turn_apart() < 0.02f && gravity_apart() < 0.01f,
          "aimed up: the turn and gravity told are the orientation's");
    fake.right = false;
    feed(20, 0, 1.5f, 0);  // (the hands turn it to the left)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(hle(get, addr(s), 9, addr(&handles[0])) == 9 && std::abs(s[0].angular_velocity.z) > 0.05f && turn_apart() < 0.02f &&
              gravity_apart() < 0.01f, "and so they are when the hands turn it as well");
    // At the end of the way up nothing turns any more, however much further the mouse goes.
    fake.right = true;
    for (const float to : {0.0f, 2.0f, 0.0f, 2.0f, 4.0f}) {
        if (to == 0.0f) {
            fake.right = false, feed(10, 0, 0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            hle(get, addr(s), 1, addr(&handles[0]));
            fake.right = true;
        }
        fake.my = to;
        feed(10, 0, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        hle(get, addr(s), 9, addr(&handles[0]));
    }
    check(turn_apart() < 0.02f && std::abs(s[0].angular_velocity.x) < 0.01f, "as far up as it goes: no turn is told");
    fake.right = false;

    // Mouse fallback: right button held, dragged left.
    reset();
    fake.pads[0].motion = false;
    fake.has_mouse = true, fake.right = true, fake.mx = 0, fake.my = 0;
    hle(get, addr(s), 1, addr(&handles[0]));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    fake.mx = -0.2f;
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && s[0].angular_velocity.z > 0 && s[0].angular_velocity.x == 0,
          "mouse dragged left turns about +z");
    check(near(s[0].angle.z, 0.2f * 0.5f * 0.25f, 2e-3f), "by a quarter turn per picture width");
    check(near3(s[0].acceleration, 0, 0, -1), "acceleration from the orientation: level");
    fake.focus = false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    hle(get, addr(s), 1, addr(&handles[0]));
    fake.focus = true;
    fake.mx = 0.7f;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && near3(s[0].angular_velocity, 0, 0, 0),
          "mouse gyro gains focus at its new position without turning");
    fake.has_mouse = false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(hle(get, addr(s), 1, addr(&handles[0])) == 1 && near3(s[0].angular_velocity, 0, 0, 0), "released: still");

    uint32_t mode = 2;
    hle("_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE", addr(&handles[0]), addr(&mode));
    check(hle("_ZN2nn3hid25GetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleE", addr(&handles[0])) == 2, "zero drift mode kept");
    static_assert(sizeof(SevenSixAxisSensorState) == 0x40 && offsetof(SevenSixAxisSensorState, sampling_number) == 8 &&
                  offsetof(SevenSixAxisSensorState, acceleration) == 0x18 && offsetof(SevenSixAxisSensorState, quaternion) == 0x30);
    recentre_motion();
    SevenSixAxisSensorState seven{};
    check(hle("_ZN2nn3hid27GetSevenSixAxisSensorStatesEPNS0_23SevenSixAxisSensorStateEi", addr(&seven), 1) == 1 &&
              near(seven.quaternion[0], 0.7071f) && near(seven.quaternion[3], 0.7071f) &&
              near3(seven.acceleration, 0, -1, 0), "the console's sensor: held upright with a level controller");
    const int64_t sampled = seven.sampling_number;
    motion_of_this_device(true);
    check(hle("_ZN2nn3hid27GetSevenSixAxisSensorStatesEPNS0_23SevenSixAxisSensorStateEi", addr(&seven), 1) == 1 &&
              seven.sampling_number > sampled && near(seven.quaternion[0], 0) && near(seven.quaternion[3], 1),
          "the console's own sensor: as it lies");
    for (const char* from : {"_ZN2nn3hid23StartSevenSixAxisSensorEv", "_ZN2nn3hid32ResetSevenSixAxisSensorTimestampEv"}) {
        stub::tick() += 19'200'000ull * 86'400;  // (a day into the game)
        hle(from);
        stub::tick() += 19'200 * 5;
        hle("_ZN2nn3hid27GetSevenSixAxisSensorStatesEPNS0_23SevenSixAxisSensorStateEi", addr(&seven), 1);
        check(seven.timestamp == 5'000'000, "the console's own sensor: its time counts from its start, on the game's clock");
    }
    motion_of_this_device(false);
}

void vibration_tests(Fake& fake) {
    Config cfg;
    set_config(cfg);
    reset();
    const uint32_t handheld = kNpadHandheld;
    uint32_t h[2]{};
    constexpr const char* get_handles =
        "_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE";
    check(hle(get_handles, addr(h), 2, addr(&handheld), kStyleJoyLeft | kStyleJoyRight) == 0,
          "a style mask cannot produce a handle for a different device");
    check(hle(get_handles, addr(h), 2, addr(&handheld), kStyleHandheld) == 2, "two motors");
    const VibrationValue v{0.5f, 160, 0.25f, 320};
    fake.rumbles = 0;
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&v));
    check(fake.rumbles == 1 && fake.rumble_player == 0 && near(fake.lo, 0.5f) && near(fake.hi, 0.25f), "a value reaches the host's motors");
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&v));
    check(fake.rumbles == 1, "the same again isn't sent again");
    hle("_ZN2nn3hid14DisconnectNpadERKj", addr(&handheld));
    check(fake.rumbles == 2 && near(fake.lo, 0) && near(fake.hi, 0), "disconnect stops the assigned motors immediately");
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&v));
    check(fake.rumbles == 2, "a disconnected controller ignores previous rumble handles until it reconnects");
    NpadState reconnected{};
    fake.pads[0].buttons = qilin::host::kPadA;
    hle(kGetHandheld, addr(&reconnected), 1, addr(&handheld));
    fake.pads[0].buttons = 0;
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&v));
    const VibrationValue invalid{std::numeric_limits<float>::quiet_NaN(), 160, 2.0f, 320};
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[0]), addr(&invalid));
    check(near(fake.lo, 0.5f) && near(fake.hi, 1.0f), "invalid amplitude preserves the other motor and clamps the valid band");
    {
        reset();
        cfg.handheld = false;
        set_config(cfg);
        const uint32_t no1 = kNpadNo1;
        uint32_t former{}, current{};
        constexpr const char* send = "_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE";
        constexpr const char* set_styles = "_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE";
        check(hle(get_handles, addr(&former), 1, addr(&no1), kStyleFullKey) == 1, "the original controller's vibration handle");
        hle(send, addr(&former), addr(&v));
        check(near(fake.lo, 0.5f), "the old controller style has an active vibration");
        hle(set_styles, kStyleFullKey | kStyleJoyDual);
        check(near(fake.lo, 0.5f), "changing the allowed styles without a reassignment keeps the current vibration");
        hle(set_styles, kStyleJoyDual);
        check(hle(kGetStyleSet, addr(&no1)) == kStyleJoyDual && near(fake.lo, 0) && near(fake.hi, 0),
              "changing the style on an occupied slot stops its old vibration immediately");
        check(hle(get_handles, addr(&current), 1, addr(&no1), kStyleJoyDual) == 1, "a vibration handle for the new style");
        const VibrationValue softer{0.2f, 160, 0.1f, 320};
        hle(send, addr(&current), addr(&softer));
        const int sent = fake.rumbles;
        hle(send, addr(&former), addr(&v));
        check(fake.rumbles == sent && near(fake.lo, 0.2f) && near(fake.hi, 0.1f),
              "a stale style handle cannot replace the new controller's vibration");
        cfg.handheld = true;
        set_config(cfg);
        reset();
    }
    {
        // Player two's controller goes while it rumbles, and comes back: still.
        reset();
        cfg.handheld = false;
        set_config(cfg);
        fake.present[1] = true;
        const uint32_t second = 1;
        uint32_t motor[2]{};
        NpadState seen{};
        check(hle(get_handles, addr(motor), 2, addr(&second), kStyleFullKey) == 2, "player two's motors");
        hle(kGetFullKey, addr(&seen), 1, addr(&second));
        hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&motor[0]), addr(&v));
        check(fake.rumble_player == 1 && near(fake.lo, 0.5f), "player two's controller rumbles");
        fake.present[1] = false;
        hle(kGetFullKey, addr(&seen), 1, addr(&second));
        check(fake.rumble_player == 1 && near(fake.lo, 0) && near(fake.hi, 0), "its battery empty while it rumbles: it doesn't rumble on once it is back");
        cfg.handheld = true;
        set_config(cfg);
        reset();
    }
    cfg.rumble = false;
    set_config(cfg);
    check(near(fake.lo, 0) && near(fake.hi, 0), "turning rumble off stops host motors immediately");
    const int stopped = fake.rumbles;
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[0]), addr(&invalid));
    check(fake.rumbles == stopped, "disabled rumble discards incoming values");
    cfg.rumble = true;
    set_config(cfg);
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&v));
    check(near(fake.lo, 0.5f) && near(fake.hi, 0.25f), "enabling rumble starts from the current vibration value");
    Fake replacement;
    set_pad_source(&replacement);
    check(near(fake.lo, 0) && near(fake.hi, 0) && replacement.rumbles == 0,
          "replacing the source stops the former device without programming its replacement");
    set_pad_source(&fake);
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&v));

    // writer -> (gain 0.5) -> target, and a player -> target, mixed per band.
    alignas(16) uint8_t writer[0x40], target[0x48], player[0x80], c1[0x38], c2[0x40];  // (c2: a connection, later a mixer)
    hle("_ZN2nn3hid15VibrationWriterC1Ev", addr(writer));
    hle("_ZN2nn3hid15VibrationTargetC1Ev", addr(target));
    hle("_ZN2nn3hid15VibrationPlayerC1Ev", addr(player));
    hle("_ZN2nn3hid23VibrationNodeConnectionC1EPNS0_13VibrationNodeES3_", addr(c1), addr(writer), addr(target));
    hle("_ZN2nn3hid23VibrationNodeConnectionC1Ev", addr(c2));
    hle("_ZN2nn3hid23VibrationNodeConnection7ConnectEPNS0_13VibrationNodeES3_", addr(c2), addr(player), addr(target));
    check(hle("_ZNK2nn3hid23VibrationNodeConnection14GetDestinationEv", addr(c1)) == addr(target), "connection's destination");
    const VibrationModulation half{0.5f, 1, 0.5f, 1};
    hle("_ZN2nn3hid13VibrationNode15SetModulationToEPKS1_RKNS0_19VibrationModulationE", addr(writer), addr(target), addr(&half));
    hle("_ZNK2nn3hid23VibrationNodeConnection13GetModulationEv", addr(c1));
    check(cpu.v[0].f32[0] == 0.5f && cpu.v[1].f32[0] == 1.0f, "modulation read back in s0..s3");
    hle("_ZN2nn3hid15VibrationTarget24SetVibrationDeviceHandleERKNS0_21VibrationDeviceHandleE", addr(target), addr(&h[0]));
    check(hle("_ZNK2nn3hid15VibrationTarget26IsVibrationDeviceHandleSetEv", addr(target)) == 1, "target has a device");
    const VibrationValue w{0.8f, 100, 0.2f, 300};
    hle("_ZN2nn3hid15VibrationWriter5WriteERKNS0_14VibrationValueE", addr(writer), addr(&w));
    auto file = bnvib({{51, 0x60, 255, 0xa0}, {0, 0x60, 0, 0xa0}});
    check(hle("_ZN2nn3hid15VibrationPlayer4LoadEPKvm", addr(player), addr(file.data()), file.size()) == 0, "player loads a file");
    hle("_ZN2nn3hid15VibrationPlayer4PlayEv", addr(player));
    check(hle("_ZNK2nn3hid15VibrationPlayer9IsPlayingEv", addr(player)) == 1 && player[0x3a] == 1, "playing (and where the SDK keeps it)");
    VibrationFileInfo info{};
    cpu.x[8] = addr(&info);
    hle("_ZNK2nn3hid15VibrationPlayer11GetFileInfoEv", addr(player));
    check(info.sample_length == 2 && info.sampling_rate == 200, "file info through x8");

    // Both sides were 0.5/0.25 from the value sent before: clear the right one so only the target counts.
    const VibrationValue zero = kVibrationNeutral;
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&h[1]), addr(&zero));
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    VibrationValue cur;
    std::memcpy(&cur, target + 0x18, sizeof cur);
    check(near(cur.amplitude_low, 0.4f) && near(cur.frequency_low, 100) && near(cur.amplitude_high, 1.0f) && near(cur.frequency_high, 320),
          "update: writer at half gain and the player's first sample, the stronger per band");
    check(near(fake.lo, 0.4f) && near(fake.hi, 1.0f), "the target's value reaches the motors");
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    check(near(fake.lo, 0.4f) && near(fake.hi, 0.1f), "next update: the player's second sample");
    hle("_ZN2nn3hid14VibrationMixerC1Ev", addr(c2));  // (memory reused: the old connection is gone)
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    check(near(fake.hi, 0.1f), "a node made over a connection's memory doesn't break the graph");
    check(hle("_ZNK2nn3hid15VibrationPlayer9IsPlayingEv", addr(player)) == 0 && player[0x3a] == 0,
          "natural playback end clears both playing flags");
    hle("_ZN2nn3hid15VibrationPlayer4PlayEv", addr(player));
    check(hle("_ZN2nn3hid15VibrationPlayer4LoadEPKvm", addr(player), 0, file.size()) != 0 && player[0x3a] == 0,
          "missing replacement vibration data stops old playback");
    hle("_ZN2nn3hid23VibrationNodeConnection10DisconnectEv", addr(c1));
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    check(near(fake.lo, 0) && near(fake.hi, 0), "disconnected: nothing reaches the target");
    hle("_ZN2nn3hid15VibrationTarget26UnsetVibrationDeviceHandleEv", addr(target));
    check(hle("_ZNK2nn3hid15VibrationTarget26IsVibrationDeviceHandleSetEv", addr(target)) == 0, "target without a device");
    check(*reinterpret_cast<uint64_t*>(writer) != 0, "objects get a virtual table");

    alignas(16) uint8_t mixer_a[0x40]{}, mixer_b[0x40]{}, input[0x38]{}, forward[0x38]{}, feedback[0x38]{};
    hle("_ZN2nn3hid14VibrationMixerC1Ev", addr(mixer_a));
    hle("_ZN2nn3hid14VibrationMixerC1Ev", addr(mixer_b));
    hle("_ZN2nn3hid23VibrationNodeConnectionC1EPNS0_13VibrationNodeES3_", addr(input), addr(writer), addr(mixer_a));
    hle("_ZN2nn3hid23VibrationNodeConnectionC1EPNS0_13VibrationNodeES3_", addr(forward), addr(mixer_a), addr(mixer_b));
    hle("_ZN2nn3hid23VibrationNodeConnectionC1EPNS0_13VibrationNodeES3_", addr(feedback), addr(mixer_b), addr(mixer_a));
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    std::memcpy(&cur, mixer_b + 0x18, sizeof cur);
    check(near(cur.amplitude_low, 0), "feedback sees the value from the previous update");
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    std::memcpy(&cur, mixer_b + 0x18, sizeof cur);
    check(near(cur.amplitude_low, 0.8f), "cached graph order preserves feedback on the next update");
    hle("_ZN2nn3hid23VibrationNodeConnection10DisconnectEv", addr(forward));
    hle("_ZN2nn3hid13VibrationNode6UpdateEv");
    std::memcpy(&cur, mixer_b + 0x18, sizeof cur);
    check(near(cur.amplitude_low, 0), "disconnecting a feedback edge refreshes the schedule");
}

void nfp_tests(Fake& fake) {
    Config cfg;
    set_config(cfg);
    reset();
    uint32_t dev[2]{};
    int count = 0;
    const uint32_t handheld_dev[2] = {kNpadHandheld, 0};
    check(hle("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", addr(dev), addr(&count), 4) == kResultNfpNfcDisabled &&
              hle("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", addr(handheld_dev)) == kResultNfpNfcDisabled &&
              hle("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", addr(handheld_dev), 0, 3) ==
                  kResultNfpNfcDisabled,
          "nfp: calls before Initialize answer NfcDisabled");
    check(hle("_ZN2nn3nfp10InitializeEv") == 0, "nfp: initialised");
    check(hle("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", addr(dev), addr(&count), 4) == 0 && count == 1 &&
              dev[0] == kNpadHandheld, "nfp: one reader, the first player's");
    alignas(8) uint8_t event[0x30]{};
    stub::calls().clear();
    check(hle("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", addr(event), addr(dev)) == 0 &&
              stub::calls().size() == 1 && stub::calls()[0].name == "_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb" &&
              stub::calls()[0].x0 == addr(event), "nfp: the activate event is made by nn::os (and never signalled)");
    const uint32_t other[2] = {5, 0};
    check(hle("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", addr(event), addr(other)) ==
              kResultNfpDeviceNotFound, "nfp: no other reader");
    check(hle("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", addr(dev)) == 0 &&
              hle("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", addr(dev)) == uint32_t(NfpDeviceState::SearchingForTag),
          "nfp: searching");
    check(hle("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", addr(dev)) == kResultNfpWrongDeviceState &&
              hle("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", addr(dev)) == uint32_t(NfpDeviceState::SearchingForTag),
          "nfp: a second search while searching is refused");
    alignas(8) uint8_t tag[0x58]{};
    check(hle("_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", addr(tag), addr(dev)) == kResultNfpWrongDeviceState &&
              hle("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", addr(dev), 0, 3) == kResultNfpWrongDeviceState,
          "nfp: never a tag");
    uint32_t npad = 99;
    check(hle("_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE", addr(&npad), addr(dev)) == 0 && npad == kNpadHandheld, "nfp: the reader's npad");
    check(hle("_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", addr(dev)) == 0 &&
              hle("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", addr(dev)) == 0 && hle("_ZN2nn3nfp8FinalizeEv") == 0,
          "nfp: stopped, finalised");
    check(hle("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", addr(dev)) == kResultNfpNfcDisabled,
          "nfp: after Finalize, NfcDisabled again");

    constexpr const char* kList = "_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii";
    constexpr const char* kStart = "_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE";
    constexpr const char* kState = "_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE";
    hle("_ZN2nn3nfp10InitializeEv");
    check(hle(kStart, addr(handheld_dev)) == 0, "nfp: start searching on the first controller");
    fake.present[0] = false;
    fake.present[1] = true;
    check(hle(kList, addr(dev), addr(&count), 4) == 0 && count == 1 && dev[0] == kNpadNo1 &&
              hle(kState, addr(handheld_dev)) == uint32_t(NfpDeviceState::Unavailable),
          "nfp: the second controller replaces the disconnected first controller");
    check(hle(kState, addr(dev)) == uint32_t(NfpDeviceState::Initialized) && hle(kStart, addr(dev)) == 0,
          "nfp: the replacement reader can start its own search");
    fake.present[1] = false;
    check(hle(kList, addr(dev), addr(&count), 4) == kResultNfpDeviceNotFound && count == 0,
          "nfp: no readers while both controllers are disconnected");
    fake.present[1] = true;
    check(hle(kStart, addr(dev)) == 0, "nfp: the same reader can start fresh after reconnecting");
    fake.present[0] = true;
    fake.present[1] = false;
    hle("_ZN2nn3nfp8FinalizeEv");

    // A left Joy-Con alone has no NFC reader.
    const uint32_t no1 = kNpadNo1;
    hle("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", kStyleJoyLeft | kStyleJoyRight);
    hle("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj", addr(&no1));
    hle("_ZN2nn3nfp10InitializeEv");
    count = 5;
    check(hle(kGetStyleSet, addr(&no1)) == kStyleJoyLeft &&
              hle("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", addr(dev), addr(&count), 4) == kResultNfpDeviceNotFound &&
              count == 0,
          "nfp: a left Joy-Con alone is no reader");
    hle("_ZN2nn3nfp8FinalizeEv");
}

// Every hid and nfp function the game imports has a host function.
void coverage_test() {
    const char* imports[] = {
        "_ZN2nn3hid26IsSevenSixAxisSensorAtRestEv", "_ZN2nn3hid20ControllerSupportArg10SetDefaultEv",
        "_ZN2nn3hid24GetSupportedNpadStyleSetEv", "_ZN2nn3hid18SwapNpadAssignmentERKjS2_",
        "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj",
        "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", "_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj",
        "_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", "_ZN2nn3hid14DisconnectNpadERKj",
        "_ZN2nn3hid14InitializeNpadEv", "_ZN2nn3hid15GetNpadStyleSetERKj",
        "_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE",
        "_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", "_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE",
        "_ZN2nn3hid20GetNpadJoyAssignmentERKj",
        "_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE",
        "_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm",
        "_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
        "_ZN2nn3hid23MergeSingleJoyAsDualJoyERKjS2_",
        "_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
        "_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
        "_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", "_ZN2nn3hid28SetNpadJoyAssignmentModeDualERKj",
        "_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj", "_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKjNS0_17NpadJoyDeviceTypeE",
        "_ZN2nn3nfp10InitializeEv", "_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii",
        "_ZN2nn3nfp29AttachAvailabilityChangeEventEPNS_2os15SystemEventTypeE", "_ZN2nn3nfp8FinalizeEv",
        "_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE",
        "_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE",
        "_ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorES2_RKj", "_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE",
        "_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE", "_ZN2nn3hid25GetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleE",
        "_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE",
        "_ZN2nn3hid13VibrationNode15SetModulationToEPKS1_RKNS0_19VibrationModulationE", "_ZN2nn3hid13VibrationNode6UpdateEv",
        "_ZN2nn3hid14VibrationMixer10SetMixModeENS0_16VibrationMixModeE", "_ZN2nn3hid14VibrationMixerC1Ev",
        "_ZN2nn3hid15VibrationTarget24SetVibrationDeviceHandleERKNS0_21VibrationDeviceHandleE",
        "_ZN2nn3hid15VibrationTarget26UnsetVibrationDeviceHandleEv", "_ZN2nn3hid15VibrationTargetC1Ev",
        "_ZN2nn3hid15VibrationWriter5WriteERKNS0_14VibrationValueE", "_ZN2nn3hid15VibrationWriterC1Ev",
        "_ZN2nn3hid23VibrationNodeConnection10DisconnectEv", "_ZN2nn3hid23VibrationNodeConnection7ConnectEPNS0_13VibrationNodeES3_",
        "_ZN2nn3hid23VibrationNodeConnectionC1EPNS0_13VibrationNodeES3_", "_ZN2nn3hid23VibrationNodeConnectionC1Ev",
        "_ZNK2nn3hid15VibrationTarget26IsVibrationDeviceHandleSetEv", "_ZNK2nn3hid23VibrationNodeConnection14GetDestinationEv",
        "_ZN2nn3hid15VibrationPlayer18SetCurrentPositionEi", "_ZN2nn3hid15VibrationPlayer4LoadEPKvm",
        "_ZN2nn3hid15VibrationPlayer4PlayEv", "_ZN2nn3hid15VibrationPlayer4StopEv", "_ZN2nn3hid15VibrationPlayer7SetLoopEb",
        "_ZN2nn3hid15VibrationPlayerC1Ev", "_ZNK2nn3hid15VibrationPlayer11GetFileInfoEv", "_ZNK2nn3hid15VibrationPlayer9IsPlayingEv",
        "_ZNK2nn3hid23VibrationNodeConnection13GetModulationEv",
        "_ZN2nn3hid19GetTouchScreenStateILm1EEEvPNS0_16TouchScreenStateIXT_EEE", "_ZN2nn3hid21InitializeTouchScreenEv",
        "_ZN2nn3hid16GetDebugPadStateEPNS0_13DebugPadStateE", "_ZN2nn3hid18InitializeDebugPadEv",
        "_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", "_ZN2nn3nfp12GetModelInfoEPNS0_9ModelInfoERKNS0_12DeviceHandleE",
        "_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", "_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE",
        "_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE",
        "_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE",
        "_ZN2nn3nfp21AttachDeactivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE",
        "_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", "_ZN2nn3nfp7UnmountERKNS0_12DeviceHandleE",
        "_ZN2nn3hid32ResetSevenSixAxisSensorTimestampEv", "_ZN2nn3hid22StopSevenSixAxisSensorEv",
        "_ZN2nn3hid23StartSevenSixAxisSensorEv", "_ZN2nn3hid27GetSevenSixAxisSensorStatesEPNS0_23SevenSixAxisSensorStateEi",
        "_ZN2nn3hid28InitializeSevenSixAxisSensorEPvm",
    };
    int missing = 0;
    for (const char* name : imports)
        if (!nx::hle_lookup(name)) std::printf("missing %s\n", name), ++missing;
    std::printf("%zu imports\n", sizeof imports / sizeof *imports);
    check(missing == 0 && sizeof imports / sizeof *imports == 79, "all 79 hid and nfp imports registered");
}

}  // namespace

// The game's two-player mode (SharedPlayDirector::setEnableSharedPlay): single Joy-Con only, held sideways, No1
// and No2 assigned single; then the controller applet for exactly two.
void coop_tests(Fake& fake) {
    Config cfg;  // handheld
    set_config(cfg);
    reset();
    const uint32_t handheld = kNpadHandheld, no1 = kNpadNo1, no2 = 1;
    constexpr const char* kSetStyles = "_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE";
    constexpr const char* kSingle = "_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj";
    constexpr const char* kApplet = "_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE";
    hle("_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", 1);
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight);
    hle(kSingle, addr(&no1));
    hle(kSingle, addr(&no2));
    check(hle(kGetStyleSet, addr(&handheld)) == 0 && hle(kGetStyleSet, addr(&no1)) == kStyleJoyLeft,
          "two players, handheld: off the console, the first player a left Joy-Con on No1");
    check(seating().wanted == 2 && !seating().keyboard_split, "two players wanted");
    check(hle(kGetStyleSet, addr(&no2)) == 0, "no second controller yet");

    uint8_t arg[kControllerSupportArgSize]{};
    arg[0] = 2, arg[1] = 2, arg[5] = 0;  // min, max (as ControllerConnectChecker asks)
    ControllerSupportResultInfo res{};
    // The game adds the Handheld style for the applet's time, then puts its own back.
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight | kStyleHandheld);
    check(hle(kApplet, addr(&res), addr(arg)) == kResultControllerSupportCanceled, "applet: one player of two is cancelled");
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight);

    // One controller and the keyboard: split.
    fake.can_split = true;
    fake.keyboard = {}, fake.controller = {};
    fake.keyboard.buttons = qilin::host::kPadB;     // the keyboard's A
    fake.controller.buttons = qilin::host::kPadB;   // the controller's right button
    fake.controller.right_x = 1.0f;
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight | kStyleHandheld);
    check(hle(kApplet, addr(&res), addr(arg)) == 0 && res.player_count == 2, "applet: the keyboard and a controller are two");
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight);
    check(seating().keyboard_split, "the keyboard is player one");
    // Joining again: the game disconnects both as it starts sharing, and the applet brings them back unpressed.
    hle("_ZN2nn3hid14DisconnectNpadERKj", addr(&no1));
    hle("_ZN2nn3hid14DisconnectNpadERKj", addr(&no2));
    check(hle(kGetStyleSet, addr(&no1)) == 0 && hle(kGetStyleSet, addr(&no2)) == 0, "both are disconnected");
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight | kStyleHandheld);
    check(hle(kApplet, addr(&res), addr(arg)) == 0 && res.player_count == 2,
          "applet: controllers the game disconnected are two players again");
    hle(kSetStyles, kStyleJoyLeft | kStyleJoyRight);
    check(hle(kGetStyleSet, addr(&no1)) == kStyleJoyLeft, "player one is back on No1");
    check(hle(kGetStyleSet, addr(&no2)) == kStyleJoyRight, "the controller is a right Joy-Con on No2");
    NpadState st[2]{};
    hle("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", addr(st), 1, addr(&no1));
    check(st[0].buttons == kNpadDown, "player one: the keyboard's A, on a sideways left Joy-Con, is its right button");
    hle("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", addr(st), 1, addr(&no2));
    check(st[0].buttons == kNpadA && st[0].right.x == 0, "player two: the controller's right button is A; its right stick isn't the Joy-Con's");
    {
        const PadState keyboard = fake.keyboard, controller = fake.controller;
        fake.keyboard = fake.controller = {};
        fake.keyboard_tap.sample(qilin::host::kPadB, 1);
        fake.keyboard_tap.sample(0, 2);
        fake.tap_ms = 2;
        check(seating().keyboard_split && hle(kGetStyleSet, addr(&no1)) == kStyleJoyLeft &&
                  hle(kGetStyleSet, addr(&no2)) == kStyleJoyRight,
              "the split controllers are available before their input is read");

        fake.tap_ms = 20;
        fake.keyboard_tap.sample(0, fake.tap_ms);
        fake.controller_tap.sample(qilin::host::kPadB, 19);
        fake.controller_tap.sample(0, fake.tap_ms);
        hle("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", addr(st), 1, addr(&no1));
        check(st[0].buttons == kNpadDown, "asking about split availability does not consume the keyboard's tap");

        fake.tap_ms = 40;
        fake.controller_tap.sample(0, fake.tap_ms);
        hle("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", addr(st), 1, addr(&no2));
        check(st[0].buttons == kNpadA, "reading the keyboard does not consume the split controller's tap");
        fake.keyboard_tap.clear();
        fake.controller_tap.clear();
        fake.keyboard = keyboard, fake.controller = controller;
    }
    // Player two holds the Joy-Con upright, pointing at the screen, whatever the hold says.
    fake.controller.buttons = qilin::host::kPadRT | qilin::host::kPadStart;
    fake.controller.left_x = 1.0f;
    hle("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", addr(st), 1, addr(&no2));
    check(st[0].buttons == (kNpadZR | kNpadPlus | kNpadStickRRight) && st[0].right.x == kStickMax && st[0].right.y == 0,
          "player two: ZR and + where they are, the left stick is the Joy-Con's, not turned");
    fake.controller.buttons = qilin::host::kPadA;
    fake.controller.left_x = 0;
    check(assisted(), "the assist mode is seen");

    // Player two's right stick turns its sensor (the controller has no gyro).
    uint32_t h[2]{};
    check(hle("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
              addr(h), 2, addr(&no2), kStyleJoyRight) == 1 && unpack(h[0]).device == 1, "a right Joy-Con: one sensor");
    constexpr const char* get = "_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE";
    SixAxisSensorState s[2]{};
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(hle(get, addr(s), 1, addr(&h[0])) == 1 && near3(s[0].angular_velocity, 0, 0, -0.5f), "right stick right: turning about -z");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    hle(get, addr(s), 1, addr(&h[0]));
    check(s[0].angle.z < -0.005f, "the angle follows");
    // Recentred by its press.
    fake.controller.right_x = 0;
    fake.controller.buttons = kPadRecentre;
    hle("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", addr(st), 1, addr(&no2));
    check(st[0].buttons == 0, "the recentre press isn't the game's");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    hle(get, addr(s), 1, addr(&h[0]));
    check(near(s[0].angle.z, 0) && near3(s[0].direction[1], 0, 1, 0), "recentred: level and ahead");
    fake.controller.buttons = 0;

    // Rumble on player two goes to the controller (the host's first).
    uint32_t vh[2]{};
    hle("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
        addr(vh), 2, addr(&no2), kStyleJoyRight);
    const VibrationValue strong{0.8f, 160.0f, 0.5f, 320.0f};
    fake.rumble_player = -1;
    hle("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", addr(&vh[0]), addr(&strong));
    check(fake.rumble_player == 0, "player two's rumble on the controller");

    // A second controller arrives: no split, the controllers are the players again.
    constexpr const char* kNfpStart = "_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE";
    const uint32_t reader[2] = {no2, 0};
    hle("_ZN2nn3nfp10InitializeEv");
    check(hle(kNfpStart, addr(reader)) == 0, "nfp: start searching on the shared controller");
    fake.can_split = false;
    fake.present[1] = true;
    check(!seating().keyboard_split && hle(kGetStyleSet, addr(&no2)) == kStyleJoyRight, "two controllers: no split");
    check(hle(kNfpStart, addr(reader)) == 0, "nfp: the same Npad with a different host controller can search");
    hle("_ZN2nn3nfp8FinalizeEv");
    fake.present[1] = false;

    // Back to one player: the console's npad again.
    hle(kSetStyles, kStyleFullKey | kStyleHandheld | kStyleJoyDual);
    hle("_ZN2nn3hid28SetNpadJoyAssignmentModeDualERKj", addr(&no1));
    hle("_ZN2nn3hid28SetNpadJoyAssignmentModeDualERKj", addr(&no2));
    check(seating().wanted == 1 && hle(kGetStyleSet, addr(&handheld)) == kStyleHandheld, "one player: on the console again");
    fake.keyboard = {}, fake.controller = {};
}

// A gyroscope's own slow turn is taken off once the controller has lain still, and a slow turn by hand isn't.
static void test_gyro_rest() {
    GyroRest rest;
    const auto reading = [](float turn, float shake, int i) {
        MotionSample s;
        s.acceleration = {0.0f, 0.0f, -1.0f + (i % 2 ? shake : -shake)};
        s.angular_velocity = {0.0002f, -0.001f, turn};
        return s;
    };
    MotionSample out;
    for (int i = 0; i < 200; ++i) out = rest.correct(reading(0.002f, 0.002f, i), 0.005f);
    check(out.angular_velocity.z == 0.002f, "less than the time asked for: nothing taken off yet");
    for (int i = 0; i < 200; ++i) out = rest.correct(reading(0.002f, 0.002f, i), 0.005f);
    check(std::abs(out.angular_velocity.z) < 1e-5f && std::abs(out.angular_velocity.y) < 1e-5f, "at rest: its error is gone");
    for (int i = 0; i < 1000; ++i) out = rest.correct(reading(0.005f, 0.02f, i), 0.005f);
    check(std::abs(out.angular_velocity.z - 0.003f) < 1e-5f, "a slow turn in a hand stays a turn");
    for (int i = 0; i < 1000; ++i) out = rest.correct(reading(0.02f, 0.0f, i), 0.005f);
    check(std::abs(out.angular_velocity.z - 0.018f) < 1e-5f, "and so does a faster steady one");
    rest.reset();
    check(rest.error().z == 0, "another controller starts without it");
}

int main() {
    test_gyro_rest();
    Fake fake;
    set_pad_source(&fake);
    mapping_tests();
    motion_tests();
    vibration_file_tests();
    npad_tests(fake);
    touch_tests(fake);
    focus_edge_tests(fake);
    sixaxis_tests(fake);
    vibration_tests(fake);
    coop_tests(fake);
    nfp_tests(fake);
    coverage_test();
    set_pad_source(nullptr);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
