// The guest's threads under a replay: one at a time, in an order that is the same every run (guest_sched.cpp).
//
// Off a replay (or with TOAD_REPLAY_THREADS=free) every call here does nothing and on() is false: the guest's threads
// are host threads that run together, as always.
#pragma once

#include <cstdint>
#include <mutex>

namespace nx {
struct KThread;
}

namespace nx::sched {

constexpr uint64_t kNever = UINT64_MAX;
constexpr uint64_t kTicksPerFrame = 320'000;  // 19.2 MHz at 60 frames per second

constexpr uint64_t next_vsync_tick(uint64_t tick) {
    const uint64_t previous = tick - tick % kTicksPerFrame;
    return previous < kNever - kTicksPerFrame ? previous + kTicksPerFrame : kNever;
}

constexpr uint64_t deadline_from(uint64_t tick, int64_t ns) {
    if (ns < 0) return kNever;
    const auto time = uint64_t(ns);
    const uint64_t ticks = time / 10'000 * 192 + time % 10'000 * 192 / 10'000;
    const uint64_t wait = ticks ? ticks : 1;
    // Reserve kNever for untimed waits, even at the end of the finite clock.
    return tick < kNever && wait < kNever - tick ? tick + wait : kNever - 1;
}

bool on();

// The threads' lives. start_main: the boot thread becomes the guest's main thread and runs first. start: StartThread
// (the caller runs on; the new thread waits its turn). enter: the new host thread, before any guest code. leave: the
// thread ends (the kernel lock held).
void start_main(KThread& main);
void start(KThread& thread);
void enter(KThread& self);
void leave(KThread& self);

// A wait in the kernel, with the kernel lock `lk` held: the turn goes to the next thread until ready() is called for
// this one, or the guest's clock reaches `deadline` (ticks, kNever: no limit). True if ready() woke it.
bool park(std::unique_lock<std::recursive_mutex>& lk, KThread& self, uint64_t deadline);
// A parked thread may go on (the kernel lock held): it runs after those already waiting their turn.
void ready(KThread& thread);
// The tick `ns` from now on the guest's clock (kNever for a negative time).
uint64_t deadline_after(int64_t ns);

// svcSleepThread: for `ns` of the guest's time, or (0 or less) a turn for every thread waiting for one, and for those
// whose time has come.
void sleep(KThread& self, int64_t ns);
// A present (nvn_queue.cpp): the presenting thread sleeps to the next frame's tick, so the others have the frame's
// time (a loader beside the game's main loop, as on the console's other cores).
void presented(KThread& self);
// A reading of the system tick by the guest: a thread that reads it over and over (a loop that waits for something
// to change) lets the others run now and then.
void tick_read(KThread& self);

// Every guest thread into the log: what it called last and what it waits for, after `why`. Any host thread; with or
// without a replay.
void report_threads(const char* why);

// The display's vsync: `signal` each 60th of a second of the guest's time (called with the kernel lock held).
void set_vsync(void (*signal)());

}  // namespace nx::sched
