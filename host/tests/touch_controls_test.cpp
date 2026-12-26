// The controller over the picture (touch_controls.hpp): which fingers it takes, what they press, and what it leaves.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

#include "qilin/host/phone_motion.hpp"
#include "qilin/host/touch_controls.hpp"

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

// Four fingers anywhere in any order, the window turned under them: what is held is a finger's, and with the last one
// gone nothing is.
void any_fingers() {
    using namespace qilin::host;
    uint32_t seed = 1;
    const auto below = [&](uint32_t n) { return seed = seed * 1664525u + 1013904223u, (seed >> 12) % n; };
    bool owners = true, held_right = true, let_go = true, within = true;
    for (int run = 0; run < 2000; ++run) {
        TouchControls c;
        c.show(true);
        c.place(0, 0, 1280, 720, 1);
        std::map<uint32_t, bool> down;
        for (int step = 0; step < 60; ++step) {
            const uint32_t finger = below(4);
            const float x = float(below(1280)), y = float(below(720));
            switch (below(6)) {
            case 0:
            case 1: down[finger] = c.down(1, finger, x, y); break;
            case 2:
            case 3: owners &= c.motion(1, finger, x, y) == down[finger]; break;
            case 4: owners &= c.up(1, finger) == std::exchange(down[finger], false); break;
            default:
                if (below(8) == 0) c.place(0, 0, 600 + float(below(1000)), 300 + float(below(800)), 1);
                else if (below(20) == 0) c.release(), down.clear();
            }
            size_t fingers = 0, held = 0;
            for (const auto& [id, on] : down) fingers += on;
            for (const auto& b : c.buttons()) held += b.held;
            for (const auto& s : c.sticks()) held += s.held, within &= std::hypot(s.to_x, s.to_y) <= 1.0001f;
            held_right &= held <= fingers;
            PadState taps, now;
            c.add_to(taps), c.add_to(now);  // (the first takes the taps)
            if (!fingers) let_go &= !held && !c.active() && !now.buttons && now.left_x == 0 && now.right_x == 0;
        }
    }
    check(owners, "any fingers: each moves and lets go of what it took");
    check(held_right, "any fingers: no more held than fingers");
    check(let_go, "any fingers: none left, nothing held");
    check(within, "any fingers: a stick never past its rim");
}
}  // namespace

