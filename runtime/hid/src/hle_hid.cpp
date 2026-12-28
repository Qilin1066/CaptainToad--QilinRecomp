// The game's nn::hid imports: Npad, the touch screen, the six-axis sensors, the debug pad and the controller
// applet. (Vibration: hle_vibration.cpp.)
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <optional>
#include <vector>

#include <nx/guest_buffer.hpp>
#include <nx/runtime.h>

#include "state.hpp"

namespace nx::hid::detail {

namespace {

using qilin::host::PadState;

template <typename T>
T* guest(uint64_t a) { return reinterpret_cast<T*>(a); }
uint32_t id_at(uint64_t a) { return guest_buffer_fits(a, sizeof(uint32_t)) ? ld<uint32_t>(a) : ~0u; }

// ---- Npad --------------------------------------------------------------------------------------------------------

constexpr uint32_t kAllStyles = kStyleFullKey | kStyleHandheld | kStyleJoyDual | kStyleJoyLeft | kStyleJoyRight;

template <typename T, size_t Capacity>
struct SampleHistory {
    std::array<T, Capacity> entries{};
    size_t first = 0;
    size_t count = 0;

    void push_front(const T& entry) {
        first = first == 0 ? Capacity - 1 : first - 1;
        entries[first] = entry;
        if (count < Capacity) ++count;
    }

    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    void clear() { first = count = 0; }
    T& front() { return entries[first]; }
    const T& operator[](size_t index) const { return entries[(first + index) % Capacity]; }
};

struct Sample {
    NpadState state{};
    uint32_t style = 0;  // the style it was connected as (0: not connected)
};

struct Npad {
    NpadJoyAssignmentMode assignment = NpadJoyAssignmentMode::Dual;
    NpadJoyDeviceType single_device = NpadJoyDeviceType::Right;
    bool disconnected = false;  // DisconnectNpad: until a button is pressed
    uint32_t held_since = 0;    // (the buttons held as it was disconnected, and since: they are no new press)
    SampleHistory<Sample, kNpadStateCountMax> history;
    int64_t sampling = 0;
    uint64_t sampled_ns = 0;  // when the newest sample was taken (fresh_sample)
};

struct NpadGlobals {
    uint32_t supported_styles = kAllStyles;
    uint32_t supported_slots = (1u << kIdSlots) - 1;
    NpadJoyHoldType hold = NpadJoyHoldType::Vertical;
    std::array<Npad, kIdSlots> npads{};
    int64_t debug_sampling = 0;
};
NpadGlobals g_npad;
std::atomic<uint64_t> g_first_player_buttons{0};

uint32_t style_of_slot(int slot) {
    if (slot < 0 || slot >= kIdSlots) return 0;
    const uint32_t id = slot_id(slot);
    const int player = player_of_slot(slot);
    const Npad& n = g_npad.npads[size_t(slot)];
    if (player < 0 || (g_npad.supported_slots & (1u << slot)) == 0 || n.disconnected || !connected(player)) return 0;
    const uint32_t sup = g_npad.supported_styles;
    if (id == kNpadHandheld) return sup & kStyleHandheld;
    if (n.assignment == NpadJoyAssignmentMode::Single) {
        const uint32_t first = n.single_device == NpadJoyDeviceType::Left ? kStyleJoyLeft : kStyleJoyRight;
        const uint32_t second = first == kStyleJoyLeft ? kStyleJoyRight : kStyleJoyLeft;
        if (sup & first) return first;
        if (sup & second) return second;
    }
    for (uint32_t s : {kStyleFullKey, kStyleJoyDual, kStyleJoyRight, kStyleJoyLeft})
        if (sup & s) return s;
    return 0;
}

uint32_t attributes_for(uint32_t style) {
    switch (style) {
    case kStyleFullKey: return kNpadConnected;
    case kStyleHandheld: return kNpadConnected | kNpadWired | kNpadLeftConnected | kNpadLeftWired | kNpadRightConnected | kNpadRightWired;
    case kStyleJoyDual: return kNpadConnected | kNpadLeftConnected | kNpadRightConnected;
    case kStyleJoyLeft: return kNpadConnected | kNpadLeftConnected;
    case kStyleJoyRight: return kNpadConnected | kNpadRightConnected;
    default: return 0;
    }
}

// The game's assist mode, two sharing a pair: it takes single Joy-Con alone, player one's (L) sideways and player two's
// (R) upright, pointing at the screen, though the hold it sets says sideways for both.
bool pair_shared() {
    return g_npad.supported_styles == (kStyleJoyLeft | kStyleJoyRight) && g_npad.hold == NpadJoyHoldType::Horizontal;
}
NpadJoyHoldType hold_of(uint32_t style) {
    return style == kStyleJoyRight && pair_shared() ? NpadJoyHoldType::Vertical : g_npad.hold;
}

// Until one of its buttons is pressed anew: one still held (the press that closed the applet, say) brought it back at once.
void disconnect(int slot) {
    Npad& n = g_npad.npads[size_t(slot)];
    n.disconnected = true;
    n.held_since = poll_pad(player_of_slot(slot)).buttons;
}

// A new sample for an npad id: the controller as it is now. With `unless_same_within_ns`, none is made when the
// newest is younger than that and the controller reads the same (fresh_sample).
void sample(int slot, uint64_t unless_same_within_ns = 0) {
    Npad& n = g_npad.npads[size_t(slot)];
    const int player = player_of_slot(slot);
    PadState pad = poll_pad(player);
    n.held_since &= pad.buttons;
    if (n.disconnected && (pad.buttons & ~n.held_since)) n.disconnected = false;  // a button press connects it again
    Sample s;
    s.style = style_of_slot(slot);
    // Gone (its battery empty, say) while it rumbled: the game sends such a controller nothing more, and it rumbled on
    // with the last value as soon as it was back.
    if (!s.style && !n.history.empty() && n.history.front().style) stop_player_vibration(player);
    if (unless_same_within_ns && !n.history.empty() && n.history.front().style == s.style) {
        const uint64_t now = now_ns();
        if (now >= n.sampled_ns && now - n.sampled_ns < unless_same_within_ns && s.style) {
            const NpadInput input = map_pad(pad, s.style, hold_of(s.style), cfg().by_position, int32_t(cfg().stick_press * float(kStickMax)));
            const NpadState& newest = n.history.front().state;
            if (newest.buttons == input.buttons && std::memcmp(&newest.left, &input.left, sizeof newest.left) == 0 &&
                std::memcmp(&newest.right, &input.right, sizeof newest.right) == 0)
                return;
        }
    }
    n.sampled_ns = now_ns();
    s.state.sampling_number = ++n.sampling;
    if (s.style) {
        const NpadInput input = map_pad(pad, s.style, hold_of(s.style), cfg().by_position, int32_t(cfg().stick_press * float(kStickMax)));
        s.state.buttons = input.buttons;
        s.state.left = input.left;
        s.state.right = input.right;
        s.state.attributes = attributes_for(s.style);
    }
    n.history.push_front(s);
}

// A sample for a read of the npad's states: a new one when the newest is 4 ms old or more (the console samples
// every 5 ms, whatever is asked) or the controller changed, else the newest stands. A game reading several styles of one npad in a frame made
// as many samples, its sampling number running ahead and its history filling with copies of one moment.
// (A change of input is always a new sample: a press is never held back.)
void fresh_sample(int slot) { sample(slot, 4'000'000); }

// GetNpadStates(State* out, int count, const NpadIdType& id) -> int: newest first, up to the count asked for.
template <uint32_t Style>
void GetNpadStates(CPU& c) {
    const uint64_t out = c.x[0];
    const int count = std::min(int(c.x[1]), int(kNpadStateCountMax));
    const uint32_t id = id_at(c.x[2]);
    std::lock_guard lk(lock());
    const int slot = id_slot(id);
    if (count < 1 || slot < 0 || !guest_buffer_fits(out, uint64_t(count) * sizeof(NpadState))) {
        c.x[0] = 0;
        return;
    }
    fresh_sample(slot);
    const Npad& n = g_npad.npads[size_t(slot)];
    const int written = std::min(count, int(n.history.size()));
    for (int k = 0; k < written; ++k) {
        const Sample& entry = n.history[size_t(k)];
        if (entry.style == Style) {
            std::memcpy(guest<NpadState>(out) + k, &entry.state, sizeof(NpadState));
        } else {
            NpadState unavailable{};
            unavailable.sampling_number = entry.state.sampling_number;
            std::memcpy(guest<NpadState>(out) + k, &unavailable, sizeof(NpadState));
        }
    }
    const Sample& newest = n.history[0];
    if (player_of_slot(slot) == 0 && (newest.style == Style || newest.style == 0))
        g_first_player_buttons.store(newest.state.buttons, std::memory_order_relaxed);
    c.x[0] = uint64_t(written);
}

void nothing(CPU& c) { c.x[0] = 0; }

// The players the game wants: its two-player mode takes single Joy-Con only (no Pro Controller, no pair, not on
// the console) with each player's npad assigned single; otherwise one.
int players_wanted() {
    if (g_npad.supported_styles & (kStyleFullKey | kStyleHandheld | kStyleJoyDual)) return 1;
    int n = 0;
    for (int s = 0; s < 8; ++s)
        if (g_npad.npads[size_t(s)].assignment == NpadJoyAssignmentMode::Single) ++n;
    return std::max(n, 1);
}
void styles_or_assignment_changed() {
    // What the game asks for says which of its modes it plays (one, two sharing a pair of Joy-Con, two): worth a line.
    std::array<char, 9> singles{};
    for (size_t s = 0; s < 8; ++s)
        singles[s] = g_npad.npads[s].assignment != NpadJoyAssignmentMode::Single                 ? '-'
                     : g_npad.npads[s].single_device == NpadJoyDeviceType::Left ? 'L'
                                                                                : 'R';
    static uint32_t said_styles = ~0u;
    static std::array<char, 9> said_singles{};
    if (g_npad.supported_styles != said_styles || singles != said_singles) {
        said_styles = g_npad.supported_styles, said_singles = singles;
        nx::log("hid: the game takes styles %#x, single Joy-Con %s, %d player(s)", said_styles, singles.data(), players_wanted());
    }
    set_console_allowed((g_npad.supported_styles & kStyleHandheld) != 0);
    set_wanted(players_wanted());
}

void SetSupportedNpadStyleSet(CPU& c) {
    std::lock_guard lk(lock());
    g_npad.supported_styles = uint32_t(c.x[0]);
    styles_or_assignment_changed();
}
void GetSupportedNpadStyleSet(CPU& c) {
    std::lock_guard lk(lock());
    c.x[0] = g_npad.supported_styles;
}
void SetSupportedNpadIdType(CPU& c) {  // (const NpadIdType* ids, size_t count)
    std::lock_guard lk(lock());
    const uint64_t ids = c.x[0];
    const uint64_t count = ids ? std::min<uint64_t>(c.x[1], 16) : 0;
    if (!guest_buffer_fits(ids, count * sizeof(uint32_t))) return;
    g_npad.supported_slots = count ? 0 : (1u << kIdSlots) - 1;
    for (uint64_t k = 0; k < count; ++k) {
        const int slot = id_slot(ld<uint32_t>(ids + 4 * k));
        if (slot >= 0) g_npad.supported_slots |= 1u << slot;
    }
}
void SetNpadJoyHoldType(CPU& c) {
    std::lock_guard lk(lock());
    g_npad.hold = uint32_t(c.x[0]) == 1 ? NpadJoyHoldType::Horizontal : NpadJoyHoldType::Vertical;
}
void GetNpadStyleSet(CPU& c) {  // (const NpadIdType&) -> NpadStyleSet
    std::lock_guard lk(lock());
    c.x[0] = style_of_slot(id_slot(id_at(c.x[0])));
}
void GetNpadJoyAssignment(CPU& c) {
    std::lock_guard lk(lock());
    const int slot = id_slot(id_at(c.x[0]));
    c.x[0] = slot < 0 ? 0 : uint32_t(g_npad.npads[size_t(slot)].assignment);
}
void set_assignment(uint64_t id_ref, NpadJoyAssignmentMode mode, NpadJoyDeviceType device) {
    const int slot = id_slot(id_at(id_ref));
    if (slot < 0) return;
    g_npad.npads[size_t(slot)].assignment = mode;
    g_npad.npads[size_t(slot)].single_device = device;
    styles_or_assignment_changed();
}
void SetNpadJoyAssignmentModeDual(CPU& c) {
    std::lock_guard lk(lock());
    set_assignment(c.x[0], NpadJoyAssignmentMode::Dual, NpadJoyDeviceType::Right);
}
void SetNpadJoyAssignmentModeSingle(CPU& c) {
    // A pair split: its left Joy-Con stays and its right one moves on, so the first npad holds a left one and the
    // next a right one (the way the game's two-player mode expects them, kp::assignControllerPorts).
    std::lock_guard lk(lock());
    const bool first = id_at(c.x[0]) == kNpadNo1;
    set_assignment(c.x[0], NpadJoyAssignmentMode::Single, first ? NpadJoyDeviceType::Left : NpadJoyDeviceType::Right);
}
void SetNpadJoyAssignmentModeSingleDevice(CPU& c) {  // (const NpadIdType&, NpadJoyDeviceType)
    std::lock_guard lk(lock());
    set_assignment(c.x[0], NpadJoyAssignmentMode::Single,
                   uint32_t(c.x[1]) == 0 ? NpadJoyDeviceType::Left : NpadJoyDeviceType::Right);
}
void MergeSingleJoyAsDualJoy(CPU& c) {  // (const NpadIdType& a, const NpadIdType& b) -> Result
    std::lock_guard lk(lock());
    const int a = id_slot(id_at(c.x[0])), b = id_slot(id_at(c.x[1]));
    if (a >= 0) g_npad.npads[size_t(a)].assignment = NpadJoyAssignmentMode::Dual;
    if (b >= 0 && b != a) disconnect(b), stop_player_vibration(player_of_slot(b));
    styles_or_assignment_changed();
    c.x[0] = kResultSuccess;
}
void SwapNpadAssignment(CPU& c) {  // (const NpadIdType&, const NpadIdType&)
    std::lock_guard lk(lock());
    const int a = id_slot(id_at(c.x[0])), b = id_slot(id_at(c.x[1]));
    if (a >= 0 && b >= 0 && a != b) {
        stop_player_vibration(player_of_slot(a));
        stop_player_vibration(player_of_slot(b));
        if (player_of_slot(a) == 0 || player_of_slot(b) == 0)
            g_first_player_buttons.store(0, std::memory_order_relaxed);
        g_npad.npads[size_t(a)].history.clear();
        g_npad.npads[size_t(b)].history.clear();
        swap_slots(a, b);
    }
    c.x[0] = kResultSuccess;
}
void DisconnectNpad(CPU& c) {
    std::lock_guard lk(lock());
    const int slot = id_slot(id_at(c.x[0]));
    if (slot >= 0) {
        disconnect(slot);
        stop_player_vibration(player_of_slot(slot));
    }
    if (player_of_slot(slot) == 0) g_first_player_buttons.store(0, std::memory_order_relaxed);
}

constexpr uint32_t rgb(uint32_t v) {  // 0xRRGGBB to Color4u8 (R, G, B, A in memory order)
    return (v >> 16 & 0xff) | (v & 0xff00) | (v & 0xff) << 16 | 0xff000000u;
}
void GetNpadControllerColor(CPU& c) {  // (NpadControllerColor* left, NpadControllerColor* right, const NpadIdType&)
    std::lock_guard lk(lock());
    const uint32_t style = style_of_slot(id_slot(id_at(c.x[2])));
    if (!style) {
        c.x[0] = kResultNpadNotConnected;
        return;
    }
    NpadControllerColor left{rgb(0x0AB9E6), rgb(0x001E1E)}, right{rgb(0xFF3C28), rgb(0x1E0A0A)};
    if (style == kStyleFullKey) left = right = {rgb(0x2D2D2D), rgb(0xE6E6E6)};
    if (guest_buffer_fits(c.x[0], sizeof left)) std::memcpy(guest<void>(c.x[0]), &left, sizeof left);
    if (guest_buffer_fits(c.x[1], sizeof right)) std::memcpy(guest<void>(c.x[1]), &right, sizeof right);
    c.x[0] = kResultSuccess;
}

void GetDebugPadState(CPU& c) {  // (DebugPadState*): there's none
    std::lock_guard lk(lock());
    if (guest_buffer_fits(c.x[0], sizeof(DebugPadState))) {
        DebugPadState s{};
        s.sampling_number = ++g_npad.debug_sampling;
        std::memcpy(guest<void>(c.x[0]), &s, sizeof s);
    }
}

void ControllerSupportArgSetDefault(CPU& c) {  // ControllerSupportArg::SetDefault(this)
    const uint64_t arg = c.x[0];
    if (!guest_buffer_fits(arg, kControllerSupportArgSize)) return;
    std::memset(guest<void>(arg), 0, kControllerSupportArgSize);
    const uint8_t head[5] = {0, 4, 1, 1, 1};  // players min 0, max 4; take over, left justify, permit dual
    std::memcpy(guest<void>(arg), head, sizeof head);
}

// The controller applet: the players' controllers are already there, so it returns at once with them. Fewer than
// the game's least (its two-player mode asks for exactly 2) and it's as if the player cancelled it: the game goes
// back to one player. (ControllerSupportArg: players min, max, take over, left justify, permit pair, single mode.)
// In single mode the console's applet ignores the player counts and keeps one controller, player one's (on the
// console in handheld if it is allowed); every other controller is disconnected until it is pressed again.
// The game disconnects both controllers as it starts sharing (SharedPlayDirector::setEnableSharedPlay) and has the
// applet ask for a press on each; here nothing asks, so as many as it needs are connected again, player one's first.
void ShowControllerSupport(CPU& c) {  // (ControllerSupportResultInfo*, const ControllerSupportArg&) -> Result
    std::lock_guard lk(lock());
    const bool specified = guest_buffer_fits(c.x[1], 6);
    const bool single = specified && ld<uint8_t>(c.x[1] + 5) != 0;
    int min = specified ? int(ld<int8_t>(c.x[1])) : 0;
    int max = specified ? int(ld<int8_t>(c.x[1] + 1)) : 4;
    if (single) min = max = 1;
    max = std::clamp(max, 1, 4);
    min = std::clamp(min, 0, max);
    set_wanted(single ? 1 : std::max(players_wanted(), min));  // (the keyboard split counts)
    int there = 0;
    for (int player = 0; player < kPlayers; ++player) there += style_of_slot(slot_of_player(player)) != 0;
    for (int player = 0; player < kPlayers && there < min; ++player) {
        const int slot = slot_of_player(player);
        if (slot < 0 || !g_npad.npads[size_t(slot)].disconnected) continue;
        g_npad.npads[size_t(slot)].disconnected = false;
        if (style_of_slot(slot)) ++there;
        else g_npad.npads[size_t(slot)].disconnected = true;  // (no controller there)
    }
    // Two or more play from No1 on, off the console the applet's time allows.
    for (int slot = 0; slot < min && min >= 2; ++slot) g_npad.npads[size_t(slot)].disconnected = false;
    int count = 0;
    int kept = -1;
    uint32_t selected = kNpadNo1;
    for (int player = 0; player < kPlayers && count < max; ++player) {
        const int slot = slot_of_player(player);
        if (!style_of_slot(slot)) continue;
        if (count++ == 0) selected = slot_id(slot), kept = slot;
    }
    if (count < min) {
        nx::log("hid: controller support: %d player(s) wanted, %d there: cancelled", min, count);
        set_wanted(players_wanted());
        c.x[0] = kResultControllerSupportCanceled;
        return;
    }
    if (single) {
        for (int slot = 0; slot < kIdSlots; ++slot) {
            if (slot == kept || !style_of_slot(slot)) continue;
            disconnect(slot);
            stop_player_vibration(player_of_slot(slot));
        }
    }
    if (guest_buffer_fits(c.x[0], sizeof(ControllerSupportResultInfo))) {
        ControllerSupportResultInfo r{};
        r.player_count = int8_t(count);
        r.selected_id = selected;
        std::memcpy(guest<void>(c.x[0]), &r, sizeof r);
    }
    nx::log("hid: controller support: %d player(s)%s%s", count, single ? " (single mode)" : "",
            split_on() ? " (the keyboard is player one)" : "");
    c.x[0] = kResultSuccess;
}

// ---- Touch screen ------------------------------------------------------------------------------------------------

enum class TouchInput { None, Finger, Stick, Mouse };

struct Touch {
    int64_t sampling = 0;
    TouchInput input = TouchInput::None;
    uint64_t last_ns = 0;
};
Touch g_touch;

bool accepts_touch(TouchInput input, float x, float y) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    int32_t px, py;
    return g_touch.input == input || touch_point(x, y, px, py);
}

// Where the touch screen is touched now, in screen units.
TouchInput touching(float& x, float& y) {
    PadSource* src = source();
    if (src && !src->focused()) return TouchInput::None;
    if (src && src->touch(x, y) && accepts_touch(TouchInput::Finger, x, y))
        return TouchInput::Finger;
    poll_pad(0);  // the stick pointer's button
    const Pointer& p = pointer();
    if (p.on && p.touching && cfg().handheld) {
        x = p.x;
        y = p.y;
        return TouchInput::Stick;
    }
    bool left = false, right = false;
    if (src && src->mouse(x, y, left, right) && left && accepts_touch(TouchInput::Mouse, x, y))
        return TouchInput::Mouse;
    return TouchInput::None;
}

void GetTouchScreenState1(CPU& c) {  // GetTouchScreenState<1>(TouchScreenState<1>*)
    std::lock_guard lk(lock());
    if (!guest_buffer_fits(c.x[0], sizeof(TouchScreenState<1>))) return;
    TouchScreenState<1> s{};
    s.sampling_number = ++g_touch.sampling;
    const uint64_t now = now_ns();
    float x, y;
    const TouchInput input = touching(x, y);
    if (input != TouchInput::None) {
        TouchState& t = s.touches[0];
        touch_point(x, y, t.x, t.y);
        const bool continuing = g_touch.input == input;
        t.delta_time = continuing ? int64_t(now - g_touch.last_ns) : 0;
        t.attributes = continuing ? 0u : uint32_t(kTouchStart);
        t.finger_id = 0;
        t.diameter_x = t.diameter_y = 15;
        s.count = 1;
    }
    g_touch.input = input;
    g_touch.last_ns = now;
    std::memcpy(guest<void>(c.x[0]), &s, sizeof s);
}

// ---- Six-axis sensors --------------------------------------------------------------------------------------------

struct Motion {
    MotionFusion fusion;
    GyroRest rest;
    SampleHistory<SixAxisSensorState, kSixAxisStateCountMax> history;
    std::vector<qilin::host::MotionReading> readings;
    int host = -1;
    int64_t sampling = 0;
    std::optional<uint64_t> last_reading_ns;  // the host's clock, for its readings' intervals
    uint32_t device = 0;
    uint64_t last_push_ns = 0;     // ours
    bool mouse_held = false;
    float mouse_x = 0, mouse_y = 0;
    bool real = false;  // the last samples were a controller's own readings
    GyroscopeZeroDriftMode drift = GyroscopeZeroDriftMode::Standard;
};
std::array<Motion, kPlayers> g_motion;
int64_t g_seven_sampling = 0;
uint64_t g_seven_start = 0;  // the game's tick its timestamps are counted from
bool g_own_motion = false;  // motion_of_this_device

// How the player turns the aim by hand now, in turns a second.
struct Aim {
    float yaw = 0, pitch = 0;
};

// `aim`: turned by hand on top of the sample. `style`: the player's npad style. A single Joy-Con held sideways gets its samples in its own frame
// (sideways_joycon): the host's are a sideways pad's, and the game turns them back by the hold itself.
void push(Motion& m, const MotionSample& raw, const Aim& aim, float dt, bool real_accel, bool attached, uint32_t style) {
    const bool sideways = hold_of(style) == NpadJoyHoldType::Horizontal && (style == kStyleJoyLeft || style == kStyleJoyRight);
    const MotionSample s = sideways ? sideways_joycon(raw, style == kStyleJoyRight) : raw;
    m.fusion.update(s, dt, real_accel);
    Float3 angular = s.angular_velocity;
    if (aim.yaw != 0 || aim.pitch != 0) {
        MotionSample side;
        side.angular_velocity = {1, 0, 0};
        if (sideways) side = sideways_joycon(side, style == kStyleJoyRight);
        const Float3 about = side.angular_velocity;
        const float pitch = m.fusion.aim(aim.yaw * dt, aim.pitch * dt, about) / dt;  // (less at its end)
        const Float3 down = m.fusion.gravity();
        angular = m.fusion.pitched(angular);
        angular.x += about.x * pitch - down.x * aim.yaw;
        angular.y += about.y * pitch - down.y * aim.yaw;
        angular.z += about.z * pitch - down.z * aim.yaw;
    } else {
        angular = m.fusion.pitched(angular);
    }
    SixAxisSensorState st{};
    st.delta_time_ns = std::llround(double(dt) * 1e9);
    st.sampling_number = ++m.sampling;
    st.acceleration = real_accel ? m.fusion.pitched(s.acceleration) : m.fusion.gravity();
    st.angular_velocity = angular;
    st.angle = m.fusion.angle();
    m.fusion.direction(st.direction);
    st.attributes = attached ? 1u : 0u;
    m.history.push_front(st);
}

// The stick (one Joy-Con's own, or the stick pointer's) and the mouse, together, over the `dt` seconds since the last.
Aim aim_by_hand(Motion& m, int player, uint32_t style, const qilin::host::PadState& pad, bool sensors, bool focused, float dt) {
    Aim aim;
    if (!sensors && cfg().stick_motion && (style == kStyleJoyLeft || style == kStyleJoyRight)) {
        // One Joy-Con sideways has one stick (the host's left): the right one turns the sensor, as if pointing.
        aim.yaw = -pad.right_x * cfg().stick_motion_turns;
        aim.pitch = pad.right_y * cfg().stick_motion_turns;
    }
    // (The mouse is player one's, but in the assist mode player two's, who has the cursor.)
    bool held = false;
    if (focused && player == (pair_shared() ? 1 : 0)) {
        if (const Pointer& p = pointer(); player == 0 && p.on && !cfg().handheld) aim.yaw += p.turn_z, aim.pitch += p.turn_x;
        PadSource* src = source();
        float x, y;
        bool left = false, right = false;
        if (cfg().mouse_gyro && src && src->mouse(x, y, left, right) && right && std::isfinite(x) && std::isfinite(y)) {
            if (m.mouse_held) {
                const Float3 by = from_mouse(x - m.mouse_x, y - m.mouse_y, dt, cfg().mouse_gyro_turns).angular_velocity;
                aim.yaw += by.z, aim.pitch += by.x;
            }
            held = true;
            m.mouse_x = x, m.mouse_y = y;
        }
    }
    m.mouse_held = held;
    return aim;
}

// New samples for a player: the controller's readings, or one at rest (no motion sensors), and what the mouse and the
// sticks turn it by on top.
void update_motion(int player) {
    Motion& m = g_motion[size_t(player)];
    PadSource* src = source();
    const uint64_t now = now_ns();
    const int host = host_of(player);
    if (m.host != host) {
        m.host = host;
        m.last_reading_ns.reset();
        m.mouse_held = false;
    }
    auto& readings = m.readings;
    if (src && host >= 0) src->drain_motion(host, readings);
    else readings.clear();
    const bool focused = !src || src->focused();
    if (!cfg().motion || !focused) readings.clear();
    const qilin::host::PadState pad = poll_pad(player);
    const bool sensors = src && cfg().motion && host >= 0 && pad.motion;
    const uint64_t since = m.last_push_ns ? now - m.last_push_ns : 5'000'000;
    const float passed = std::clamp(float(double(since) * 1e-9), 0.001f, 0.1f);
    const uint32_t style = style_of_slot(slot_of_player(player));
    if (!readings.empty()) {
        const bool attached = connected(player);
        std::optional<Aim> aim;  // what the hand turned since the last samples, in equal parts on these
        bool sampled = false;
        const auto finite = [](const float (&axis)[3]) {
            return std::ranges::all_of(axis, [](float value) { return std::isfinite(value); });
        };
        for (const auto& r : readings) {
            if (!finite(r.accel) || !finite(r.gyro)) continue;
            if (r.device && r.device != m.device) {
                m.device = r.device;
                m.last_reading_ns.reset();
                m.fusion.reset();
                m.rest.reset();
                m.history.clear();
            }
            if (m.last_reading_ns && r.ns <= *m.last_reading_ns) continue;
            const float dt = m.last_reading_ns ? float(double(r.ns - *m.last_reading_ns) * 1e-9) : 0.005f;
            m.last_reading_ns = r.ns;
            const float step = std::clamp(dt, 0.0005f, 0.1f);
            const MotionSample raw = from_host(r);
            if (!aim) {
                aim = Aim{};
                if (m.last_push_ns && since >= 4'000'000) aim = aim_by_hand(m, player, style, pad, true, focused, passed);
                const float part = passed / float(readings.size());
                aim->yaw *= part, aim->pitch *= part;
            }
            push(m, m.drift == GyroscopeZeroDriftMode::Loose ? raw : m.rest.correct(raw, step), {aim->yaw / step, aim->pitch / step}, step, true, attached, style);
            sampled = true;
        }
        if (sampled) {
            m.real = true;
            m.last_push_ns = now;
            return;
        }
    }
    if (sensors && !m.last_push_ns) {
        m.last_push_ns = now;
        return;
    }
    if (!sensors) m.last_reading_ns.reset();
    if (sensors && since < 50'000'000) return;  // the controller's next readings are on their way
    if (since < 4'000'000) return;              // already sampled this frame (both Joy-Con's handles)
    m.last_push_ns = now;
    m.real = sensors;  // (a controller's readings late: still its own orientation)
    push(m, MotionSample{}, aim_by_hand(m, player, style, pad, sensors, focused, passed), passed, false, connected(player), style);
}

int handle_player(uint64_t handle_ref) {
    if (!guest_buffer_fits(handle_ref, sizeof(uint32_t))) return -1;
    const DeviceHandle h = unpack(ld<uint32_t>(handle_ref));
    const int player = player_of_slot(h.player);
    return player >= 0 && player < kPlayers ? player : -1;
}

// A style's six-axis sensors: one in a Pro Controller or a single Joy-Con (device 0 left, 1 right), one in each
// Joy-Con of a pair.
int sensors(uint32_t style, uint8_t dev[2]) {
    dev[0] = style == kStyleJoyRight ? 1 : 0;
    dev[1] = 1;
    return style == kStyleJoyDual || style == kStyleHandheld ? 2 : 1;
}

// (SixAxisSensorHandle* out, int count, const NpadIdType&, NpadStyleSet) -> int
void GetSixAxisSensorHandles(CPU& c) {
    const uint64_t out = c.x[0];
    const int count = int(c.x[1]);
    const int slot = id_slot(id_at(c.x[2]));
    const uint32_t style = uint32_t(c.x[3]);
    const uint8_t index = style_index(style);
    uint8_t dev[2];
    const int n = std::min(count, sensors(style, dev));
    if (!index || n < 1 || slot < 0 || !guest_buffer_fits(out, uint64_t(n) * sizeof(uint32_t))) {
        c.x[0] = 0;
        return;
    }
    for (int k = 0; k < n; ++k) st<uint32_t>(out + 4 * uint64_t(k), pack({index, uint8_t(slot), dev[k], 0}));
    c.x[0] = uint64_t(n);
}

// (SixAxisSensorState* out, int count, const SixAxisSensorHandle&) -> int
void GetSixAxisSensorStates(CPU& c) {
    const uint64_t out = c.x[0];
    const int count = std::min(int(c.x[1]), int(kSixAxisStateCountMax));
    std::lock_guard lk(lock());
    const int player = handle_player(c.x[2]);
    if (count < 1 || player < 0 || !guest_buffer_fits(out, uint64_t(count) * sizeof(SixAxisSensorState))) {
        c.x[0] = 0;
        return;
    }
    update_motion(player);
    const Motion& m = g_motion[size_t(player)];
    const int n = std::min(count, int(m.history.size()));
    for (int k = 0; k < n; ++k) std::memcpy(guest<SixAxisSensorState>(out) + k, &m.history[size_t(k)], sizeof(SixAxisSensorState));
    c.x[0] = uint64_t(n);
}

void IsSixAxisSensorAtRest(CPU& c) {
    std::lock_guard lk(lock());
    const int player = handle_player(c.x[0]);
    bool rest = true;
    if (player >= 0) update_motion(player);  // (asked by itself, it answered from the last reading of the states for good)
    if (player >= 0 && !g_motion[size_t(player)].history.empty()) {
        const Float3 w = g_motion[size_t(player)].history[0].angular_velocity;
        rest = std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z) < 0.01f;
    }
    c.x[0] = rest;
}

