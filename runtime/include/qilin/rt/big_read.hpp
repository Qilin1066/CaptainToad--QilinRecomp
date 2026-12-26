// The start's big reads one after the other: the program's code, the fonts, the files the last start loaded, the shaders.
// Each is a run through one file; two at once and a hard disk's head goes to and fro between them, which takes longer than
// both in turn. On a solid-state drive nothing is lost: such a read is over in milliseconds.
//
// BigRead is for reads ahead, never for what the game itself is waiting on; UrgentRead, which waits for nobody, is for what
// the start can't go on without. A read that hangs (a drive gone to sleep, a dead share) holds the others up for half a
// second, no longer.
#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace qilin::rt {

class UrgentRead {
public:
    UrgentRead() { ++under_way(); }
    ~UrgentRead() { --under_way(); }
    UrgentRead(const UrgentRead&) = delete;
    UrgentRead& operator=(const UrgentRead&) = delete;
    static std::atomic<int>& under_way() {
        static std::atomic<int> count{0};
        return count;
    }
};

class BigRead {
public:
    BigRead() : until_(Clock::now() + std::chrono::milliseconds(500)), turn_(one(), until_) { give_way(); }
    // Between the pieces of a long read: waits while an urgent one is under way.
    void give_way() const {
        while (UrgentRead::under_way() > 0 && Clock::now() < until_) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

private:
    using Clock = std::chrono::steady_clock;
    static std::timed_mutex& one() {
        static std::timed_mutex& m = *new std::timed_mutex;  // (never destroyed: the program may end while a thread reads)
        return m;
    }
    Clock::time_point until_;
    std::unique_lock<std::timed_mutex> turn_;
};

}  // namespace qilin::rt
