// The controls and their remapping (controls.hpp).
#include "nx/settings/controls.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <string_view>

namespace nx::settings {
namespace host = qilin::host;

namespace {

constexpr const char* kControlNames[kControlCount] = {
    "a", "b", "x", "y", "l", "r", "zl", "zr", "plus", "minus",
    "up", "down", "left", "right", "lstick", "rstick",
    "move_up", "move_down", "move_left", "move_right",
    "camera_up", "camera_down", "camera_left", "camera_right", "recentre",
    "settings", "screenshot", "fast_forward", "hide_hud", "volume_down", "volume_up", "mute"};
constexpr const char* kControlLabels[kControlCount] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Left stick press", "Right stick press",
    "Move up (left stick)", "Move down (left stick)", "Move left (left stick)", "Move right (left stick)",
    "Camera up (right stick)", "Camera down (right stick)", "Camera left (right stick)", "Camera right (right stick)",
    "Recentre the motion sensor", "Open these settings", "Save a screenshot", "Fast forward (held)",
    "Hide the HUD (held)", "Volume down", "Volume up", "Mute"};
// What runtime/hid takes (by position) as each Switch button.
constexpr uint32_t kHidBits[kControlCount] = {
    host::kPadB, host::kPadA, host::kPadY, host::kPadX, host::kPadLB, host::kPadRB, host::kPadLT, host::kPadRT,
    host::kPadStart, host::kPadBack, host::kPadUp, host::kPadDown, host::kPadLeft, host::kPadRight, host::kPadL3,
    host::kPadR3, 0, 0, 0, 0, 0, 0, 0, 0, kRecentreBit};

struct PadName {
    const char* name;   // in the file
    const char* label;  // in the menu
    uint32_t bit;
};
constexpr PadName kPadNames[] = {
    {"Up", "Pad Up", host::kPadUp},          {"Down", "Pad Down", host::kPadDown},  {"Left", "Pad Left", host::kPadLeft},
    {"Right", "Pad Right", host::kPadRight}, {"A", "Pad A", host::kPadA},           {"B", "Pad B", host::kPadB},
    {"X", "Pad X", host::kPadX},             {"Y", "Pad Y", host::kPadY},           {"Start", "Pad Start", host::kPadStart},
    {"Back", "Pad Back", host::kPadBack},    {"Guide", "Pad Guide", host::kPadGuide},
    {"LB", "Pad LB", host::kPadLB},          {"RB", "Pad RB", host::kPadRB},        {"LT", "Pad LT", host::kPadLT},
    {"RT", "Pad RT", host::kPadRT},          {"L3", "Pad L3", host::kPadL3},        {"R3", "Pad R3", host::kPadR3},
    {"Misc", "Pad Share", host::kPadMisc},   {"P1", "Pad paddle P1", host::kPadP1}, {"P2", "Pad paddle P2", host::kPadP2},
    {"P3", "Pad paddle P3", host::kPadP3},   {"P4", "Pad paddle P4", host::kPadP4}, {"Touchpad", "Pad touchpad", host::kPadTouchpad},
};
// The mouse's inputs beyond the two that play (the touch screen, the motion sensor): bound as keys of these names.
struct MouseName {
    const char* name;   // in the file, after "mouse:"
    const char* key;    // Display's
    const char* label;  // in the menu
};
constexpr MouseName kMouseNames[] = {
    {"Middle", "Mouse Middle", "Middle mouse button"},      {"Back", "Mouse Back", "Mouse button Back"},
    {"Forward", "Mouse Forward", "Mouse button Forward"},   {"WheelUp", "Mouse WheelUp", "Mouse wheel up"},
    {"WheelDown", "Mouse WheelDown", "Mouse wheel down"},
};
constexpr uint32_t kDpad = host::kPadUp | host::kPadDown | host::kPadLeft | host::kPadRight;

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool same_name(std::string_view a, std::string_view b) {
    const auto folded = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; };
    return std::ranges::equal(a, b, [&](char x, char y) { return folded(x) == folded(y); });
}

}  // namespace

const char* control_name(Control c) { return c < kControlCount ? kControlNames[c] : "?"; }
const char* control_label(Control c) { return c < kControlCount ? kControlLabels[c] : "?"; }