int main() {
    using namespace qilin::host;
    any_fingers();
    {  // A keyboard or mouse in hand: from the first key to the next touch.
        HandsAt hands;
        check(!hands.keyboard(), "a phone begins with the screen");
        for (const int own : {0, 102, 127, 128, 129, 262, 272, 282}) hands.key(own);
        check(!hands.keyboard(), "a phone's volume, power and back, and a headset's keys, are no keyboard");
        for (const int typed : {4, 26, 40, 82, 224, 229}) {
            hands.key(typed);
            check(hands.keyboard(), "a letter, Enter, an arrow, Shift");
            hands.finger();
            check(!hands.keyboard(), "the screen touched again");
        }
        hands.mouse();
        check(hands.keyboard(), "a mouse button");
    }
    TouchControls c;
    c.place(0, 0, 1920, 1080, 1);
    const auto button = [&](uint32_t bit) {
        for (const TouchControls::Button& b : c.buttons())
            if (b.bit == bit) return b;
        return TouchControls::Button{};
    };
    const auto pad = [&] {
        PadState p;
        c.add_to(p);
        return p;
    };
    const auto a = button(kPadB), b = button(kPadA), zr = button(kPadRT);
    check(!c.down(1, 1, a.x, a.y) && !c.active(), "not shown: every finger is the game's");
    c.show(true);
    check(!c.down(1, 1, 960, 540), "the middle of the picture is the game's touch screen");
    check(c.down(1, 1, a.x, a.y) && pad().buttons == kPadB, "the Switch's A, by its place on the pad");
    check(c.down(1, 2, zr.x, zr.y) && pad().buttons == (kPadB | kPadRT) && pad().right_trigger == 1, "two fingers, two buttons");
    check(c.motion(1, 1, b.x, b.y) && pad().buttons == (kPadA | kPadRT), "a finger rolls from A onto B");
    check(c.motion(1, 1, 960, 540) && pad().buttons == (kPadA | kPadRT), "off every button it keeps the last");
    check(!c.motion(1, 9, a.x, a.y) && !c.up(2, 1), "a finger it didn't take isn't its own");
    check(c.up(1, 1) && c.up(1, 2) && pad().buttons == 0, "let go");
    c.down(1, 3, a.x, a.y);
    c.up(1, 3);
    check(pad().buttons == kPadB && pad().buttons == 0, "a tap between two looks counts, once");

    const TouchControls::Stick left = c.sticks()[0], right = c.sticks()[1];
    check(c.down(1, 4, left.x, left.y) && pad().left_x == 0 && pad().left_y == 0, "a thumb resting on the stick");
    c.motion(1, 4, left.x + 10 * left.radius, left.y);
    PadState p = pad();
    check(p.left_x == 1 && p.left_y == 0 && p.buttons == kPadRight && p.stick_buttons == kPadRight, "past its edge: all the way");
    c.motion(1, 4, left.x + left.radius, left.y - left.radius);
    p = pad();
    check(std::abs(std::hypot(p.left_x, p.left_y) - 1) < 1e-5f && p.left_y > 0.7f, "slanted: on the circle, up is up");
    check(c.down(1, 5, right.x, right.y + right.radius) && std::abs(pad().right_y + 1) < 1e-5f && pad().left_x > 0.7f, "both sticks");
    c.show(false);
    check(!c.active() && pad().left_x == 0 && pad().buttons == 0, "hidden: everything let go");

    // Every control at the shapes and sizes of screens there are, at each size the settings offer: on the screen, clear of
    // rounded corners, and none over another.
    struct Screen {
        const char* name;
        float w, h, density;  // pixels, and those of a 160th of an inch
        bool upright = false;
    };
    constexpr Screen screens[] = {
        {"a small phone", 1520, 720, 2}, {"a phone", 2400, 1080, 2.625f}, {"a very wide phone", 2520, 1080, 2.8f},
        {"a folding phone, open", 2208, 1768, 2.4f}, {"a folding phone, closed", 2316, 904, 2.6f}, {"a small tablet", 1920, 1200, 2},
        {"a tablet", 2360, 1640, 2}, {"a large tablet", 2732, 2048, 2}, {"a tablet's half", 1180, 1640, 2, true},
        {"an upright phone", 1080, 2400, 2.625f, true}, {"a television", 1280, 720, 0}, {"one that says nothing", 2048, 1536, 0},
    };
    constexpr float kMillimetre = 160 / 25.4f;
    for (const Screen& screen : screens) {
        bool apart = true, inside = true, corners = true;
        for (const float scale : {0.5f, 1.0f, 1.5f}) {
            c.place(40, 0, screen.w, screen.h, scale, screen.density);
            struct Round {
                float x, y, radius;
            };
            std::vector<Round> all;
            for (const auto& x : c.buttons()) all.push_back({x.x, x.y, x.radius});
            for (const auto& x : c.sticks()) all.push_back({x.x, x.y, x.radius});
            const float round = 40 * screen.density;  // (the corners of today's phones: some 25 to 45)
            for (const Round& x : all) {
                inside = inside && x.x - x.radius >= 40 && x.x + x.radius <= 40 + screen.w && x.y - x.radius >= 0 && x.y + x.radius <= screen.h;
                for (const Round& y : all) apart = apart && (&x == &y || std::hypot(x.x - y.x, x.y - y.y) > x.radius + y.radius);
                const float in_x = std::min(x.x - 40, 40 + screen.w - x.x), in_y = std::min(x.y, screen.h - x.y);
                if (scale >= 1 && in_x < round && in_y < round) corners = corners && std::hypot(round - in_x, round - in_y) + x.radius <= round;
            }
        }
        if (!apart || !inside || !corners) std::printf("on %s:\n", screen.name);
        check(inside, "every control on the screen");
        check(apart, "no control over another");
        check(corners, "none under a rounded corner");
        if (!(screen.density > 0)) continue;
        c.place(0, 0, screen.w, screen.h, 1, screen.density);
        const auto size = [&](float pixels) { return pixels / screen.density / kMillimetre; };
        const TouchControls::Button face = button(kPadB), start = button(kPadStart), shoulder = button(kPadLB);
        if (size(2 * face.radius) < 7 || size(2 * face.radius) > 11) std::printf("on %s: %.1f mm\n", screen.name, double(size(2 * face.radius)));
        check(size(2 * face.radius) >= 7 && size(2 * face.radius) <= 11, "a round button is as big as a thumb needs, and no bigger");
        check(size(c.sticks()[0].radius) <= 11, "a stick's way is a thumb's");
        c.show(true);
        const float beside = 3 * kMillimetre * screen.density;  // (a finger 3 mm off its middle)
        check(c.down(1, 20, start.x + beside, start.y) && pad().buttons == kPadStart, "the small buttons are met by a finger");
        c.up(1, 20);
        check(size(std::hypot(shoulder.x - c.sticks()[0].x, shoulder.y - c.sticks()[0].y)) < 50, "L is within reach of the stick");
    }
    c.place(40, 0, 1280, 720, 1);
    c.show(true);
    check(!c.take_settings(), "the settings weren't asked for");
    const auto settings = button(0);
    c.down(1, 6, settings.x, settings.y);
    check(c.take_settings() && !c.take_settings() && pad().buttons == 0, "the settings' button, once, and none of the game's");
    c.down(1, 7, NAN, 5);
    c.place(0, 0, 0, 0, 1);
    check(c.sticks()[0].radius > 0, "a window without a size keeps the last places");

    // A phone held upright before the player, turned to each side: gravity's push is up, which a pad held the same way
    // (its face to the player) has on its -z; a turn of the wrist about the screen's own axis stays one about it.
    const float up[4][3] = {{0, 1, 0}, {1, 0, 0}, {0, -1, 0}, {-1, 0, 0}};
    for (int k = 0; k < 4; ++k) {
        float pad_axes[3];
        qilin::host::phone_to_pad(k, up[k], pad_axes);
        check(pad_axes[0] == 0 && pad_axes[1] == 0 && pad_axes[2] == -1, "a phone turned to any side has its top up");
        const float about_screen[3] = {0, 0, 2};
        qilin::host::phone_to_pad(k, about_screen, pad_axes);
        check(pad_axes[0] == 0 && pad_axes[1] == 2 && pad_axes[2] == 0, "a turn about the screen is one about the pad's face");
    }
    const float rightwards[3] = {0, -1, 0};  // (its right side, held with the right edge up)
    float pad_axes[3];
    qilin::host::phone_to_pad(1, rightwards, pad_axes);
    check(pad_axes[0] == 1 && pad_axes[1] == 0 && pad_axes[2] == 0, "its right is the pad's right");
    qilin::host::phone_to_pad(-1, rightwards, pad_axes);
    check(pad_axes[0] == -1, "and the other way round when held the other way");

    // How it is held against how it is by nature: a phone, a tablet that lies across by nature, and unknown ones.
    using qilin::host::phone_quarters;
    check(phone_quarters(1, 0) == 1 && phone_quarters(3, 0) == 3, "a phone, both ways across");
    check(phone_quarters(1, 1) == 0 && phone_quarters(3, 1) == 2 && phone_quarters(0, 1) == 3, "a tablet that lies across");
    check(phone_quarters(-1, -1) == 1 && phone_quarters(-1, 1) == 0, "one that doesn't say is held across");

    // Stamps as SDL gives them: one each, two or three at once, none new, and a break.
    constexpr uint64_t ms = 1'000'000;
    for (const int at_once : {1, 2, 3, 5}) {
        qilin::host::PhoneClock clock;
        uint64_t last = 0, stamp = 1000 * ms;
        bool rising = true, even = true;
        for (int k = 0; k < 400; ++k, stamp += uint64_t(at_once) * 5 * ms)
            for (int one = 0; one < at_once; ++one) {
                const uint64_t t = clock.advance(stamp);
                rising = rising && t > last;
                if (k > 100) even = even && t - last > 4 * ms && t - last < 6 * ms;
                last = t;
            }
        check(rising && even, "every reading has a time of its own, evenly apart");
        const uint64_t true_end = stamp - uint64_t(at_once) * 5 * ms;
        check(last >= true_end && last < true_end + uint64_t(at_once) * 6 * ms, "and the time is the stamps' in the long run");
        const uint64_t after = clock.advance(stamp + 1000 * ms);
        check(after - last > 1000 * ms && after - last < 1030 * ms, "a break is one");
        check(clock.advance(1) > after, "never back");
    }
    return failures != 0;
}
