// The guest's threads under a replay (guest_sched.h).
//
// Off a replay the guest's threads are host threads that run together, and work the game spreads over them (a course
// loading on a worker while the main thread draws the wipe) lands on different frames each run. Under TOAD_REPLAY one
// guest thread runs at a time: the one holding the turn runs until it waits in the kernel (a mutex, a condition
// variable, an address, an event, a sleep) or ends, and the turn then goes to the first thread readied before it.
// Every readying is made by the thread holding the turn, so the order is the same each run, and so is everything the
// threads see of one another.
//
// Time is the replay's clock (nx::replay, clock.hpp): readings and presents move it. While every thread waits, it
// moves on to the first thing waiting on time (a sleep or a timeout ends, the next vsync), which then runs. A wait
// on the host (the GPU, a picture being read back) keeps the turn: nothing of the guest's runs meanwhile.
//
// A thread that spins on memory another thread writes (wfe and yield do nothing here) would hold the turn for good.
// A watchdog sees a turn last kStallSeconds of the host's time (long past any load the game makes in one go): it logs
// where the thread is and the host function it called last, and the turn goes on without it. (A poll of something
// another thread changes should give up the turn instead: the audio renderer's states do, hle_audio.cpp.) The thread runs loose beside the others until it next waits,
// and the run may then part from others.
#include "guest_sched.h"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <string_view>

#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif

#include "kernel_state.h"
#include "platform.hpp"