void GetGyroscopeZeroDriftMode(CPU& c) {
    std::lock_guard lk(lock());
    const int player = handle_player(c.x[0]);
    c.x[0] = uint32_t(player >= 0 ? g_motion[size_t(player)].drift : GyroscopeZeroDriftMode::Standard);
}
void SetGyroscopeZeroDriftMode(CPU& c) {  // (const SixAxisSensorHandle&, const GyroscopeZeroDriftMode&)
    std::lock_guard lk(lock());
    const int player = handle_player(c.x[0]);
    if (player >= 0 && guest_buffer_fits(c.x[1], sizeof(uint32_t)))
        g_motion[size_t(player)].drift = GyroscopeZeroDriftMode(ld<uint32_t>(c.x[1]) % 3);
}

// The console's own seven-six-axis sensor (VR's goggles: where the head looks): the first player's motion. Its timestamps
// count from its start, or the last reset, on the game's own clock: vr::sixaxis::GetStateCandidate turns the head on by
// the time since a sample, the tick now less the tick it started at less the timestamp. With the host's clock in it that
// was the time since the computer started, backwards, and the view spun with the smallest movement.
void RestartSevenSixAxisSensorTimestamp(CPU& c) {
    std::lock_guard lk(lock());
    g_seven_start = system_tick();
    c.x[0] = 0;
}
void GetSevenSixAxisSensorStates(CPU& c) {  // (SevenSixAxisSensorState* out, int count) -> int
    if (int(c.x[1]) < 1 || !guest_buffer_fits(c.x[0], sizeof(SevenSixAxisSensorState))) {
        c.x[0] = 0;
        return;
    }
    std::lock_guard lk(lock());
    update_motion(0);
    const Motion& m = g_motion[0];
    SevenSixAxisSensorState s{};
    s.timestamp = int64_t((system_tick() - g_seven_start) * 625 / 12);  // 19.2 MHz to ns
    s.sampling_number = ++g_seven_sampling;
    const std::array<float, 4> q = m.fusion.quaternion();  // w x y z
    float w = q[0], x = q[1], y = q[2], z = q[3];
    Float3 a = m.fusion.gravity(), turn = m.history.empty() ? Float3{0, 0, 0} : m.history[0].angular_velocity;
    if (!g_own_motion) {
        // A controller lying level: a head held upright, so the console's top points where the controller's face does.
        constexpr float k = 0.70710678f;  // a quarter turn about x, first
        const float w0 = w, x0 = x, y0 = y, z0 = z;
        w = k * (w0 - x0), x = k * (x0 + w0), y = k * (y0 + z0), z = k * (z0 - y0);
        const auto stood = [](Float3 v) { return Float3{v.x, v.z, -v.y}; };
        a = stood(a), turn = stood(turn);
    }
    s.quaternion[0] = x, s.quaternion[1] = y, s.quaternion[2] = z, s.quaternion[3] = w;
    s.acceleration = a, s.angular_velocity = turn;
    std::memcpy(guest<void>(c.x[0]), &s, sizeof s);
    c.x[0] = 1;
}
void IsSevenSixAxisSensorAtRest(CPU& c) {
    std::lock_guard lk(lock());
    update_motion(0);
    const Motion& m = g_motion[0];
    const Float3 w = m.history.empty() ? Float3{0, 0, 0} : m.history[0].angular_velocity;
    c.x[0] = std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z) < 0.01f;
}

}  // namespace

