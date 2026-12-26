// A Switch controller drawn over the picture for a touch screen: two sticks,
// the buttons and one for the settings. A finger that comes down on one of
// them is theirs until it lifts; every other finger goes on to the game's own
// touch screen (touch.hpp). Pure: no window, no drawing (the menu draws it).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "qilin/host/pad.hpp"

namespace qilin::host {

// Whether the player's hands are at a keyboard or mouse (a tablet with one attached, a phone on a desk) and not at the
// screen, whose controls would only cover the picture then: from the first key typed or button clicked to the next touch.
class HandsAt {
public:
    // A key by its USB code (SDL's scancode). A phone's own keys (volume, power, back) and a headset's aren't a keyboard.
    void key(int code) {
        if ((code >= 4 && code <= 82) || (code >= 224 && code <= 231)) keyboard_ = true;
    }
    void mouse() { keyboard_ = true; }
    void finger() { keyboard_ = false; }
    bool keyboard() const { return keyboard_; }

private:
    bool keyboard_ = false;
};

class TouchControls {
public:
    struct Button {
        const char* label;
        uint32_t bit;  // as the game's pad takes it: by position (its A is the right one, kPadB); 0: the settings
        float x = 0, y = 0, radius = 0;  // pixels
        bool held = false;
    };
    struct Stick {
        float x = 0, y = 0, radius = 0;  // pixels; the knob goes `radius` from the centre
        float to_x = 0, to_y = 0;        // -1 to 1, y up
        bool held = false;
    };

    bool shown() const { return shown_; }
    void show(bool on) {
        if (on == shown_) return;
        shown_ = on;
        release();
    }
    // The part of the window free of notches and rounded corners, in the window's pixels, and the controls' size
    // (1: their own). `density`: the pixels of a 160th of an inch, 0 when it isn't known. Fingers stay on what they hold.
    void place(float left, float top, float width, float height, float scale, float density = 0) {
        const std::array<float, 6> now{left, top, width, height, scale, density};
        if (now == placed_ || !(width > 0) || !(height > 0)) return;
        placed_ = now;
        // Laid out on a picture 720 units high, measured from the corners; the two sides need 800 across. A thumb is as
        // big on a tablet as on a phone: past 0.65 of a 160th of an inch (a round button of 9.5 mm) a unit doesn't grow
        // with the screen. However large the player wants them, they never lie over each other.
        float unit = std::min(height / 720, width / 800);
        if (density > 0) unit = std::min(unit, 0.65f * density);
        const float u = std::min({unit * scale, height / 540, width / 800});
        // Higher than that, a screen is held further up, and nobody's thumb goes from there to its top: the lower
        // controls rise a little and L, R, ZL and ZR stay as near to them as on a phone.
        const float spare = std::max(0.0f, height - 720 * u);
        const float right = left + width, bottom = top + height - std::min(spare * 0.3f, 160 * u), middle = left + width / 2;
        const float shoulders = std::max(top + 60 * u, bottom - 660 * u);
        sticks_[0].x = left + 165 * u, sticks_[0].y = bottom - 200 * u, sticks_[0].radius = 95 * u;
        sticks_[1].x = right - 390 * u, sticks_[1].y = bottom - 115 * u, sticks_[1].radius = 75 * u;
        const auto put = [&](size_t k, float x, float y, float radius) {
            buttons_[k].x = x, buttons_[k].y = y, buttons_[k].radius = radius * u;
        };
        const float fx = right - 155 * u, fy = bottom - 290 * u;
        put(0, fx + 80 * u, fy, 46), put(1, fx, fy + 80 * u, 46), put(2, fx, fy - 80 * u, 46), put(3, fx - 80 * u, fy, 46);
        put(4, left + 70 * u, shoulders, 42), put(5, right - 70 * u, shoulders, 42);
        put(6, left + 175 * u, shoulders, 42), put(7, right - 175 * u, shoulders, 42);
        put(8, middle + 85 * u, top + 38 * u, 28), put(9, middle - 85 * u, top + 38 * u, 28), put(10, middle, top + 38 * u, 28);
    }

