// The kernel's waits (runtime/src/kernel.cpp) with many threads at once: the guest's mutex, condition variable, address
// arbiter and events, used the way nn::os uses them (its fast paths touch the words without a system call). Nothing may be
// lost: a wake that goes astray is a game that hangs once in a hundred starts.
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "guest_sched.h"
#include "kernel.h"
#include "kernel_state.h"
#include "platform.hpp"

// ---- what kernel.cpp needs of the rest of the runtime ----
namespace nx {
bool g_trace = false;
void log(const char*, ...) {}
void fatal(const char* fmt, ...) {
    std::va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::puts("");
    std::exit(1);
}
std::string describe(uint64_t) { return "?"; }
void backtrace(CPU&) {}
void call(CPU& c, uint64_t target) { reinterpret_cast<void (*)(CPU&)>(target)(c); }
void stub_hit(const char*, std::string_view) {}
bool stub_report_enabled() { return false; }
HleRegistrar::HleRegistrar(const char*, HleFn) {}
bool commit(uint64_t, uint64_t) { return true; }
void decommit(uint64_t, uint64_t) {}
void vm_set(uint64_t, uint64_t, uint32_t, uint32_t) {}
VmInfo vm_query(uint64_t a) { return {a & ~0xFFFull, 0x1000, 0, 0}; }
uint64_t kernel_alloc(uint64_t size, uint64_t) { return (reinterpret_cast<uint64_t>(std::calloc(size + 15, 1)) + 15) & ~15ull; }
uint64_t kernel_region_used() { return 0; }
uint64_t get_info(uint32_t, uint32_t, uint64_t, uint32_t&) { return 0; }
uint32_t set_thread_core_mask(uint32_t, int32_t, uint64_t) { return 0; }
uint32_t map_transfer_memory(uint32_t, uint64_t, uint64_t) { return 0; }
uint32_t unmap_transfer_memory(uint32_t, uint64_t, uint64_t) { return 0; }
uint32_t map_shared_memory(KSharedMemory&, uint64_t, uint64_t) { return 0; }
void init_tls_block(uint64_t) {}
uint32_t ipc_connect(const char*, uint64_t*) { return 1; }
uint32_t ipc_request(CPU&, uint32_t, uint64_t, uint64_t) { return 1; }
uint32_t create_main_thread(uint64_t stack_size);
void svc(CPU& c, uint32_t imm, uint64_t pc);

namespace plat {
void start_thread(ThreadFn fn, void* arg, size_t) { std::thread(fn, arg).detach(); }
void exit_thread() { std::abort(); }
void exit_guest() { std::exit(1); }
void sleep_ns(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
void yield() { std::this_thread::yield(); }
void set_thread_name(const char*) {}
void game_thread() {}
int64_t current_thread_id() { return 0; }
uint64_t monotonic_ns() { return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()); }
}  // namespace plat

namespace sched {  // (no replay)
bool on() { return false; }
void start_main(KThread&) {}
void start(KThread&) {}
void enter(KThread&) {}
void leave(KThread&) {}
bool park(std::unique_lock<std::recursive_mutex>&, KThread&, uint64_t) { return false; }
void ready(KThread&) {}
uint64_t deadline_after(int64_t) { return 0; }
void sleep(KThread&, int64_t) {}
void tick_read(KThread&) {}
}  // namespace sched
}  // namespace nx

