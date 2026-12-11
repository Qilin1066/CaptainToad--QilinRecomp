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

// The display's vsync: `signal` each 60th of a second of the guest's time (called with the kernel lock held).
void set_vsync(void (*signal)());

}  // namespace nx::sched