    // A finger at a place in the window's pixels. True: it is the controls', not the game's touch screen's.
    bool down(uint64_t device, uint64_t finger, float x, float y) {
        if (!shown_ || !std::isfinite(x) || !std::isfinite(y)) return false;
        up(device, finger);  // (its end was never told)
        Finger f{device, finger, kNone, false};
        for (size_t k = 0; k < sticks_.size(); ++k)
            if (!sticks_[k].held && away(x, y, sticks_[k].x, sticks_[k].y) <= sticks_[k].radius * 1.5f) f.on = kStick + k, f.stick = true;
        // (A button near a stick's edge is the button.)
        if (const size_t button = button_at(x, y); button != kNone) f.on = button, f.stick = false;
        if (f.on == kNone) return false;
        fingers_.push_back(f);
        if (f.on == kSettings) settings_ = true;
        move(fingers_.back(), x, y);
        refresh();
        if (!f.stick) tapped_ |= buttons_[f.on].bit;
        return true;
    }
    bool motion(uint64_t device, uint64_t finger, float x, float y) {
        Finger* f = find(device, finger);
        if (!f) return false;
        if (std::isfinite(x) && std::isfinite(y)) move(*f, x, y), refresh();
        return true;
    }
    bool up(uint64_t device, uint64_t finger) {
        Finger* f = find(device, finger);
        if (!f) return false;
        if (f->stick) sticks_[f->on - kStick] = centred(sticks_[f->on - kStick]);
        fingers_.erase(fingers_.begin() + (f - fingers_.data()));
        refresh();
        return true;
    }
    // Every finger let go (the menu opens, the window loses the focus).
    void release() {
        fingers_.clear();
        for (Stick& s : sticks_) s = centred(s);
        tapped_ = 0;
        settings_ = false;
        refresh();
    }

    bool active() const { return !fingers_.empty(); }
    // The settings' button was pressed since the last call.
    bool take_settings() { return std::exchange(settings_, false); }
    // What the fingers hold, over the player's pad. A tap that came and went between two calls counts once.
    void add_to(PadState& pad) {
        uint32_t held = std::exchange(tapped_, 0u);
        for (const Button& b : buttons_)
            if (b.held) held |= b.bit;
        pad.buttons |= held;
        if (held & kPadLT) pad.left_trigger = 1;
        if (held & kPadRT) pad.right_trigger = 1;
        if (sticks_[0].held) {
            pad.left_x = sticks_[0].to_x, pad.left_y = sticks_[0].to_y;
            // Past half way it counts as the D-pad (pad.hpp).
            uint32_t way = 0;
            if (pad.left_y > 0.5f) way |= kPadUp;
            if (pad.left_y < -0.5f) way |= kPadDown;
            if (pad.left_x < -0.5f) way |= kPadLeft;
            if (pad.left_x > 0.5f) way |= kPadRight;
            pad.stick_buttons = way & ~(pad.buttons & ~pad.stick_buttons);
            pad.buttons |= way;
        }
        if (sticks_[1].held) pad.right_x = sticks_[1].to_x, pad.right_y = sticks_[1].to_y;
    }

    std::span<const Button> buttons() const { return buttons_; }
    std::span<const Stick> sticks() const { return sticks_; }

private:
    static constexpr size_t kNone = ~size_t{0}, kSettings = 10, kStick = 100;
    struct Finger {
        uint64_t device, id;
        size_t on;  // a button's place, or kStick and the stick's
        bool stick;
    };
    static float away(float x, float y, float to_x, float to_y) { return std::hypot(x - to_x, y - to_y); }
    static Stick centred(Stick s) {
        s.to_x = s.to_y = 0, s.held = false;
        return s;
    }
    // The nearest button within reach (a little more than what is drawn; the three small ones, as much as a finger needs).
    size_t button_at(float x, float y) const {
        size_t best = kNone;
        float least = 0;
        for (size_t k = 0; k < buttons_.size(); ++k) {
            const float d = away(x, y, buttons_[k].x, buttons_[k].y);
            if (d <= buttons_[k].radius * (k < 8 ? 1.25f : 1.5f) && (best == kNone || d < least)) best = k, least = d;
        }
        return best;
    }
    Finger* find(uint64_t device, uint64_t finger) {
        for (Finger& f : fingers_)
            if (f.device == device && f.id == finger) return &f;
        return nullptr;
    }
    void move(Finger& f, float x, float y) {
        if (!f.stick) {
            // Rolled from one button onto another (B held, then A): that one. Off them all it keeps the last.
            if (const size_t button = button_at(x, y); button != kNone && f.on != kSettings && button != kSettings) f.on = button;
            return;
        }
        Stick& s = sticks_[f.on - kStick];
        s.held = true;
        float dx = (x - s.x) / s.radius, dy = (s.y - y) / s.radius;
        if (const float length = std::hypot(dx, dy); length > 1) dx /= length, dy /= length;
        else if (length < 0.12f) dx = dy = 0;  // a resting thumb
        s.to_x = dx, s.to_y = dy;
    }
    void refresh() {
        for (Button& b : buttons_) b.held = false;
        for (const Finger& f : fingers_)
            if (!f.stick) buttons_[f.on].held = true;
    }

    bool shown_ = false, settings_ = false;
    uint32_t tapped_ = 0;
    std::array<float, 6> placed_{};
    std::array<Button, 11> buttons_{{{"A", kPadB}, {"B", kPadA}, {"X", kPadY}, {"Y", kPadX}, {"L", kPadLB}, {"R", kPadRB},
                                     {"ZL", kPadLT}, {"ZR", kPadRT}, {"+", kPadStart}, {"-", kPadBack}, {"", 0}}};
    std::array<Stick, 2> sticks_{};
    std::vector<Finger> fingers_;
};

}  // namespace qilin::host