namespace {

using nx::CPU;
constexpr uint32_t kWaiters = 0x40000000, kTimedOut = 0xEA01, kCancelled = 0xEC01, kInvalidState = 0xFA01;

uint32_t svc(uint32_t number, uint64_t x0 = 0, uint64_t x1 = 0, uint64_t x2 = 0, uint64_t x3 = 0, uint64_t* out = nullptr) {
    CPU& c = nx::t_self->ctx;
    c.x[0] = x0, c.x[1] = x1, c.x[2] = x2, c.x[3] = x3;
    nx::svc(c, number, 0);
    if (out) out[0] = c.x[1], out[1] = c.x[2];
    return uint32_t(c.x[0]);
}
template <class T>
uint64_t at(T& word) { return reinterpret_cast<uint64_t>(&word); }
uint32_t me() { return nx::t_self->handle; }

// nn::os' own: the word holds its owner's handle, and a bit where somebody waits.
struct Mutex {
    std::atomic<uint32_t> word{0};
    void lock() {
        for (;;) {
            uint32_t v = 0;
            if (word.compare_exchange_strong(v, me())) return;
            if (!(v & kWaiters) && !word.compare_exchange_strong(v, v | kWaiters)) continue;
            svc(0x1A, v & ~kWaiters, at(word), me());
            if ((word.load() & ~kWaiters) == me()) return;
        }
    }
    void unlock() {
        uint32_t v = me();
        if (!word.compare_exchange_strong(v, 0)) svc(0x1B, at(word));
    }
};
struct Condition {
    std::atomic<uint32_t> word{0};
    bool wait(Mutex& m, int64_t ns) {  // false: the time came
        const uint32_t r = svc(0x1C, at(m.word), at(word), me(), uint64_t(ns));
        if (r == kTimedOut) m.lock();
        return r != kTimedOut;
    }
    void signal(int32_t count) {
        if (word.load()) svc(0x1D, at(word), uint64_t(int64_t(count)));
    }
};

struct Random {
    uint32_t s;
    uint32_t below(uint32_t n) {
        s ^= s << 13, s ^= s >> 17, s ^= s << 5;
        return s % n;
    }
};

std::atomic<int> g_faults{0}, g_running{0};
std::atomic<uint64_t> g_steps{0};  // what the threads have done: it stands still when a wake is lost, not when the computer is busy
std::atomic<const char*> g_part{"start"};
void expect(bool ok, const char* what) {
    if (!ok && g_faults++ < 5) std::printf("FAIL %s\n", what);
}

std::vector<uint32_t> g_threads;
void run(void (*body)(CPU&), int count, uint64_t first = 0) {
    for (int k = 0; k < count; ++k) {
        CPU& c = nx::t_self->ctx;
        c.x[1] = reinterpret_cast<uint64_t>(body), c.x[2] = first + uint64_t(k), c.x[3] = 0;
        c.x[4] = uint64_t(40 + k % 5), c.x[5] = uint64_t(k % 3);
        nx::svc(c, 0x08, 0);
        const uint32_t handle = uint32_t(c.x[1]);
        ++g_running;
        g_threads.push_back(handle);
        expect(svc(0x09, handle) == 0, "a thread starts");
    }
}
// Every thread waited for by its handle, as nn::os::WaitThread does.
void join() {
    for (uint32_t handle : g_threads) {
        ++g_steps;
        uint32_t list[1] = {handle};
        expect(svc(0x18, 0, at(list), 1, uint64_t(-1)) == 0, "a thread's end is seen");
        svc(0x16, handle);
    }
    g_threads.clear();
}

// A queue of four places between threads that put and threads that take, with waits that run out now and then.
struct Queue {
    Mutex m;
    Condition room, filled;
    int held = 0, inside = 0;
    uint64_t put_sum = 0, taken_sum = 0;
    int left_to_take = 0;
} q;
constexpr int kEach = 2000, kPairs = 4, kRings = 300;

void put(CPU& c) {
    Random r{uint32_t(c.x[0]) * 7919u + 1};
    for (int k = 1; k <= kEach; ++k) {
        q.m.lock();
        expect(q.inside++ == 0, "one thread at a time in the mutex");
        while (q.held == 4) {
            --q.inside;
            q.room.wait(q.m, r.below(4) ? -1 : int64_t(r.below(300'000)));
            expect(q.inside++ == 0, "the mutex is held after a wait");
        }
        ++q.held, q.put_sum += uint64_t(k), ++g_steps;
        --q.inside;
        q.m.unlock();
        q.filled.signal(1);
    }
}
void take(CPU& c) {
    Random r{uint32_t(c.x[0]) * 104729u + 5};
    for (;;) {
        q.m.lock();
        expect(q.inside++ == 0, "one thread at a time in the mutex");
        while (!q.held && q.left_to_take) {
            --q.inside;
            q.filled.wait(q.m, r.below(4) ? -1 : int64_t(r.below(300'000)));
            expect(q.inside++ == 0, "the mutex is held after a wait");
        }
        if (!q.left_to_take) {
            --q.inside;
            q.m.unlock();
            return;
        }
        --q.held, ++q.taken_sum, ++g_steps;
        const bool last = --q.left_to_take == 0;
        --q.inside;
        q.m.unlock();
        if (last) q.filled.signal(-1);
        else q.room.signal(1);
    }
}

// Two threads that answer each other: each wake is the only one, so a single one lost stops both for good.
struct Table {
    Mutex m;
    Condition turned;
    uint32_t turns = 0;
} g_tables[4];
void rally(CPU& c) {
    Table& t = g_tables[c.x[0] / 2 % 4];
    const uint32_t mine = uint32_t(c.x[0] & 1);
    for (int k = 0; k < kEach; ++k) {
        t.m.lock();
        while (t.turns % 2 != mine) t.turned.wait(t.m, -1);
        ++t.turns, ++g_steps;
        t.m.unlock();
        t.turned.signal(1);
    }
}

// The address arbiter as a counting semaphore: below zero, as many wait.
std::atomic<int32_t> g_count{0};
std::atomic<int> g_given{0}, g_got{0}, g_givers{0};
void give(CPU& c) {
    Random r{uint32_t(c.x[0]) * 31u + 3};
    for (int k = 0; k < kEach; ++k) {
        ++g_given, ++g_steps;
        const int32_t before = g_count.fetch_add(1);
        (void)before;
        svc(0x35, at(g_count), 0, 0, 1);  // Signal
        if (!r.below(64)) svc(0x0B, 0);
    }
    --g_givers;
    svc(0x35, at(g_count), 0, 0, uint64_t(int64_t(-1)));
}
void get(CPU& c) {
    Random r{uint32_t(c.x[0]) * 17u + 9};
    for (;;) {
        int32_t v = g_count.load();
        if (v > 0) {
            if (g_count.compare_exchange_strong(v, v - 1)) ++g_got, ++g_steps;
            continue;
        }
        if (!g_givers.load()) return;
        // WaitIfLessThan 1: refused where one has come meanwhile. (The last giver's signal may come before this wait.)
        const uint32_t got = svc(0x34, at(g_count), 0, 1, uint64_t(int64_t(1 + r.below(2'000'000))));
        expect(got == 0 || got == kTimedOut || got == kInvalidState, "an arbiter's wait ends for a reason");
    }
}

// Events: each of three told in turn, one thread waits for any of them, and takes back exactly what was told.
struct Bell {
    uint32_t write = 0, read = 0;
    std::atomic<int> rung{0}, heard{0};
} g_bells[3];
std::atomic<bool> g_all_rung{false};
void ring(CPU& c) {
    Random r{uint32_t(c.x[0]) + 77};
    Bell& b = g_bells[c.x[0] % 3];
    for (int k = 1; k <= kRings; ++k) {
        b.rung = k;
        expect(svc(0x11, b.write) == 0, "an event is signalled");
        // The next one only once this was heard: an event holds one ring, and one lost is never made up for.
        while (b.heard.load() != k) svc(0x0B, r.below(2) ? 0 : 1000);
    }
}
void listen(CPU&) {
    uint32_t handles[3] = {g_bells[0].read, g_bells[1].read, g_bells[2].read};
    for (int left = 3 * kRings; left;) {
        uint64_t out[2];
        const uint32_t r = svc(0x18, 0, at(handles), 3, uint64_t(-1), out);
        if (r == kCancelled) continue;  // (asked for by meddle())
        expect(r == 0 && out[0] < 3, "one of the events");
        Bell& b = g_bells[out[0] % 3];
        expect(svc(0x17, b.read) == 0, "it was signalled");
        expect(b.rung.load() == b.heard.load() + 1, "told once, heard once");
        ++b.heard, ++g_steps;
        --left;
    }
    g_all_rung = true;
}
void meddle(CPU& c) {  // cancels the listener's waits, which must cost no ring
    while (!g_all_rung) {
        svc(0x19, uint32_t(c.x[0]));
        svc(0x0B, 200'000);
        c.x[0] = nx::t_self->ctx.x[19];
    }
}
void meddle_start(CPU& c) {
    c.x[19] = c.x[0];
    meddle(c);
}

// Events signalled and cleared again at once (nn::os::SignalSystemEvent, then ClearSystemEvent): who waits at that moment has
// been told, however late it gets to run. And which of its handles it was.
std::atomic<int> g_pulses{0};
std::atomic<uint32_t> g_pulsed{99};
void await_pulse(CPU& c) {
    uint32_t handles[3] = {g_bells[0].read, g_bells[1].read, g_bells[2].read};
    const int64_t limit = c.x[0] ? int64_t(20'000'000'000) : -1;
    uint64_t out[2];
    const uint32_t r = svc(0x18, 0, at(handles), 3, uint64_t(limit), out);
    if (r == 0) g_pulsed = uint32_t(out[0]);
    ++g_pulses, ++g_steps;
}
// Until each of them waits in the kernel.
void until_waiting(size_t first) {
    for (size_t k = first; k < g_threads.size(); ++k) {
        const auto t = std::dynamic_pointer_cast<nx::KThread>(nx::handle_get(g_threads[k]));
        for (bool waits = false; !waits;) {
            {
                const std::lock_guard lk(nx::kstate::g_k);
                waits = !t->wait_handles.empty();
            }
            if (!waits) std::this_thread::yield();
        }
    }
}

}  // namespace

int main() {
    std::thread([] {
        uint64_t seen = 0;
        for (int still = 0; still < 200; ++still) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (const uint64_t now = g_steps.load(); now != seen) seen = now, still = 0;
        }
        std::printf("FAIL %s: no thread has gone on for 20 seconds (a wake was lost)\n", g_part.load());
        std::fflush(stdout);
        std::_Exit(1);
    }).detach();
    nx::create_main_thread(0x10000);

    g_part = "mutex and condition variable";
    q.left_to_take = kPairs * kEach;
    run(put, kPairs), run(take, kPairs, 100);
    join();
    expect(q.held == 0 && q.taken_sum == uint64_t(kPairs) * kEach && q.put_sum == uint64_t(kPairs) * kEach * (kEach + 1) / 2,
           "all that was put was taken");
    expect(q.m.word.load() == 0 && !q.room.word.load() && !q.filled.word.load(), "nobody is marked as waiting at the end");

    g_part = "two threads in turn";
    run(rally, 8);
    join();
    for (const Table& t : g_tables) expect(t.turns == 2 * kEach, "every turn was taken");

    g_part = "address arbiter";
    g_givers = 3;
    run(give, 3), run(get, 4, 50);
    join();
    expect(g_given == 3 * kEach && g_got == g_given && g_count.load() == 0, "each count given is taken once");

    g_part = "events";
    for (Bell& b : g_bells) {
        uint64_t out[2];
        expect(svc(0x45, 0, 0, 0, 0, out) == 0, "an event is made");
        b.write = uint32_t(out[0]), b.read = uint32_t(out[1]);
    }
    run(listen, 1);
    run(meddle_start, 1, g_threads.front());
    run(ring, 3);
    join();
    g_part = "events cleared at once";
    for (int k = 0; k < 60; ++k) {
        const size_t which = size_t(k % 3);
        g_pulses = 0, g_pulsed = 99;
        run(await_pulse, 2);
        until_waiting(0);
        {
            const std::lock_guard lk(nx::kstate::g_k);  // (the waiters can't run in between: as when the computer is busy)
            svc(0x11, g_bells[which].write);
            svc(0x12, g_bells[which].write);
        }
        join();
        expect(g_pulses == 2 && g_pulsed == which, "a signal cleared at once is still told, and which event it was");
        uint32_t list[1] = {g_bells[which].read};
        expect(svc(0x18, 0, at(list), 1, 0) == kTimedOut, "and leaves the event as it was cleared");
    }

    const auto left = nx::kernel_counts();
    expect(left.handles == 1 + 6, "every thread's handle is gone, the events' and the main thread's are left");

    if (g_faults) return 1;
    std::puts("kernel_waits_test: passed");
    std::fflush(stdout);
    std::_Exit(0);
}
