// The player's controls, remapped: each of the Switch controller's buttons
// (and the sticks' directions, for the keyboard) takes a list of inputs, pad buttons by an Xbox pad's names and
// keys by SDL's names. The settings file keeps them ([controls], settings.hpp) and the menu sets them by pressing
// them.
//
// Remapper turns the host's pad and keyboard into one PadState in the layout runtime/hid reads with by_position on
// (the pad's right face button is the Switch's A): what nx::hid's PadSource::pad gives the game. The mouse isn't
// bound here: it is the touch screen, its right button the six-axis sensor (runtime/hid).
//
// Pure: no window. Runtime code: no std::format (macOS 10.15).
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "qilin/host/pad.hpp"

namespace nx::settings {

enum Control : unsigned {
    kCtlA, kCtlB, kCtlX, kCtlY, kCtlL, kCtlR, kCtlZL, kCtlZR, kCtlPlus, kCtlMinus,
    kCtlUp, kCtlDown, kCtlLeft, kCtlRight, kCtlLStick, kCtlRStick,
    kCtlMoveUp, kCtlMoveDown, kCtlMoveLeft, kCtlMoveRight,          // the left stick, all the way
    kCtlCameraUp, kCtlCameraDown, kCtlCameraLeft, kCtlCameraRight,  // the right stick, all the way
    kCtlRecentre,  // the motion sensor faces ahead again (not a Switch button: runtime/hid's)
    kCtlSettings, kCtlScreenshot, kCtlFastForward,
    kCtlHideHud, kCtlVolumeDown, kCtlVolumeUp, kCtlMute,  // from kCtlSettings on, the program's own: nothing of them reaches the game's pad
    kControlCount
};
const char* control_name(Control c);   // as the file names it: "zl", "camera_left"
const char* control_label(Control c);  // as the menu shows it: "ZL", "Camera left (right stick)"
// Each space-separated search word must occur in the row's names or labels, ignoring letter case.
bool binding_filter_matches(std::string_view query, std::string_view row);
// The control the file names, or kControlCount.
Control control_by_name(const std::string& name);
// Whether a control is one of the controller's buttons (the stick pointer's toggle and touch can be one).
inline bool is_button(Control c) { return c <= kCtlRStick; }
// The PadButton bit runtime/hid reads (by position) as that Switch button; 0 for a stick direction. The recentre
// control's is kRecentreBit (nx::hid::kPadRecentre), beyond the host's buttons.
uint32_t hid_bit(Control c);
inline constexpr uint32_t kRecentreBit = 1u << 24;

// One input that presses a control.
struct Binding {
    enum Kind { kPad, kKey } kind = kPad;
    uint32_t pad = 0;  // kPad: a qilin::host::PadButton bit
    std::string key;   // kKey: the key's name, as SDL names keys ("X", "Space", "Left")
    bool operator==(const Binding&) const = default;
};
// Whether two bindings name the same pad button or keyboard key.
bool same_input(const Binding& a, const Binding& b);
// As the file writes it ("pad:A", "key:Space") and as the menu shows it ("Pad A", "Space").
std::string binding_text(const Binding& b);
std::string binding_label(const Binding& b);
// "pad:<button>" or "key:<name>"; false with `why` otherwise.
bool parse_binding(const std::string& text, Binding& b, std::string& why);
const char* pad_button_name(uint32_t bit);  // the file's name for a PadButton bit, or null
// Keys kept for the program: Escape and F1 (the menu), F3 (frame times), F9, F11 (full screen).
bool key_reserved(const std::string& name);

// A list of inputs as the file writes it, split at its commas ("key:," is the comma key).
std::vector<std::string> input_items(const std::string& value);

class Remapper {
public:
    // The bindings' keys looked up by `key_code` (Display::key_code: -1 for a key there isn't). Again after the
    // menu changes them.
    using KeyCode = int (*)(const char* name, void* context);
    void look_up(const std::vector<Binding> (&controls)[kControlCount], KeyCode key_code, void* context);
    // The game's pad from the host's: `pad` the controller's state (Display::pad_state), `keys` the keyboard by code
    // (Display::keys_down; null: none held). The left stick's own D-pad bits don't press D-pad bindings (the stick
    // stays a stick); key directions push the sticks all the way.
    qilin::host::PadState apply(const qilin::host::PadState& pad, const bool* keys, int key_count, bool circular = false,
                                float press = 0.5f) const;  // `press`: how far a stick counts as pushed that way
    // Whether a control is held now, by the same rules (the menu's test of a binding).
    bool held(Control c, const qilin::host::PadState& pad, const bool* keys, int key_count) const;
    // All that are held, a bit (1 << Control) each.
    uint32_t active_controls(const qilin::host::PadState& pad, const bool* keys, int key_count) const;

private:
    struct KeyBinding {
        int code;
        uint32_t controls;
    };
    std::array<uint32_t, 32> pad_controls_{};
    std::vector<KeyBinding> key_controls_;
};

}  // namespace nx::settings
