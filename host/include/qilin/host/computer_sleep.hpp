// The computer having slept, noticed without asking the system to tell: the clock that counts sleep less the one that
// doesn't. (Windows' modern standby, where parts of the computer stay awake, may not count as sleep:
// screen_dark.hpp.)
#pragma once

#include <cstdint>

namespace qilin::host {

// How long the computer has slept since it was started, in ms (0 where that can't be asked).
int64_t slept_ms();

// Whether it slept between two looks.
class SleepWatch {
public:
    static constexpr int64_t kLeastMs = 5000;  // (the clocks tick 16 ms apart; a nap that short changes nothing)
    bool woke(int64_t slept) {
        const bool did = known_ && slept - last_ >= kLeastMs;
        if (!known_ || did || slept < last_) last_ = slept;
        known_ = true;
        return did;
    }

private:
    bool known_ = false;
    int64_t last_ = 0;
};

}  // namespace qilin::host