bool npad_available(int slot) { return style_of_slot(slot) != 0; }
uint32_t npad_style(int slot) { return style_of_slot(slot); }

void recentre(int player) {
    if (player < 0 || player >= kPlayers) return;
    Motion& m = g_motion[size_t(player)];
    m.fusion.recentre(!m.real);
    if (!m.history.empty()) {  // the newest sample says so at once
        SixAxisSensorState& st = m.history.front();
        st.angle = m.fusion.angle();
        m.fusion.direction(st.direction);
    }
}

void reset_npad() {
    g_npad = NpadGlobals{};
    g_first_player_buttons.store(0, std::memory_order_relaxed);
    g_touch = Touch{};
}

void clear_npad_history() {
    for (auto& npad : g_npad.npads) npad.history.clear();
    g_first_player_buttons.store(0, std::memory_order_relaxed);
}

void clear_touch_contact() {
    g_touch.input = TouchInput::None;
    g_touch.last_ns = 0;
}

void reset_motion() {
    for (Motion& m : g_motion) m = Motion{};
    g_seven_sampling = 0;
    g_seven_start = 0;
}

void reset_motion_inputs() {
    for (Motion& m : g_motion) {
        m.last_reading_ns.reset();
        m.mouse_held = false;
    }
}

}  // namespace nx::hid::detail