bool binding_filter_matches(std::string_view query, std::string_view row) {
    constexpr std::string_view spaces = " \t\r\n";
    size_t at = query.find_first_not_of(spaces);
    if (at == std::string_view::npos) return true;
    const auto names = lower(std::string(row));
    while (at != std::string_view::npos) {
        const size_t end = query.find_first_of(spaces, at);
        if (names.find(lower(std::string(query.substr(at, end - at)))) == std::string::npos) return false;
        if (end == std::string_view::npos) break;
        at = query.find_first_not_of(spaces, end);
    }
    return true;
}

Control control_by_name(const std::string& name) {
    const std::string l = lower(trim(name));
    for (unsigned c = 0; c < kControlCount; ++c)
        if (l == kControlNames[c]) return Control(c);
    return kControlCount;
}

uint32_t hid_bit(Control c) { return c < kControlCount ? kHidBits[c] : 0; }

const char* pad_button_name(uint32_t bit) {
    for (const PadName& p : kPadNames)
        if (p.bit == bit) return p.name;
    return nullptr;
}

bool key_reserved(const std::string& name) {
    const std::string l = lower(trim(name));
    return l == "escape" || l == "f1" || l == "f3" || l == "f9" || l == "f11";
}

bool same_input(const Binding& a, const Binding& b) {
    return a.kind == b.kind && (a.kind == Binding::kPad ? a.pad == b.pad : same_name(a.key, b.key));
}

std::string binding_text(const Binding& b) {
    if (b.kind == Binding::kKey) {
        for (const MouseName& m : kMouseNames)
            if (same_name(b.key, m.key)) return std::string("mouse:") + m.name;
        return "key:" + b.key;
    }
    if (const char* n = pad_button_name(b.pad)) return std::string("pad:") + n;
    return "?";
}

std::string binding_label(const Binding& b) {
    if (b.kind == Binding::kKey) {
        for (const MouseName& m : kMouseNames)
            if (same_name(b.key, m.key)) return m.label;
        return b.key;
    }
    for (const PadName& p : kPadNames)
        if (p.bit == b.pad) return p.label;
    return "?";
}

bool parse_binding(const std::string& text, Binding& b, std::string& why) {
    const std::string t = trim(text);
    const size_t colon = t.find(':');
    if (colon == std::string::npos) {
        why = "'" + t + "' isn't an input: write pad:<button> or key:<key>";
        return false;
    }
    const std::string kind = lower(trim(t.substr(0, colon))), name = trim(t.substr(colon + 1));
    if (kind == "pad") {
        for (const PadName& p : kPadNames)
            if (same_name(name, p.name)) {
                b = {Binding::kPad, p.bit, {}};
                why.clear();
                return true;
            }
        why = "'" + name + "' isn't a pad button (Up Down Left Right A B X Y Start Back Guide LB RB LT RT L3 R3 Misc P1 P2 P3 P4 Touchpad)";
        return false;
    }
    if (kind == "key") {
        if (name.empty()) {
            why = "key: needs a key's name";
            return false;
        }
        if (std::ranges::any_of(name, [](unsigned char c) { return c < 0x20 || c == 0x7f; })) {
            why = "a key name cannot contain control characters";
            return false;
        }
        if (key_reserved(name)) {
            why = "key:" + name +
                  " is kept for the program (reserved keys: Escape, F1, F3, F9 and F11)";
            return false;
        }
        b = {Binding::kKey, 0, name};
        why.clear();
        return true;
    }
    if (kind == "mouse") {
        for (const MouseName& m : kMouseNames)
            if (same_name(name, m.name)) {
                b = {Binding::kKey, 0, m.key};
                why.clear();
                return true;
            }
        why = "'" + name + "' can't be bound: the mouse is the touch screen and its right button the motion sensor (free: "
              "Middle Back Forward WheelUp WheelDown)";
    } else {
        why = "'" + kind + "' isn't a kind of input (pad, key, mouse)";
    }
    return false;
}

// The comma key is written key:, (the menu binds it by its SDL name): a "key:" that a comma ends, with nothing but
// spaces before the next comma or the end, takes that comma as its name. So does "key:Keypad" (the keypad's ",").
std::vector<std::string> input_items(const std::string& value) {
    std::vector<std::string> items;
    for (size_t at = 0;;) {
        size_t comma = value.find(',', at);
        std::string item = value.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (comma != std::string::npos && (lower(trim(item)) == "key:" || lower(trim(item)) == "key:keypad")) {
            const size_t next = value.find(',', comma + 1);
            if (trim(value.substr(comma + 1, next == std::string::npos ? std::string::npos : next - comma - 1)).empty())
                item += ',', comma = next;
        }
        items.push_back(std::move(item));
        if (comma == std::string::npos) return items;
        at = comma + 1;
    }
}

