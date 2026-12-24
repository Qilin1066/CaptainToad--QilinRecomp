// The player's pad, as the host layer reports it (display.hpp).
#pragma once

#include <cstdint>
#include <array>

namespace qilin::host {

// The pad's buttons, by an Xbox pad's names (any SDL gamepad maps onto them).
// The left stick counts as the D-pad past half way. The keyboard is read
// key by key (key_down), for the game's settings to bind.
enum PadButton : uint32_t {
    kPadUp = 1u << 0, kPadDown = 1u << 1, kPadLeft = 1u << 2, kPadRight = 1u << 3,
    kPadA = 1u << 4, kPadB = 1u << 5, kPadX = 1u << 6, kPadY = 1u << 7,
    kPadStart = 1u << 8, kPadBack = 1u << 9, kPadGuide = 1u << 10,
    kPadClick = 1u << 11,  // the mouse's left button
    kPadLB = 1u << 12, kPadRB = 1u << 13,  // the shoulder buttons
    kPadLT = 1u << 14, kPadRT = 1u << 15,  // the triggers, past half way
    kPadL3 = 1u << 16, kPadR3 = 1u << 17,  // the sticks, pressed in
    kPadMouseRight = 1u << 18, kPadMouseMiddle = 1u << 19,  // the mouse's other buttons
    // Buttons past an Xbox 360 pad's: Share, Create, Capture or the microphone's (kPadMisc), the back's paddles as Xbox
    // names them (P1 and P3 right, P2 and P4 left; a Steam Deck's R4, L4, R5, L5) and the touchpad pressed in.
    // (Bits 24 and 25 are the settings' own.)
    kPadMisc = 1u << 26, kPadP1 = 1u << 27, kPadP2 = 1u << 28, kPadP3 = 1u << 29, kPadP4 = 1u << 30, kPadTouchpad = 1u << 31,
};

// The letter a face button is printed with (SDL_GetGamepadButtonLabel). kPadA, kPadB, kPadX and kPadY stay the
// bottom, right, left and top buttons on every pad; a Switch Pro Controller or Joy-Con prints B, A, Y and X there,
// a GameCube-style pad A, X, B and Y, a PlayStation pad shapes (other).
enum class FaceLabel : uint8_t { unknown, a, b, x, y, other };
// The face buttons {south, east, west, north}: all four lettered, each letter once.
constexpr bool lettered_faces(const std::array<FaceLabel, 4>& labels) {
    unsigned seen = 0;
    for (FaceLabel l : labels) {
        if (l == FaceLabel::unknown || l == FaceLabel::other) return false;
        seen |= 1u << static_cast<unsigned>(l);
    }
    return seen == 0x1eu;
}
// Where the buttons printed A, B, X and Y are, as kPadA..kPadY (by position), given the labels of {south, east,
// west, north}. A pad that isn't lettered A, B, X and Y once each is taken as an Xbox pad's {kPadA, kPadB, kPadX,
// kPadY}.
constexpr std::array<uint32_t, 4> labelled_buttons(const std::array<FaceLabel, 4>& labels) {
    std::array<uint32_t, 4> out{kPadA, kPadB, kPadX, kPadY};
    if (!lettered_faces(labels)) return out;
    constexpr uint32_t positions[4] = {kPadA, kPadB, kPadX, kPadY};
    for (unsigned i = 0; i < 4; ++i) out[static_cast<unsigned>(labels[i]) - 1] = positions[i];
    return out;
}

// One controller's state as of the last poll (Display::pad_state).
struct PadState {
    uint32_t buttons = 0;        // PadButton bits, the left stick past its threshold counting as the D-pad
    uint32_t stick_buttons = 0;  // those of them the left stick alone presses (not the D-pad itself)
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;  // -1 to 1, y up, dead zone removed
    float left_trigger = 0, right_trigger = 0;               // 0 to 1
    bool motion = false;         // it has an accelerometer and a gyroscope, both on
};
// A motion-sensing controller's reading (SDL's axes for a pad held in front of
// you: x right, y out of its face, z towards the player): acceleration in
// m/s^2 (gravity's included, away from the earth), turning in rad/s.
struct MotionReading {
    uint64_t ns = 0;  // when, by SDL's sensor clock
    float accel[3] = {0, 0, 0}, gyro[3] = {0, 0, 0};
    uint32_t device = 0;  // connection that produced this sample; zero when the source has no identity
};

// A physical Wii Remote, including the camera data that ordinary gamepad axes cannot carry.
struct WiiRemoteState {
    bool present = false, nunchuk = false, motion_plus = false;
    uint16_t buttons = 0;  // WPAD core button bits, plus C and Z
    float stick_x = 0, stick_y = 0;
    struct Dot { uint16_t x = 0, y = 0, size = 0; };
    std::array<Dot, 4> dots{};
    float nunchuk_accel[3] = {0, 9.80665f, 0};  // SDL's axes, m/s^2
};

}  // namespace qilin::host
