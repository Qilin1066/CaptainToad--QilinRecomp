#include "state.hpp"

#include <algorithm>
#include <cmath>

namespace nx::hid {

namespace detail {

namespace {
// Handheld: the console is the first player and No1 on are the others; docked: No1 on are the players.
std::array<int, kIdSlots> slots_for(bool handheld) {
    std::array<int, kIdSlots> a;
    a.fill(-1);
    for (int s = 0; s < 8; ++s) a[size_t(s)] = handheld ? (s + 1 < kPlayers ? s + 1 : -1) : s;
    if (handheld) a[8] = 0;
    return a;
}

PadSource* g_source = nullptr;
Config g_config;
bool g_console_allowed = true;  // the game allows the Handheld style
int g_wanted = 1;
std::array<int, kIdSlots> g_slot_player = slots_for(Config{}.handheld);
Pointer g_pointer;
std::array<bool, kPlayers> g_recentre_held{};
struct Kept {
    bool on = false, pressed = false;
};
std::array<Kept, kPlayers> g_kept{};  // each player's Config::kept_button

void reset_slots() {
    const auto slots = slots_for(g_config.handheld && g_console_allowed);
    if (g_slot_player != slots) {
        clear_npad_history();
        for (size_t i = 0; i < slots.size(); ++i)
            if (g_slot_player[i] != slots[i]) stop_player_vibration(g_slot_player[i]);
    }
    g_slot_player = slots;
}
}  // namespace

std::mutex& lock() {
    static std::mutex m;
    return m;
}
PadSource* source() { return g_source; }
const Config& cfg() { return g_config; }
Pointer& pointer() { return g_pointer; }

uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

int id_slot(uint32_t id) {
    if (id <= kNpadNo8) return int(id);
    if (id == kNpadHandheld) return 8;
    if (id == kNpadOther) return 9;
    return -1;
}
uint32_t slot_id(int slot) { return slot < 8 ? uint32_t(slot) : slot == 8 ? kNpadHandheld : kNpadOther; }
int player_of_slot(int slot) { return slot >= 0 && slot < kIdSlots ? g_slot_player[size_t(slot)] : -1; }
int player_of(uint32_t id) { return player_of_slot(id_slot(id)); }
uint32_t first_player_id() {
    for (int s = 0; s < kIdSlots; ++s)
        if (g_slot_player[size_t(s)] == 0) return slot_id(s);
    return kNpadNo1;
}
void swap_slots(int a, int b) {
    if (a < 0 || a >= kIdSlots || b < 0 || b >= kIdSlots) return;
    std::swap(g_slot_player[size_t(a)], g_slot_player[size_t(b)]);
}

int slot_of_player(int player) {
    if (player < 0) return -1;
    for (int s = 0; s < kIdSlots; ++s)
        if (g_slot_player[size_t(s)] == player) return s;
    return -1;
}

void set_console_allowed(bool allowed) {
    if (allowed == g_console_allowed) return;
    g_console_allowed = allowed;
    reset_slots();
}
void set_wanted(int players) { g_wanted = std::clamp(players, 1, kPlayers); }
int wanted() { return g_wanted; }

namespace {
bool split_pads(qilin::host::PadState& keyboard, qilin::host::PadState& controller) {
    return g_source && g_config.keyboard_player && g_wanted >= 2 && g_source->split(keyboard, controller);
}
}  // namespace

bool split_on() {
    qilin::host::PadState k, c;
    return split_pads(k, c);
}

int host_of(int player) {
    if (player < 0) return -1;
    if (split_on()) return player == 1 ? 0 : -1;
    return player;
}

bool connected(int player) {
    if (player < 0 || player >= kPlayers) return false;
    if (split_on()) return player <= 1;
    return g_source ? g_source->connected(player) : player == 0;
}

qilin::host::PadState poll_pad(int player) {
    using namespace qilin::host;
    PadState pad;
    const bool valid_player = player >= 0 && player < kPlayers;
    const bool focused = valid_player && g_source && g_source->focused();
    if (focused) {
        PadState keyboard, controller;
        if (split_pads(keyboard, controller)) pad = player == 0 ? keyboard : player == 1 ? controller : PadState{};
        else pad = g_source->pad(player);
    }
    pad.buttons &= ~uint32_t(kPadClick | kPadMouseRight | kPadMouseMiddle);  // the mouse is the touch screen
    // Background polls suppress input, but are not physical button releases for edge-triggered actions.
    if (focused) {
        const bool press = (pad.buttons & kPadRecentre) != 0;
        if (press && !g_recentre_held[size_t(player)]) {
            recentre(player);
            if (player == 0) g_pointer.x = g_pointer.y = 0;
        }
        g_recentre_held[size_t(player)] = press;
    }
    pad.buttons &= ~kPadRecentre;
    if (g_config.kept_button && valid_player) {
        Kept& k = g_kept[size_t(player)];
        if (!connected(player)) k = {};
        else if (focused) {
            const bool press = (pad.buttons & g_config.kept_button) != 0;
            if (press && !k.pressed) k.on = !k.on;
            k.pressed = press;
            if (k.on) pad.buttons |= g_config.kept_button;
        }
    }
    if (pad.buttons & g_config.camera_button) {
        if (pad.left_x != 0 || pad.left_y != 0) pad.right_x = pad.left_x, pad.right_y = pad.left_y;
        pad.left_x = pad.left_y = 0;
        pad.buttons &= ~(pad.stick_buttons | g_config.camera_button);
        pad.stick_buttons = 0;
    }
    if (player != 0 || !g_config.stick_pointer) return pad;

    Pointer& p = g_pointer;
    const auto now = std::chrono::steady_clock::now();
    float dt = p.last == std::chrono::steady_clock::time_point{} ? 0.0f
                                                                  : std::chrono::duration<float>(now - p.last).count();
    dt = std::clamp(dt, 0.0f, 0.1f);
    p.last = now;
    if (focused) {
        const bool toggle = (pad.buttons & g_config.pointer_toggle) != 0;
        if (toggle && !p.toggle_held) p.on = !p.on;
        p.toggle_held = toggle;
    }
    pad.buttons &= ~g_config.pointer_toggle;
    p.touching = false;
    p.turn_x = p.turn_z = 0;
    if (!p.on) return pad;
    const float speed = std::isfinite(g_config.stick_pointer_speed) ? g_config.stick_pointer_speed : 0.0f;
    const float right_x = std::isfinite(pad.right_x) ? std::clamp(pad.right_x, -1.0f, 1.0f) : 0.0f;
    const float right_y = std::isfinite(pad.right_y) ? std::clamp(pad.right_y, -1.0f, 1.0f) : 0.0f;
    if (g_config.handheld) {
        const float step = speed * (2.0f * dt);
        p.x = std::clamp(p.x + right_x * step, -1.0f, 1.0f);
        p.y = std::clamp(p.y + right_y * step, -1.0f, 1.0f);
        p.touching = (pad.buttons & g_config.pointer_touch) != 0;
        pad.buttons &= ~g_config.pointer_touch;
    } else {
        p.turn_z = -right_x * (speed * 0.5f);
        p.turn_x = right_y * (speed * 0.5f);
    }
    pad.right_x = pad.right_y = 0;
    return pad;
}

}  // namespace detail

void set_pad_source(PadSource* source) {
    std::lock_guard lk(detail::lock());
    if (detail::g_source == source) return;
    detail::stop_vibration();
    detail::clear_npad_history();
    detail::clear_touch_contact();
    detail::reset_motion_inputs();
    detail::g_recentre_held = {};
    detail::g_kept = {};
    detail::g_pointer.toggle_held = false;
    detail::g_pointer.last = {};
    detail::g_pointer.touching = false;
    detail::g_pointer.turn_x = detail::g_pointer.turn_z = 0;
    detail::g_source = source;
}

void set_config(const Config& config) {
    std::lock_guard lk(detail::lock());
    const bool remap = config.handheld != detail::g_config.handheld;
    const Config& before = detail::g_config;
    if (before.rumble && !config.rumble) detail::stop_vibration();
    if (before.motion != config.motion || before.mouse_gyro != config.mouse_gyro) detail::reset_motion_inputs();
    if (remap || before.stick_pointer != config.stick_pointer || before.pointer_toggle != config.pointer_toggle) {
        detail::g_pointer.last = {};
        detail::g_pointer.touching = false;
        detail::g_pointer.toggle_held = false;
        detail::g_pointer.turn_x = detail::g_pointer.turn_z = 0;
    }
    if (before.kept_button != config.kept_button) detail::g_kept = {};
    detail::g_config = config;
    if (remap) detail::reset_slots();
    if (!config.stick_pointer) detail::g_pointer.on = false;
}

Config config() {
    std::lock_guard lk(detail::lock());
    return detail::g_config;
}

bool stick_pointer(float& x, float& y) {
    std::lock_guard lk(detail::lock());
    const detail::Pointer& p = detail::g_pointer;
    if (!p.on || !detail::g_config.handheld) return false;
    x = p.x;
    y = p.y;
    return true;
}

bool stick_pointer_on() {
    std::lock_guard lk(detail::lock());
    return detail::g_pointer.on;
}

void recentre_motion(int player) {
    std::lock_guard lk(detail::lock());
    for (int p = 0; p < detail::kPlayers; ++p)
        if (player < 0 || p == player) detail::recentre(p);
    if (player <= 0) detail::g_pointer.x = detail::g_pointer.y = 0;
}

Seating seating() {
    std::lock_guard lk(detail::lock());
    return {detail::g_wanted, detail::split_on()};
}

void reset() {
    std::lock_guard lk(detail::lock());
    detail::g_console_allowed = true;
    detail::g_wanted = 1;
    detail::g_recentre_held = {};
    detail::g_kept = {};
    detail::reset_slots();
    detail::g_pointer = {};
    detail::reset_npad();
    detail::reset_motion();
    detail::reset_vibration();
    detail::reset_nfp();
}

}  // namespace nx::hid