namespace nx {

bool hid::assisted() {
    std::lock_guard lk(hid::detail::lock());
    return hid::detail::pair_shared();
}

void hid::motion_of_this_device(bool own) {
    std::lock_guard lk(hid::detail::lock());
    hid::detail::g_own_motion = own;
}

uint64_t hid_buttons() { return hid::detail::g_first_player_buttons.load(std::memory_order_relaxed); }

using namespace hid::detail;

NX_HLE("_ZN2nn3hid14InitializeNpadEv", nothing);
NX_HLE("_ZN2nn3hid18InitializeDebugPadEv", nothing);
NX_HLE("_ZN2nn3hid21InitializeTouchScreenEv", nothing);
NX_HLE("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", SetSupportedNpadStyleSet);
NX_HLE("_ZN2nn3hid24GetSupportedNpadStyleSetEv", GetSupportedNpadStyleSet);
NX_HLE("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", SetSupportedNpadIdType);
NX_HLE("_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", SetNpadJoyHoldType);
NX_HLE("_ZN2nn3hid15GetNpadStyleSetERKj", GetNpadStyleSet);
NX_HLE("_ZN2nn3hid20GetNpadJoyAssignmentERKj", GetNpadJoyAssignment);
NX_HLE("_ZN2nn3hid28SetNpadJoyAssignmentModeDualERKj", SetNpadJoyAssignmentModeDual);
NX_HLE("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj", SetNpadJoyAssignmentModeSingle);
NX_HLE("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKjNS0_17NpadJoyDeviceTypeE", SetNpadJoyAssignmentModeSingleDevice);
NX_HLE("_ZN2nn3hid23MergeSingleJoyAsDualJoyERKjS2_", MergeSingleJoyAsDualJoy);
NX_HLE("_ZN2nn3hid18SwapNpadAssignmentERKjS2_", SwapNpadAssignment);
NX_HLE("_ZN2nn3hid14DisconnectNpadERKj", DisconnectNpad);
NX_HLE("_ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorES2_RKj", GetNpadControllerColor);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", GetNpadStates<hid::kStyleFullKey>);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", GetNpadStates<hid::kStyleHandheld>);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", GetNpadStates<hid::kStyleJoyDual>);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", GetNpadStates<hid::kStyleJoyLeft>);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", GetNpadStates<hid::kStyleJoyRight>);
NX_HLE("_ZN2nn3hid16GetDebugPadStateEPNS0_13DebugPadStateE", GetDebugPadState);
NX_HLE("_ZN2nn3hid20ControllerSupportArg10SetDefaultEv", ControllerSupportArgSetDefault);
NX_HLE("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE", ShowControllerSupport);
NX_HLE("_ZN2nn3hid19GetTouchScreenStateILm1EEEvPNS0_16TouchScreenStateIXT_EEE", GetTouchScreenState1);
NX_HLE("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", GetSixAxisSensorHandles);
NX_HLE("_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", nothing);
NX_HLE("_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", nothing);
NX_HLE("_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", GetSixAxisSensorStates);
NX_HLE("_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE", IsSixAxisSensorAtRest);
NX_HLE("_ZN2nn3hid25GetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleE", GetGyroscopeZeroDriftMode);
NX_HLE("_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE", SetGyroscopeZeroDriftMode);
NX_HLE("_ZN2nn3hid28InitializeSevenSixAxisSensorEPvm", nothing);
NX_HLE("_ZN2nn3hid23StartSevenSixAxisSensorEv", RestartSevenSixAxisSensorTimestamp);
NX_HLE("_ZN2nn3hid22StopSevenSixAxisSensorEv", nothing);
NX_HLE("_ZN2nn3hid32ResetSevenSixAxisSensorTimestampEv", RestartSevenSixAxisSensorTimestamp);
NX_HLE("_ZN2nn3hid27GetSevenSixAxisSensorStatesEPNS0_23SevenSixAxisSensorStateEi", GetSevenSixAxisSensorStates);
NX_HLE("_ZN2nn3hid26IsSevenSixAxisSensorAtRestEv", IsSevenSixAxisSensorAtRest);

}  // namespace nx
