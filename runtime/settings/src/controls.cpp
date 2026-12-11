// The controls and their remapping (controls.hpp).
#include "nx/settings/controls.hpp"

#include <algorithm>
#include <cctype>

namespace nx::settings {
namespace host = qilin::host;

namespace {

constexpr const char* kControlNames[kControlCount] = {
    "a", "b", "x", "y", "l", "r", "zl", "zr", "plus", "minus",
    "up", "down", "left", "right", "lstick", "rstick",
    "move_up", "move_down", "move_left", "move_right",
    "camera_up", "camera_down", "camera_left", "camera_right", "recentre"};
constexpr const char* kControlLabels[kControlCount] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Left stick press", "Right stick press",
    "Move up (left stick)", "Move down (left stick)", "Move left (left stick)", "Move right (left stick)",
    "Camera up (right stick)", "Camera down (right stick)", "Camera left (right stick)", "Camera right (right stick)",
    "Recentre the motion sensor"};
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

}  // namespace

const char* control_name(Control c) { return c < kControlCount ? kControlNames[c] : "?"; }
const char* control_label(Control c) { return c < kControlCount ? kControlLabels[c] : "?"; }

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

std::string binding_text(const Binding& b) {
    if (b.kind == Binding::kKey) return "key:" + b.key;
    if (const char* n = pad_button_name(b.pad)) return std::string("pad:") + n;
    return "?";
}

std::string binding_label(const Binding& b) {
    if (b.kind == Binding::kKey) return b.key;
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
            if (lower(name) == lower(p.name)) {
                b = {Binding::kPad, p.bit, {}};
                return true;
            }
        why = "'" + name + "' isn't a pad button (Up Down Left Right A B X Y Start Back Guide LB RB LT RT L3 R3)";
        return false;
    }
    if (kind == "key") {
        if (name.empty()) {
            why = "key: needs a key's name";
            return false;
        }
        if (key_reserved(name)) {
            why = "key:" + name +
                  " is kept for the program (Escape and F1 open the settings menu, F3 the frame times, F11 is full screen)";
            return false;
        }
        b = {Binding::kKey, 0, name};
        return true;
    }
    if (kind == "mouse")
        why = "the mouse is the touch screen (and its right button the motion sensor): it can't be bound";
    else
        why = "'" + kind + "' isn't a kind of input (pad, key)";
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
    for (unsigned c = 0; c < kControlCount; ++c) {
        inputs_[c].clear();
        for (const Binding& b : controls[c])
            inputs_[c].push_back({b.kind, b.pad, b.kind == Binding::kKey && key_code ? key_code(b.key.c_str(), context) : -1});
    }
}

bool Remapper::held(Control c, const host::PadState& pad, const bool* keys, int key_count) const {
    if (c >= kControlCount) return false;
    // The left stick's directions are in `buttons` as the D-pad's bits too (pad.hpp): not here.
    const uint32_t buttons = pad.buttons & ~(pad.stick_buttons & kDpad);
    for (const Input& in : inputs_[c]) {
        if (in.kind == Binding::kPad ? (buttons & in.pad) != 0
                                     : keys && in.key >= 0 && in.key < key_count && keys[in.key])
            return true;
    }
    return false;
}

host::PadState Remapper::apply(const host::PadState& pad, const bool* keys, int key_count) const {
    host::PadState out;
    out.motion = pad.motion;
    out.left_x = pad.left_x, out.left_y = pad.left_y;
    out.right_x = pad.right_x, out.right_y = pad.right_y;
    for (unsigned c = 0; c <= kCtlRStick; ++c)
        if (held(Control(c), pad, keys, key_count)) out.buttons |= kHidBits[c];
    if (held(kCtlRecentre, pad, keys, key_count)) out.buttons |= kRecentreBit;
    // The mouse's buttons go on as they are (runtime/hid takes them off: the mouse is the touch screen).
    out.buttons |= pad.buttons & (host::kPadClick | host::kPadMouseRight | host::kPadMouseMiddle);
    const auto axis = [&](Control neg, Control pos, float& v) {
        const bool n = held(neg, pad, keys, key_count), p = held(pos, pad, keys, key_count);
        if (n != p) v = p ? 1.0f : -1.0f;
    };
    axis(kCtlMoveLeft, kCtlMoveRight, out.left_x);
    axis(kCtlMoveDown, kCtlMoveUp, out.left_y);
    axis(kCtlCameraLeft, kCtlCameraRight, out.right_x);
    axis(kCtlCameraDown, kCtlCameraUp, out.right_y);
    // The left stick past half way counts as the D-pad (pad.hpp's convention, which runtime/hid keeps apart again).
    constexpr float kHalf = 0.5f;
    uint32_t stick = 0;
    if (out.left_y > kHalf) stick |= host::kPadUp;
    if (out.left_y < -kHalf) stick |= host::kPadDown;
    if (out.left_x < -kHalf) stick |= host::kPadLeft;
    if (out.left_x > kHalf) stick |= host::kPadRight;
    out.stick_buttons = stick & ~out.buttons;
    out.buttons |= out.stick_buttons;
    // ZL and ZR are buttons on a Switch controller: pulled all the way or not at all.
    out.left_trigger = (out.buttons & host::kPadLT) ? 1.0f : 0.0f;
    out.right_trigger = (out.buttons & host::kPadRT) ? 1.0f : 0.0f;
    return out;
}

}  // namespace nx::settings
