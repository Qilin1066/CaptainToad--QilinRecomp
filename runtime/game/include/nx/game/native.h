// A function of the game's written by hand (src/native.cpp): the sensors' test of every pair. It reads the same memory and
// gives the same bits; it does side by side what the game does one by one, which the lifter can't see through the calls in
// its loop.
#pragma once

#include <cstdint>
#include <span>

#include "nx/cpu.h"

namespace nx::game::native {

// TOAD_NATIVE: "off" leaves all of the game's own in place, "check" runs both and compares each call.
enum class Mode { On, Off, Check };
Mode mode();

struct Function {
    const char* symbol;  // mangled
    uint32_t offset;     // main-relative, 1.3.0
    uint32_t start[2];   // its first two instructions: another build's code isn't taken over
    Fn fn;               // the hand-written one
    Fn check;            // both, compared
};
std::span<const Function> functions();

// `original(i)` of functions() is called by the checks alone.
void set_original(size_t index, Fn fn);

// Calls compared and found different, since the start.
struct Checked {
    uint64_t calls = 0, different = 0;
};
Checked checked();

}  // namespace nx::game::native
