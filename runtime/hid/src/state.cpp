#include "state.hpp"

#include <algorithm>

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

void reset_slots() { g_slot_player = slots_for(g_config.handheld && g_console_allowed); }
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
    if (a < 0 || b < 0) return;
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
    if (player < 0) return false;
    if (split_on()) return player <= 1;
    return g_source ? g_source->connected(player) : player == 0;
}

qilin::host::PadState poll_pad(int player) {
    using namespace qilin::host;
    PadState pad;
    if (g_source && player >= 0) {
        PadState keyboard, controller;
        if (split_pads(keyboard, controller)) pad = player == 0 ? keyboard : player == 1 ? controller : PadState{};
        else pad = g_source->pad(player);
    }
    pad.buttons &= ~uint32_t(kPadClick | kPadMouseRight | kPadMouseMiddle);  // the mouse is the touch screen
    if (player >= 0 && player < kPlayers) {
        const bool press = (pad.buttons & kPadRecentre) != 0;
        if (press && !g_recentre_held[size_t(player)]) {
            recentre(player);
            if (player == 0) g_pointer.x = g_pointer.y = 0;
        }
        g_recentre_held[size_t(player)] = press;
    }
    pad.buttons &= ~kPadRecentre;
    if (player != 0 || !g_config.stick_pointer) return pad;

    Pointer& p = g_pointer;
    const auto now = std::chrono::steady_clock::now();
    float dt = p.last == std::chrono::steady_clock::time_point{} ? 0.0f
                                                                  : std::chrono::duration<float>(now - p.last).count();
    dt = std::clamp(dt, 0.0f, 0.1f);
    p.last = now;
    const bool toggle = (pad.buttons & g_config.pointer_toggle) != 0;
    if (toggle && !p.toggle_held) p.on = !p.on;
    p.toggle_held = toggle;
    pad.buttons &= ~g_config.pointer_toggle;
    p.touching = false;
    p.turn_x = p.turn_z = 0;
    if (!p.on) return pad;
    const float speed = g_config.stick_pointer_speed;
    if (g_config.handheld) {
        p.x = std::clamp(p.x + pad.right_x * speed * 2.0f * dt, -1.0f, 1.0f);
        p.y = std::clamp(p.y + pad.right_y * speed * 2.0f * dt, -1.0f, 1.0f);
        p.touching = (pad.buttons & g_config.pointer_touch) != 0;
        pad.buttons &= ~g_config.pointer_touch;
    } else {
        p.turn_z = -pad.right_x * speed * 0.5f;
        p.turn_x = pad.right_y * speed * 0.5f;
    }
    pad.right_x = pad.right_y = 0;
    return pad;
}

}  // namespace detail

void set_pad_source(PadSource* source) {
    std::lock_guard lk(detail::lock());
    detail::g_source = source;
}

void set_config(const Config& config) {
    std::lock_guard lk(detail::lock());
    const bool remap = config.handheld != detail::g_config.handheld;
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
    detail::reset_slots();
    detail::g_pointer = {};
    detail::reset_npad();
    detail::reset_motion();
    detail::reset_vibration();
    detail::reset_nfp();
}

}  // namespace nx::hid
