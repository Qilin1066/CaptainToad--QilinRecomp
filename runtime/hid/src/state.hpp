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

// A player's controller now (neutral when there's none). The first player's goes through the stick pointer.
qilin::host::PadState poll_pad(int player);
bool connected(int player);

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
    default: return kIndexJoyRight;
    }
}

uint64_t now_ns();
void reset_npad();
void reset_motion();
void reset_vibration();
void reset_nfp();

}  // namespace nx::hid::detail
