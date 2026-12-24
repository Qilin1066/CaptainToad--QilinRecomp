// The computer's memory running short: an allocation the system refuses is
// tried again for a moment before it fails. On Windows the page file grows
// only as memory is asked for, and another program's peak passes; meanwhile
// this one gives back what it only keeps (take_short).
#pragma once

#include <chrono>
#include <system_error>
#include <thread>

namespace qilin::host {

// From here on operator new asks wait_for_memory before it throws, on every
// thread, and some memory is held in reserve for the first time it has to.
void watch_memory();

// An allocation was refused: true to try it again (the reserve given back, or
// some time waited), false to give up. Two seconds at the most, and for ten
// after giving up at once false on the same thread.
bool wait_for_memory();

// Whether an allocation was refused since the last call; and the reserve taken
// again, once there is room.
bool take_short();

// While one is on a thread, what it allocates may as well fail at once: a
// copy or a file read ahead. (Who asks catches it.)
class MayFail {
public:
    MayFail();
    ~MayFail();
    MayFail(const MayFail&) = delete;
    MayFail& operator=(const MayFail&) = delete;

private:
    const bool was_;
};

// A thread the game can't do without. `body` can be copied: it is given again.
template <class F>
std::thread needed_thread(const F& body) {
    for (;;) {
        try {
            return std::thread(body);
        } catch (const std::system_error&) {
            if (!wait_for_memory()) throw;
        }
    }
}

}  // namespace qilin::host