namespace nx::sched {

namespace {

using kstate::g_k;

constexpr uint64_t kTicksPerFrame = 320'000;   // 19.2 MHz / 60
constexpr uint32_t kReadsBeforeYield = 4096;   // tick readings in one turn before the others get one
constexpr int kStallSeconds = 30;              // a turn this long (host time) is taken for a spin
constexpr int kNoFrameSeconds = 10;            // no present this long (host time): the threads are reported
static_assert(kNoFrameSeconds == 10, "report()'s message says 10 s");

struct State {
    std::mutex m;  // after the kernel lock, never before it
    std::condition_variable turn;
    KThread* owner = nullptr;                     // the thread whose turn it is
    std::deque<KThread*> queue;                   // readied, in order
    std::multimap<uint64_t, KThread*> timers;     // parked with a deadline (equal deadlines: in the order parked)
    void (*vsync)() = nullptr;
    uint64_t next_vsync = kTicksPerFrame;
    bool stuck_logged = false;
    uint64_t turns = 0;  // hand-offs so far (the watchdog's)
};

State& state() {
    static State s;
    return s;
}

bool decide() {
#if TOAD_REPLAY
    if (!replay::active()) return false;
    const char* v = std::getenv("TOAD_REPLAY_THREADS");
    return !(v && std::string_view(v) == "free");
#else
    return false;
#endif
}

// TOAD_REPLAY_THREADS=trace: each turn into the log.
bool tracing() {
    static const bool on = [] {
        const char* v = std::getenv("TOAD_REPLAY_THREADS");
        return v && std::string_view(v) == "trace";
    }();
    return on;
}

uint64_t now() {
#if TOAD_REPLAY
    return replay::clock_now();
#else
    return 0;
#endif
}

void advance_to(uint64_t tick) {
#if TOAD_REPLAY
    replay::clock_advance_to(tick);
#else
    (void)tick;
#endif
}

void drop_timer(State& s, KThread& t) {
    if (t.sched_deadline == kNever) return;
    auto [first, last] = s.timers.equal_range(t.sched_deadline);
    for (auto it = first; it != last; ++it)
        if (it->second == &t) {
            s.timers.erase(it);
            break;
        }
    t.sched_deadline = kNever;
}

void enqueue(State& s, KThread& t) {
    if (!t.sched_parked || t.sched_queued) return;
    drop_timer(s, t);
    t.sched_queued = true;
    s.queue.push_back(&t);
}

// What is due at `tick`: the vsync (once, however many were missed), then the timeouts in deadline order.
void fire_due(std::unique_lock<std::mutex>& l, State& s, uint64_t tick) {
    if (s.vsync && tick >= s.next_vsync) {
        s.next_vsync = (tick / kTicksPerFrame + 1) * kTicksPerFrame;
        void (*signal)() = s.vsync;
        l.unlock();  // the signal readies its waiters (ready() takes the lock); the kernel lock keeps the rest out
        signal();
        l.lock();
    }
    while (!s.timers.empty() && s.timers.begin()->first <= tick) {
        KThread& t = *s.timers.begin()->second;
        s.timers.erase(s.timers.begin());
        t.sched_deadline = kNever;
        t.sched_timed_out = true;
        enqueue(s, t);
    }
}

// The turn goes on (the kernel lock and `l` held): to the first readied thread, after anything now due. With none,
// the clock moves on to the first deadline or vsync, and on (a vsync no one waits for readies no one).
void hand_off(std::unique_lock<std::mutex>& l, State& s) {
    fire_due(l, s, now());
    // Vsyncs no one waits for, with no deadline left: a minute of them, then nothing can run.
    for (int idle_vsyncs = 0; s.queue.empty();) {
        uint64_t next = s.timers.empty() ? kNever : s.timers.begin()->first;
        if (s.vsync && s.next_vsync < next) {
            next = ++idle_vsyncs <= 3600 || !s.timers.empty() ? s.next_vsync : kNever;
        }
        if (next != kNever) {
            advance_to(next);
            fire_due(l, s, std::max(next, now()));
            continue;
        }
        if (!s.stuck_logged) {
            s.stuck_logged = true;
            log("replay: every guest thread waits, none of them on time: nothing can run (TOAD_REPLAY_THREADS=free "
                "lets the threads run together)");
        }
        break;
    }
    s.owner = nullptr;
    ++s.turns;
    if (!s.queue.empty()) {
        s.owner = s.queue.front();
        s.queue.pop_front();
        s.owner->sched_queued = false;
        s.owner->sched_parked = false;
    }
    if (tracing())
        log("replay: turn %llu to %llx at tick %llu, %zu waiting, %zu on time", (unsigned long long)s.turns,
            s.owner ? (unsigned long long)s.owner->id : 0ull, (unsigned long long)now(), s.queue.size(), s.timers.size());
    s.turn.notify_all();
}

// Wait for the turn with nothing held but `l`.
void await_turn(std::unique_lock<std::mutex>& l, State& s, KThread& self) {
    s.turn.wait(l, [&] { return s.owner == &self; });
}

bool park_impl(std::unique_lock<std::recursive_mutex>& lk, KThread& self, uint64_t deadline, bool requeue) {
    State& s = state();
    std::unique_lock l(s.m);
    self.sched_reads = 0;
    self.sched_parked = true;
    self.sched_timed_out = false;
    if (requeue) {
        fire_due(l, s, now());  // a yield goes behind those whose time has come too
        enqueue(s, self);
    } else if (deadline != kNever) {
        self.sched_deadline = deadline;
        s.timers.emplace(deadline, &self);
    }
    if (s.owner == &self || !s.owner) hand_off(l, s);  // (a loose thread's turn has gone already)
    self.sched_loose = false;
    if (s.owner != &self) {
        lk.unlock();
        await_turn(l, s, self);
        l.unlock();  // the kernel lock first, as everywhere
        lk.lock();
    }
    return !self.sched_timed_out;
}

uint64_t frames() {
#if TOAD_REPLAY
    return replay::frame();
#else
    return 0;
#endif
}

// Every guest thread and what it waits for (the scheduler's lock held): when no frame comes for a while, or at
// TOAD_REPLAY_THREAD_REPORT=<frame>.
void report(State& s, const char* why) {
    log("replay: %s: tick %llu, vsync %s at %llu, turn: %llx, %zu waiting for one, %zu on time", why,
        (unsigned long long)now(), s.vsync ? "on" : "not yet", (unsigned long long)s.next_vsync,
        s.owner ? (unsigned long long)s.owner->id : 0ull, s.queue.size(), s.timers.size());
    std::lock_guard al(kstate::g_all_lock);
    for (const std::weak_ptr<KThread>& w : kstate::g_all) {
        const std::shared_ptr<KThread> t = w.lock();
        if (!t || t->exited) continue;
        std::string handles;
        for (uint32_t h : t->wait_handles) handles += " " + std::to_string(h);
        log("  thread %llx prio %d%s%s%s deadline %lld, handles [%s ], addr %llx, mutex %llx key %llx, lr %s",
            (unsigned long long)t->id, t->prio, t->sched_parked ? " parked" : "", t->sched_queued ? " queued" : "",
            t->sched_loose ? " loose" : "", t->sched_deadline == kNever ? -1ll : (long long)t->sched_deadline,
            handles.c_str(), (unsigned long long)t->wait_addr, (unsigned long long)t->wait_mutex,
            (unsigned long long)t->wait_key, describe(t->ctx.x[30]).c_str());
    }
}

void watchdog(void*) {
    plat::set_thread_name("replay turns");
    State& s = state();
    uint64_t seen = UINT64_MAX, frame = UINT64_MAX, reported = UINT64_MAX;
    int still = 0, held = 0;  // seconds without a frame, and without a hand-off
    const char* v = std::getenv("TOAD_REPLAY_THREAD_REPORT");
    uint64_t asked = v ? std::strtoull(v, nullptr, 10) : 0;
    for (;;) {
        plat::sleep_ns(1'000'000'000);
        if (const uint64_t f = frames(); f != frame) {
            frame = f, still = 0;
        } else if (++still >= kNoFrameSeconds && reported != f) {
            reported = f;
            std::lock_guard l(s.m);
            report(s, "no frame for 10 s of host time");
        }
        if (asked && frame >= asked) {
            asked = 0;
            std::lock_guard l(s.m);
            report(s, "the threads at TOAD_REPLAY_THREAD_REPORT's frame");
        }
        {
            std::lock_guard l(s.m);
            if (s.turns != seen || !s.owner) {
                seen = s.turns, held = 0;
                continue;
            }
        }
        if (++held < kStallSeconds) continue;
        held = 0;
        // The thread may hold the kernel lock in a wait on the host (the GPU): then it is only reported.
        std::unique_lock lk(g_k, std::defer_lock);
        bool locked = false;
        for (int k = 0; k < 100 && !locked; k++) {
            locked = lk.try_lock();
            if (!locked) plat::sleep_ns(10'000'000);
        }
        std::unique_lock l(s.m);
        if (s.turns != seen || !s.owner) {
            seen = s.turns;
            continue;
        }
        KThread& t = *s.owner;
        const char* fn = t.host_fn.load();
        log("replay: guest thread %llx has run %d s of host time without waiting%s, lr %s, last host function %s, %zu "
            "threads waiting for a turn",
            (unsigned long long)t.id, kStallSeconds, locked ? " (a spin?)" : " in the kernel (a wait on the host?)",
            describe(t.ctx.x[30]).c_str(), fn ? fn : "none", s.queue.size());
        if (!s.queue.empty()) log("  next in line: thread %llx, lr %s", (unsigned long long)s.queue.front()->id,
                                  describe(s.queue.front()->ctx.x[30]).c_str());
        backtrace(t.ctx);
        if (!locked) continue;
        log("replay: the turn goes on without it: it runs loose beside the next thread until it waits, and this "
            "run may part from others here");
        t.sched_loose = true;
        hand_off(l, s);
        seen = s.turns;
    }
}

}  // namespace

bool on() {
    static const bool active = decide();
    return active;
}

void start_main(KThread& main) {
    if (!on()) return;
    State& s = state();
    std::lock_guard l(s.m);
    s.owner = &main;
    plat::start_thread(watchdog, nullptr, 1u << 20);
    log("replay: the guest's threads run one at a time, in the same order every run (TOAD_REPLAY_THREADS=free: "
        "together)");
}

void start(KThread& thread) {
    if (!on()) return;
    std::lock_guard lk(g_k);
    State& s = state();
    std::lock_guard l(s.m);
    thread.sched_parked = true;
    enqueue(s, thread);
}

void enter(KThread& self) {
    if (!on()) return;
    State& s = state();
    std::unique_lock l(s.m);
    await_turn(l, s, self);
}

void leave(KThread& self) {
    if (!on()) return;
    State& s = state();
    std::unique_lock l(s.m);
    self.sched_parked = false;
    drop_timer(s, self);
    std::erase(s.queue, &self);
    if (s.owner == &self || !s.owner) hand_off(l, s);
}

bool park(std::unique_lock<std::recursive_mutex>& lk, KThread& self, uint64_t deadline) {
    return park_impl(lk, self, deadline, false);
}

void ready(KThread& thread) {
    if (!on()) return;
    State& s = state();
    std::unique_lock l(s.m);
    enqueue(s, thread);
    if (!s.owner) hand_off(l, s);  // every thread was waiting: this one goes on now
}

uint64_t deadline_after(int64_t ns) {
    if (ns < 0) return kNever;
    // 19.2 MHz: 192 ticks every 10 us; at least one tick, so a short timeout still lets time pass.
    const uint64_t ticks = std::max<uint64_t>(1, uint64_t(ns) / 10'000 * 192 + uint64_t(ns) % 10'000 * 192 / 10'000);
    return now() + ticks;
}

void sleep(KThread& self, int64_t ns) {
    if (!on()) return;
    std::unique_lock lk(g_k);
    if (ns > 0)
        park_impl(lk, self, deadline_after(ns), false);
    else
        park_impl(lk, self, kNever, true);  // a yield: to the back of the line
}

void presented(KThread& self) {
    if (!on()) return;
    std::unique_lock lk(g_k);
    park_impl(lk, self, (now() / kTicksPerFrame + 1) * kTicksPerFrame, false);
}

void tick_read(KThread& self) {
    if (!on() || ++self.sched_reads < kReadsBeforeYield) return;
    sleep(self, 0);
}

void set_vsync(void (*signal)()) {
    if (!on()) return;
    std::lock_guard lk(g_k);
    State& s = state();
    std::lock_guard l(s.m);
    s.vsync = signal;
    s.next_vsync = (now() / kTicksPerFrame + 1) * kTicksPerFrame;
}

}  // namespace nx::sched
