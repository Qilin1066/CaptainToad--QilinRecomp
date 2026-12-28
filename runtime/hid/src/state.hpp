// What the hid and nfp functions share: the pad source, the settings, which player each npad id is, and each
// player's last poll. Everything here is used with lock() held.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>

#include "nx/hid/hid.hpp"

namespace nx::hid::detail {

std::mutex& lock();
PadSource* source();
const Config& cfg();

constexpr int kPlayers = 8;
constexpr int kIdSlots = 10;  // No1..No8, Handheld, Other
int id_slot(uint32_t id);     // -1 for an id that isn't one
uint32_t slot_id(int slot);
// The player an npad id stands for (-1: nobody), and the first player's own id.
int player_of_slot(int slot);
int player_of(uint32_t id);
uint32_t first_player_id();
void swap_slots(int a, int b);

// The npad id slot a player sits at now (No1..No8 first; -1: none).
int slot_of_player(int player);

// Where the players sit. On the console (handheld, while the game allows the Handheld style) the first player is
// the Handheld npad and the others No1 on; otherwise (docked, or the game's two-player mode, which takes single
// Joy-Con only: the controller applet has the player take them off the console) No1 on are the players.
void set_console_allowed(bool allowed);
// How many players the game wants now (its two-player mode: 2), for the keyboard split.
void set_wanted(int players);
int wanted();

// A player's controller now (neutral when there's none). The first player's goes through the stick pointer. A
// recentre press (kPadRecentre) recentres the player's six-axis sensor and is taken off.
qilin::host::PadState poll_pad(int player);
bool connected(int player);
// The keyboard split (Config::keyboard_player) is on: the keyboard is the first player, the first controller the
// second.
bool split_on();
// The pad source's player whose controller, motion sensors and motors a player has (-1: none, the keyboard).
int host_of(int player);
// The player's six-axis sensor recentred (hle_hid.cpp).
void recentre(int player);

// The stick pointer and how it turns the six-axis sensor (docked).
struct Pointer {
    bool on = false, toggle_held = false;
    float x = 0, y = 0;
    bool touching = false;
    float turn_x = 0, turn_z = 0;  // turns per second (docked: the right stick aims through the six-axis sensor)
    std::chrono::steady_clock::time_point last{};
};
Pointer& pointer();

// A device handle's style byte for a style bit.
inline uint8_t style_index(uint32_t style) {
    switch (style) {
    case kStyleFullKey: return kIndexFullKey;
    case kStyleHandheld: return kIndexHandheld;
    case kStyleJoyDual: return kIndexJoyDual;
    case kStyleJoyLeft: return kIndexJoyLeft;
    case kStyleJoyRight: return kIndexJoyRight;
    default: return 0;
    }
}

uint64_t now_ns();
void reset_npad();
void clear_npad_history();
void clear_touch_contact();
bool npad_available(int slot);
// The style an npad id slot is connected as now (0: none).
uint32_t npad_style(int slot);
void reset_motion();
void reset_motion_inputs();
void stop_vibration();
void stop_player_vibration(int player);
void reset_vibration();
void reset_nfp();

}  // namespace nx::hid::detail