void Remapper::look_up(const std::vector<Binding> (&controls)[kControlCount], KeyCode key_code, void* context) {
    static_assert(kControlCount <= 32);
    std::array<uint32_t, 32> pad_controls{};
    std::vector<KeyBinding> key_controls;
    for (unsigned c = 0; c < kControlCount; ++c) {
        const uint32_t target = 1u << c;
        for (const Binding& b : controls[c]) {
            if (b.kind == Binding::kPad) {
                for (uint32_t buttons = b.pad; buttons; buttons &= buttons - 1)
                    pad_controls[std::countr_zero(buttons)] |= target;
            } else if (b.kind == Binding::kKey && key_code) {
                const int code = key_code(b.key.c_str(), context);
                if (code < 0) continue;
                auto it = std::ranges::lower_bound(key_controls, code, {}, &KeyBinding::code);
                if (it != key_controls.end() && it->code == code) it->controls |= target;
                else key_controls.insert(it, {code, target});
            }
        }
    }
    pad_controls_ = pad_controls;
    key_controls_ = std::move(key_controls);
}

uint32_t Remapper::active_controls(const host::PadState& pad, const bool* keys, int key_count) const {
    uint32_t active = 0;
    // The left stick shares bits with the D-pad. Strip only the directions supplied by the stick.
    for (uint32_t buttons = pad.buttons & ~(pad.stick_buttons & kDpad); buttons; buttons &= buttons - 1)
        active |= pad_controls_[std::countr_zero(buttons)];
    if (keys)
        for (const KeyBinding& binding : key_controls_) {
            if (binding.code >= key_count) break;
            if (keys[binding.code]) active |= binding.controls;
        }
    return active;
}

bool Remapper::held(Control c, const host::PadState& pad, const bool* keys, int key_count) const {
    return c < kControlCount && (active_controls(pad, keys, key_count) & (1u << c)) != 0;
}

host::PadState Remapper::apply(const host::PadState& pad, const bool* keys, int key_count, bool circular,
                               float press) const {
    host::PadState out;
    out.motion = pad.motion;
    out.left_x = pad.left_x, out.left_y = pad.left_y;
    out.right_x = pad.right_x, out.right_y = pad.right_y;
    const uint32_t active = active_controls(pad, keys, key_count);
    constexpr uint32_t buttons_mask = (1u << (kCtlRStick + 1)) - 1;
    for (uint32_t buttons = active & (buttons_mask | (1u << kCtlRecentre)); buttons; buttons &= buttons - 1)
        out.buttons |= kHidBits[std::countr_zero(buttons)];
    // The mouse's buttons go on as they are (runtime/hid takes them off: the mouse is the touch screen).
    out.buttons |= pad.buttons & (host::kPadClick | host::kPadMouseRight | host::kPadMouseMiddle);
    const auto axis = [&](Control neg, Control pos, float& v) {
        const bool n = (active & (1u << neg)) != 0, p = (active & (1u << pos)) != 0;
        if (n != p) v = p ? 1.0f : -1.0f;
    };
    axis(kCtlMoveLeft, kCtlMoveRight, out.left_x);
    axis(kCtlMoveDown, kCtlMoveUp, out.left_y);
    axis(kCtlCameraLeft, kCtlCameraRight, out.right_x);
    axis(kCtlCameraDown, kCtlCameraUp, out.right_y);
    if (circular) {
        const auto limit = [](float& x, float& y) {
            const float squared = x * x + y * y;
            if (squared > 1.0f) {
                const float length = std::sqrt(squared);
                x /= length;
                y /= length;
            }
        };
        limit(out.left_x, out.left_y);
        limit(out.right_x, out.right_y);
    }
    // The left stick past half way counts as the D-pad (pad.hpp's convention, which runtime/hid keeps apart again).
    uint32_t stick = 0;
    if (out.left_y > press) stick |= host::kPadUp;
    if (out.left_y < -press) stick |= host::kPadDown;
    if (out.left_x < -press) stick |= host::kPadLeft;
    if (out.left_x > press) stick |= host::kPadRight;
    out.stick_buttons = stick & ~out.buttons;
    out.buttons |= out.stick_buttons;
    // ZL and ZR are buttons on a Switch controller: pulled all the way or not at all.
    out.left_trigger = (out.buttons & host::kPadLT) ? 1.0f : 0.0f;
    out.right_trigger = (out.buttons & host::kPadRT) ? 1.0f : 0.0f;
    return out;
}

}  // namespace nx::settings
