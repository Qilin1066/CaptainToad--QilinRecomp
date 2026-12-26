#pragma once
// What the program still does for the player's save before a stop ends it (nx::fatal, a fault, an error nothing caught).
// Its own header: hle_fs.cpp knows the save, and those who end the program are linked without it in some tests.
#include <atomic>

namespace nx {

// `in_signal`: called from a signal handler, which may only wait.
using BeforeEnd = void (*)(bool in_signal);
inline std::atomic<BeforeEnd> g_before_end{nullptr};

// Once: a stop inside it isn't to call it again.
inline void before_end(bool in_signal = false) {
    if (const BeforeEnd now = g_before_end.exchange(nullptr)) now(in_signal);
}

}  // namespace nx
