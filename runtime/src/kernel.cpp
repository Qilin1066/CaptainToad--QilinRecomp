// A small Horizon kernel: handles, threads, synchronization (mutex/condvar/address arbitration), events,
// memory and GetInfo. Services (IPC) live in ipc.cpp.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif

#include "kernel_state.h"
#include <qilin/rt/long_frame.hpp>
#include "kernel_tls.hpp"
#include "platform.hpp"
#include "guest_clock.hpp"
#include "guest_sched.h"
#include "wait_queues.hpp"

namespace nx {

constinit thread_local KThread* t_self = nullptr;

namespace kstate {  // kernel_state.h

std::recursive_mutex g_k;
std::mutex g_map_lock;  // svcMapMemory / svcUnmapMemory, each check and change at once

// Every page of [addr, addr + size) in `state` (vm_query's blocks).
static bool range_in_state(uint64_t addr, uint64_t size, uint32_t state) {
    for (uint64_t at = addr; at < addr + size;) {
        const VmInfo b = vm_query(at);
        if (b.state != state || b.addr + b.size <= at) return false;
        at = b.addr + b.size;
    }
    return true;
}
std::atomic<uint64_t> g_next_thread_id{0x50};
std::atomic<uint64_t> g_heap_size{0};

std::mutex g_all_lock;
std::vector<std::weak_ptr<KThread>> g_all;

}  // namespace kstate

using namespace kstate;

namespace {
constexpr uint32_t kFirstHandle = 0x10000;
std::unordered_map<uint32_t, std::shared_ptr<KObject>> g_handles;
uint32_t g_next_handle = kFirstHandle;
}  // namespace

uint32_t handle_add(std::shared_ptr<KObject> o) {
    std::lock_guard lk(g_k);
    if (g_handles.size() == kHandleWaitMask - kFirstHandle) fatal("out of guest kernel handles");
    while (true) {
        const uint32_t h = g_next_handle++;
        if (g_next_handle == kHandleWaitMask) g_next_handle = kFirstHandle;
        if (g_handles.try_emplace(h, std::move(o)).second) return h;
    }
}

std::shared_ptr<KObject> handle_get(uint32_t h) {
    std::lock_guard lk(g_k);
    if (h == kPseudoCurrentThread && t_self) return t_self->self.lock();
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second;
}

void handle_close(uint32_t h) {
    std::lock_guard lk(g_k);
    g_handles.erase(h);
}

namespace {
// The two handles of an event share a notification queue. Threads use their
// own identity. The wait holds a reference to each object until unregistering.
detail::WaitQueues<KThread> g_sync_waiters;

uint64_t sync_identity(const KObject& object) {
    const EventState* event = object.event_state();
    return event ? reinterpret_cast<uint64_t>(event) : reinterpret_cast<uint64_t>(&object);
}

void notify_sync(uint64_t identity) {
    g_sync_waiters.visit(identity, [identity](KThread& thread) {
        // Horizon ends the wait here, with this object: it may be cleared again before the thread runs.
        if (!thread.told) thread.told = identity;
        thread.cv.notify_one();
        sched::ready(thread);
    });
}

void notify_thread_exit(const KThread& thread) {
    notify_sync(sync_identity(thread));
}
}  // namespace

void signal_event(EventState& event) {
    std::lock_guard lk(g_k);
    event.signaled = true;
    notify_sync(reinterpret_cast<uint64_t>(&event));
}

void clear_event(EventState& event) {
    std::lock_guard lk(g_k);
    event.signaled = false;
}


uint64_t heap_size() { return g_heap_size.load(std::memory_order_relaxed); }

KernelCounts kernel_counts() {
    KernelCounts k;
    {
        std::lock_guard lk(g_k);
        k.handles = g_handles.size();
    }
    {
        std::lock_guard al(g_all_lock);
        for (const std::weak_ptr<KThread>& w : g_all) k.threads_live += w.expired() ? 0 : 1;
    }
    k.threads_made = g_next_thread_id.load(std::memory_order_relaxed) - 0x50;
    k.region_bytes = kernel_region_used();
    return k;
}

CPU& current_cpu() { return t_self->ctx; }

uint64_t system_tick() {  // 19.2 MHz
#if TOAD_REPLAY
    if (replay::active()) return replay::system_tick();  // a replay's fixed clock
#endif
    static const uint64_t start = plat::monotonic_ns();
    static GuestClock clock;  // (the time the computer sleeps left out)
    const uint64_t ns = uint64_t(clock.read(int64_t(plat::monotonic_ns() - start)));
    return ns / 1000 * 192 / 10 + (ns % 1000) * 192 / 10000;
}

static void hle_get_system_tick(CPU& c) {
    c.x[0] = system_tick();
    if (t_self) sched::tick_read(*t_self);
}
NX_HLE("_ZN2nn2os13GetSystemTickEv", hle_get_system_tick);

// Keep long timeouts at the latest representable deadline.
static std::chrono::steady_clock::time_point steady_after(int64_t ns) {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto wait = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(std::max<int64_t>(0, ns)));
    const auto latest = Clock::time_point::max();
    return now > latest - wait ? latest : now + wait;
}

// ---- waiting --------------------------------------------------------------------------------------------------

// Wait (with g_k held) until `self->wake` or timeout (ns, <0 = forever). Returns false on timeout.
static bool block(std::unique_lock<std::recursive_mutex>& lk, KThread* self, int64_t timeout_ns) {
    const qilin::rt::Waiting waiting(qilin::rt::WaitFor::thread);
    if (sched::on()) {
        // Parked until woken for this wait or timed out: a turn handed over for another reason (a cancel's
        // sched::ready, say) must not return as if the mutex or condition had been passed to this thread.
        const uint64_t deadline = sched::deadline_after(timeout_ns);
        while (!self->wake)
            if (!sched::park(lk, *self, deadline)) break;  // (false: the deadline came)
        return self->wake;
    }
    if (timeout_ns < 0) {
        self->cv.wait(lk, [&] { return self->wake; });
        return true;
    }
    auto until = steady_after(timeout_ns);
    return self->cv.wait_until(lk, until, [&] { return self->wake; });
}

// Wake a blocked thread (with g_k held).
static void wake(KThread* t) {
    t->wake = true;
    t->wait_result = 0;
    t->cv.notify_one();
    sched::ready(*t);
}

namespace {
detail::WaitQueues<KThread> g_mutex_waiters, g_cv_waiters, g_addr_waiters;
}

static std::atomic_ref<uint32_t> word(uint64_t a) { return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(a)); }
static uint32_t load32(uint64_t a) { return word(a).load(); }
static void store32(uint64_t a, uint32_t v) { word(a).store(v); }
static bool cas32(uint64_t a, uint32_t expected, uint32_t v) { return word(a).compare_exchange_strong(expected, v); }

// Hand the mutex at `addr` to its next waiter (or clear it).
static void unlock_mutex(uint64_t addr) {
    KThread* next = g_mutex_waiters.pop(addr);
    if (!next) {
        store32(addr, 0);
        return;
    }
    store32(addr, next->wait_tag | (g_mutex_waiters.size(addr) ? kHandleWaitMask : 0));
    wake(next);
}

// ---- svc implementations --------------------------------------------------------------------------------------

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    std::unique_lock lk(g_k);
    KThread* self = t_self;
    if (load32(addr) != (owner | kHandleWaitMask)) return 0;
    self->wake = false;
    self->wait_mutex = addr;
    self->wait_tag = tag;
    g_mutex_waiters.push(addr, self, self->prio);
    block(lk, self, -1);
    return self->wait_result;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    std::unique_lock lk(g_k);
    unlock_mutex(addr);
    return 0;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    std::unique_lock lk(g_k);
    KThread* self = t_self;
    // The condvar is marked as waited on, and this thread queued, BEFORE the mutex is released. A signaller checks
    // that mark in guest code without a system call: released first, another thread could take the mutex, change the
    // state, see no waiter, skip svcSignalProcessWideKey, and this thread slept forever (a lost wake: the rare hang
    // at boot, the main thread waiting on a mutex).
    self->wake = false;
    self->wait_mutex = mutex;
    self->wait_key = key;
    self->wait_tag = tag;
    self->wait_result = 0;
    g_cv_waiters.push(key, self, self->prio);
    store32(key, 1);
    unlock_mutex(mutex);
    if (block(lk, self, timeout)) return self->wait_result;
    // A timeout after a signal already moved this thread to the mutex queue does not count: the signal was taken, so
    // the thread waits (without a time limit) to be handed the mutex, as on Horizon. Returning "timed out" there lost
    // the signal.
    if (g_mutex_waiters.contains(mutex, self)) {
        block(lk, self, -1);
        return self->wait_result;
    }
    // Timed out (not handed the mutex): leave the condvar, or the mutex queue a signal moved us to, and return
    // without the mutex. Like Horizon: the SDK re-locks it itself (TimedWait -> InternalCriticalSection::Enter);
    // returning with it held made that Enter wait on ourselves forever.
    g_cv_waiters.erase(key, self);
    if (!g_cv_waiters.size(key)) store32(key, 0);
    return 0xEA01;
}

static uint32_t svc_signal_process_wide_key(uint64_t key, int32_t count) {
    std::unique_lock lk(g_k);
    for (int n = 0; count <= 0 || n < count; ++n) {
        KThread* t = g_cv_waiters.pop(key);
        if (!t) break;
        // Try to give it the mutex right away.
        for (;;) {
            uint32_t v = load32(t->wait_mutex);
            if (v == 0) {
                if (!cas32(t->wait_mutex, 0, t->wait_tag)) continue;
                wake(t);
                break;
            }
            if (!(v & kHandleWaitMask) && !cas32(t->wait_mutex, v, v | kHandleWaitMask)) continue;
            g_mutex_waiters.push(t->wait_mutex, t, t->prio);
            break;
        }
    }
    if (!g_cv_waiters.size(key)) store32(key, 0);
    return 0;
}

// NX_TRACE_ADDR=<hex>: log every wait on and signal to that address (lost wakeups in the guest's sync objects).
static uint64_t trace_addr() {
    static uint64_t a = [] {
        const char* e = std::getenv("NX_TRACE_ADDR");
        return e ? std::strtoull(e, nullptr, 16) : 0ull;
    }();
    return a;
}

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    if (addr == trace_addr())
        log("arb: thread %x waits on %llx type %u value %d (memory %d) timeout %lld", t_self ? t_self->handle : 0,
            (unsigned long long)addr, type, value, int32_t(load32(addr)), (long long)timeout);
    std::unique_lock lk(g_k);
    KThread* self = t_self;
    int32_t cur = int32_t(load32(addr));
    switch (type) {
        case 0:  // WaitIfLessThan
            if (!(cur < value)) return 0xFA01;
            break;
        case 1:  // DecrementAndWaitIfLessThan
            // Against the guest's own atomic instructions on the word, which take no kernel lock.
            for (;;) {
                if (!(cur < value)) return 0xFA01;
                if (cas32(addr, uint32_t(cur), uint32_t(cur) - 1u)) break;
                cur = int32_t(load32(addr));
            }
            break;
        case 2:  // WaitIfEqual
            if (cur != value) return 0xFA01;
            break;
        default:
            return 0xF001;
    }
    if (timeout == 0) return 0xEA01;
    self->wake = false;
    self->wait_addr = addr;
    self->wait_result = 0;
    g_addr_waiters.push(addr, self, self->prio);
    if (!block(lk, self, timeout)) {
        g_addr_waiters.erase(addr, self);
        return 0xEA01;
    }
    return self->wait_result;
}

static void wake_addr(uint64_t addr, int32_t count) {
    for (int n = 0; count <= 0 || n < count; ++n) {
        KThread* t = g_addr_waiters.pop(addr);
        if (!t) break;
        wake(t);
    }
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    if (addr == trace_addr())
        log("arb: thread %x signals %llx type %u value %d count %d (memory %d)", t_self ? t_self->handle : 0,
            (unsigned long long)addr, type, value, count, int32_t(load32(addr)));
    std::unique_lock lk(g_k);
    switch (type) {
        case 0:  // Signal
            break;
        case 1:  // SignalAndIncrementIfEqual
            if (!cas32(addr, uint32_t(value), uint32_t(value) + 1u)) return 0xFA01;
            break;
        case 2: {  // SignalAndModifyByWaitingCountIfEqual
            const size_t waiters = g_addr_waiters.size(addr);
            const uint32_t old = uint32_t(value);
            uint32_t updated = old;
            if (count <= 0)
                updated = waiters ? old - 2u : old + 1u;
            else if (waiters)
                updated = waiters <= size_t(count) ? old - 1u : old;
            else
                updated = old + 1u;
            if (!cas32(addr, old, updated)) return 0xFA01;
            break;
        }
        default:
            return 0xF001;
    }
    wake_addr(addr, count);
    return 0;
}

static uint32_t svc_wait_synchronization(CPU& c, uint64_t handles, int32_t count, int64_t timeout) {
    if (count < 0 || (count && (!handles || uint64_t(count) * 4 > UINT64_MAX - handles))) return 0xF001;
    if (count > 0x40) return 0xEE01;  // OutOfRange: Horizon waits on at most 64 handles
    std::unique_lock lk(g_k);
    if (count == 1) {  // nearly every wait: what is signalled, or only asked, needs no lists and no clock
        const auto o = handle_get(ld<uint32_t>(handles));
        if (!o) return 0xE401;
        if (o->signaled()) {
            c.x[1] = 0;
            o->consume();
            return 0;
        }
        if (timeout == 0) return 0xEA01;
    }
    std::vector<std::shared_ptr<KObject>> objs;
    std::vector<uint32_t> numbers;
    objs.reserve(size_t(count));
    numbers.reserve(size_t(count));
    for (int i = 0; i < count; i++) {
        const uint32_t handle = ld<uint32_t>(handles + 4 * uint64_t(i));
        auto o = handle_get(handle);
        if (!o) return 0xE401;  // invalid handle
        objs.push_back(std::move(o));
        numbers.push_back(handle);
    }
    KThread* self = t_self;
    self->told = 0;
    auto ready = [&]() -> int {
        for (int i = 0; i < count; i++)
            if (objs[i]->signaled()) return i;
        return -1;
    };
    // The object whose signal ended the wait, whatever has become of it since.
    auto signalled = [&]() -> int {
        for (int i = 0; i < count; i++)
            if (sync_identity(*objs[i]) == self->told) return i;
        return -1;
    };
    auto until = steady_after(timeout < 0 ? 0 : timeout);
    const uint64_t deadline = sched::deadline_after(timeout);
    std::vector<uint64_t> identities;
    struct Leave {
        const std::vector<uint64_t>& identities;
        KThread& thread;
        size_t registered = 0;
        ~Leave() {
            for (size_t i = 0; i < registered; ++i) g_sync_waiters.erase(identities[i], &thread);
            if (registered) thread.wait_handles.clear();
        }
    } leave{identities, *self};
    for (;;) {
        const int i = self->told ? signalled() : ready();
        if (i >= 0) {
            c.x[1] = uint32_t(i);
            objs[i]->consume();
            return 0;
        }
        // Horizon's order: a poll (timeout 0) times out and leaves a pending cancel for the next real wait.
        if (timeout == 0) return 0xEA01;
        if (self->cancel) {
            self->cancel = false;
            return 0xEC01;
        }
        if (!leave.registered && !objs.empty()) {
            identities.reserve(objs.size());
            for (const auto& object : objs) identities.push_back(sync_identity(*object));
            std::ranges::sort(identities);
            identities.erase(std::unique(identities.begin(), identities.end()), identities.end());
            for (uint64_t identity : identities) {
                g_sync_waiters.push(identity, self);
                ++leave.registered;
            }
            self->wait_handles = std::move(numbers);
        }
        const qilin::rt::Waiting waiting(qilin::rt::WaitFor::thread);
        if (sched::on()) {
            if (!sched::park(lk, *self, deadline) && !self->told && !self->cancel) return 0xEA01;
        } else if (timeout < 0)
            self->cv.wait(lk);
        else if (self->cv.wait_until(lk, until) == std::cv_status::timeout && !self->told && !self->cancel)
            return 0xEA01;
    }
}

// ---- threads --------------------------------------------------------------------------------------------------

namespace {
TlsPool& tls_pool() {
    static TlsPool pool([](uint64_t size) { return kernel_alloc(size); });
    return pool;
}
}  // namespace

KThread::~KThread() {
    // A thread started and not ended (its handle closed while it runs) may still use its TLS: that memory stays out.
    if (!started || exited) tls_pool().release({tls, tls_block});
}

// Threads running on a host thread, held from StartThread to their end (g_k): the game may close a thread's handle
// while it runs (a detached thread), which freed the KThread its host thread still ran on.
static std::unordered_map<const KThread*, std::shared_ptr<KThread>> g_running;

// g_k held. The last reference may be what's returned: drop it after g_k.
static std::shared_ptr<KThread> stop_running(const KThread* t) {
    const auto it = g_running.find(t);
    if (it == g_running.end()) return {};
    std::shared_ptr<KThread> kept = std::move(it->second);
    g_running.erase(it);
    return kept;
}

static void thread_main(void* p) {
    KThread* t = static_cast<KThread*>(p);
    t_self = t;
    t->host_tid = plat::current_thread_id();
    char name[16];
    std::snprintf(name, sizeof name, "g%llx", (unsigned long long)t->id);
    plat::set_thread_name(name);
    plat::game_thread();
    sched::enter(*t);
    call(t->ctx, t->entry);
    // Returning from the entry point is like svcExitThread.
    std::shared_ptr<KThread> kept;
    {
        std::lock_guard lk(g_k);
        t->exited = true;
        notify_thread_exit(*t);
        sched::leave(*t);
        kept = stop_running(t);
    }
    t_self = nullptr;
}

static std::shared_ptr<KThread> new_thread(uint64_t entry, uint64_t arg, uint64_t sp, int prio, int core) {
    auto t = std::make_shared<KThread>();
    t->self = t;
    t->id = g_next_thread_id++;
    t->entry = entry;
    t->prio = prio;
    t->core = core;
    t->ideal_core = core;
    t->affinity = 1ull << core;
    // One TLS page per thread (0x200 used), and its static TLS block (what rtld and the libc provide on Horizon): the
    // thread pointer, stored at TLS region +0x1F0 where nn::os loads TPIDR_EL0 from. main's static TLS starts at
    // tp+0x10. Both zeroed, from threads gone where there are any (kernel_tls.hpp).
    const TlsPool::Pages pages = tls_pool().acquire();
    t->tls = pages.region;
    t->tls_block = pages.block;
    const uint64_t block = pages.block;
    init_tls_block(block);  // main's .tdata initial values; the rest is .tbss, zero
    st<uint64_t>(t->tls + 0x1F0, block);
    t->ctx.tpidr = block;
    t->ctx.x[0] = arg;
    t->ctx.x[31] = sp;
    t->ctx.tpidrro = t->tls;
    t->handle = handle_add(t);
    std::lock_guard al(g_all_lock);
    // A thread gone (exited, its handle closed) leaves only its weak pointer here, which keeps the object's memory
    // (made with make_shared: one block): the game's threads that come and go would add up over a long session.
    std::erase_if(g_all, [](const std::weak_ptr<KThread>& w) { return w.expired(); });
    g_all.push_back(t);
    return t;
}

uint32_t create_main_thread(uint64_t stack_size) {
    uint64_t stack = kernel_alloc(stack_size);
    vm_set(stack, stack_size, kMemStack, 3);
    auto t = new_thread(0, 0, stack + stack_size, 44, 0);
    t->started = true;
    t_self = t.get();
    t->host_tid = plat::current_thread_id();
    sched::start_main(*t);
    return t->handle;
}


// ---- dispatch -------------------------------------------------------------------------------------------------

static void write_meminfo(uint64_t p, const VmInfo& v) {
    st<uint64_t>(p + 0, v.addr);
    st<uint64_t>(p + 8, v.size);
    st<uint32_t>(p + 16, v.state);
    st<uint32_t>(p + 20, 0);  // attribute
    st<uint32_t>(p + 24, v.perm);
    st<uint32_t>(p + 28, 0);
    st<uint32_t>(p + 32, 0);
    st<uint32_t>(p + 36, 0);
}

void svc(CPU& c, uint32_t imm, uint64_t pc) {
    if (g_trace) log("svc %#x from %s", imm, describe(pc).c_str());
    uint32_t rc = 0;
    switch (imm) {
        case 0x01: {  // SetHeapSize(size) -> addr
            uint64_t size = c.x[1];
            if (size % 0x200000 || size > kHeapMax) {  // InvalidSize: whole 2 MiB blocks, below the heap's limit
                rc = 0xCA01;
                break;
            }
            const std::lock_guard lock(g_k);
            const uint64_t old_size = g_heap_size.load(std::memory_order_relaxed);
            if (size == old_size) {
                c.x[1] = kHeapBase;
                break;
            }
            if (size > old_size) {
                if (!commit(kHeapBase + old_size, size - old_size)) {
                    rc = 0x10801;  // Horizon: memory resource limit reached
                    break;
                }
            } else if (size < old_size) {
                // svcSetHeapSize releases the tail when the guest shrinks its heap. Leaving it committed made
                // Windows PrivateUsage retain the old high-water mark even after the game returned heap memory.
                decommit(kHeapBase + size, old_size - size);
            }
            vm_set(kHeapBase, kHeapMax, kMemInaccessible, 0);
            if (size) vm_set(kHeapBase, size, kMemHeap, 3);
            g_heap_size.store(size, std::memory_order_relaxed);
            c.x[1] = kHeapBase;
            log("memory: guest heap changed %.2f -> %.2f GiB", double(old_size) / (1ull << 30),
                double(size) / (1ull << 30));
            break;
        }
        case 0x02:  // SetMemoryPermission
        case 0x03:  // SetMemoryAttribute
            break;
        case 0x04: {  // MapMemory(dst, src, size): src becomes inaccessible, so a copy behaves the same
            uint64_t dst = c.x[0], src = c.x[1], size = c.x[2];
            // One map at a time, and only into free pages of the stack region, as Horizon checks: nn::os picks
            // a random place for each thread's stack and takes the kernel's refusal as "try another"; two
            // threads made at once could otherwise both be given overlapping stacks (and one copied over the other).
            const std::lock_guard map_lock(g_map_lock);
            if ((dst | src | size) & 0xFFF || size == 0) {
                rc = size == 0 || (size & 0xFFF) ? 0xCA01 : 0xCC01;  // InvalidSize, InvalidAddress
                break;
            }
            if (dst + size < dst || dst - kStackBase >= kStackSize || dst + size - kStackBase > kStackSize) {
                rc = 0xDC01;  // InvalidMemoryRegion
                break;
            }
            if (!range_in_state(dst, size, kMemFree)) {
                rc = 0xD401;  // InvalidCurrentMemory
                break;
            }
            if (!commit(dst, size)) {  // (logged): Horizon's answer, not a copy into pages that are not there
                rc = 0x10801;
                break;
            }
            std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<void*>(src), size);
            vm_set(dst, size, kMemStack, 3);
            break;
        }
        case 0x05: {  // UnmapMemory(dst, src, size)
            uint64_t dst = c.x[0], src = c.x[1], size = c.x[2];
            const std::lock_guard map_lock(g_map_lock);
            if ((dst | src | size) & 0xFFF || size == 0) {
                rc = size == 0 || (size & 0xFFF) ? 0xCA01 : 0xCC01;
                break;
            }
            if (!range_in_state(dst, size, kMemStack)) {  // only what MapMemory mapped (not a live heap)
                rc = 0xD401;
                break;
            }
            std::memcpy(reinterpret_cast<void*>(src), reinterpret_cast<void*>(dst), size);
            decommit(dst, size);
            vm_set(dst, size, kMemFree, 0);
            break;
        }
        case 0x06: {  // QueryMemory(meminfo*, pageinfo*, addr)
            write_meminfo(c.x[0], vm_query(c.x[2]));
            c.x[1] = 0;
            break;
        }
        case 0x07:
            log("svcExitProcess");
            plat::exit_guest();
        case 0x08: {  // CreateThread(entry x1, arg x2, stack_top x3, prio w4, core w5) -> handle
            const int32_t prio = int32_t(c.x[4]);
            int32_t core = int32_t(c.x[5]);
            if (prio < 0 || prio > 63) {
                rc = 0xE001;  // InvalidPriority
                break;
            }
            if (core == -2) core = 0;  // the process's default core (main.npdm's), not -2 reported back later
            if (core < 0 || core > 3) {
                rc = 0xE201;  // InvalidCoreId
                break;
            }
            auto t = new_thread(c.x[1], c.x[2], c.x[3], prio, core);
            c.x[1] = t->handle;
            if (g_trace) log("CreateThread %s handle %x", describe(t->entry).c_str(), t->handle);
            break;
        }
        case 0x09: {  // StartThread(handle)
            auto t = std::dynamic_pointer_cast<KThread>(handle_get(uint32_t(c.x[0])));
            if (!t) {
                rc = 0xE401;
                break;
            }
            {
                std::lock_guard lk(g_k);
                if (t->started) {
                    rc = 0xFA01;  // InvalidState
                    break;
                }
                g_running.emplace(t.get(), t);
                t->started = true;
                sched::start(*t);  // In a replay the new thread queues after threads already waiting for a turn.
            }
            plat::start_thread(thread_main, t.get(), 64ull << 20);  // host stack: recompiled calls nest deeply
            break;
        }
        case 0x0A: {  // ExitThread
            {
                // The lock must be released before the host thread ends: pthread_exit runs no C++ destructors on
                // macOS, so a lock_guard alive across it would keep the kernel locked for good.
                std::shared_ptr<KThread> kept;
                {
                    std::lock_guard lk(g_k);
                    t_self->exited = true;
                    notify_thread_exit(*t_self);
                    sched::leave(*t_self);
                    kept = stop_running(t_self);
                }
                t_self = nullptr;
            }  // (kept goes here: ExitThread and pthread_exit run no destructors)
            plat::exit_thread();
        }
        case 0x0B: {  // SleepThread(ns)
            int64_t ns = int64_t(c.x[0]);
            if (sched::on()) {  // a replay: the guest's time, and a turn for the others
                sched::sleep(*t_self, ns);
                return;
            }
            if (ns > 0) {
                plat::sleep_ns(ns);
                return;
            }
            plat::yield();
            return;
        }
        case 0x0C: {  // GetThreadPriority(handle) -> prio
            auto t = std::dynamic_pointer_cast<KThread>(handle_get(uint32_t(c.x[1])));
            if (!t) {
                rc = 0xE401;
                break;
            }
            c.x[1] = uint32_t(t->prio.load(std::memory_order_relaxed));
            break;
        }
        case 0x0D: {  // SetThreadPriority(handle, prio)
            auto t = std::dynamic_pointer_cast<KThread>(handle_get(uint32_t(c.x[0])));
            if (!t) {
                rc = 0xE401;
                break;
            }
            if (int64_t(int32_t(c.x[1])) < 0 || int32_t(c.x[1]) > 63) {
                rc = 0xE001;
                break;
            }
            {
                const std::lock_guard lk(g_k);
                const int prio = int(c.x[1]);
                t->prio.store(prio, std::memory_order_relaxed);
                // (Where it isn't waiting now, it isn't in the queue: nothing.)
                g_mutex_waiters.reprioritize(t->wait_mutex, t.get(), prio);
                g_cv_waiters.reprioritize(t->wait_key, t.get(), prio);
                g_addr_waiters.reprioritize(t->wait_addr, t.get(), prio);
            }
            break;
        }
        case 0x0E: {  // GetThreadCoreMask(handle) -> ideal core, affinity mask (as SetThreadCoreMask left them)
            auto t = std::dynamic_pointer_cast<KThread>(handle_get(uint32_t(c.x[2])));
            if (!t) {
                rc = 0xE401;
                break;
            }
            c.x[1] = uint32_t(t->ideal_core.load(std::memory_order_relaxed));
            c.x[2] = t->affinity.load(std::memory_order_relaxed);
            break;
        }
        case 0x0F:  // SetThreadCoreMask(handle, ideal core, mask)
            rc = set_thread_core_mask(uint32_t(c.x[0]), int32_t(c.x[1]), c.x[2]);
            break;
        case 0x10:  // GetCurrentProcessorNumber
            c.x[0] = t_self ? uint32_t(std::max(t_self->core.load(std::memory_order_relaxed), 0)) : 0;
            return;
        case 0x11: {  // SignalEvent(handle)
            auto e = std::dynamic_pointer_cast<KEvent>(handle_get(uint32_t(c.x[0])));
            if (!e || !e->writable) {  // only the writable end signals
                rc = 0xE401;
                break;
            }
            signal_event(*e->state);
            break;
        }
        case 0x12:    // ClearEvent(handle)
        case 0x17: {  // ResetSignal(handle)
            auto e = std::dynamic_pointer_cast<KEvent>(handle_get(uint32_t(c.x[0])));
            if (!e) {
                rc = 0xE401;
                break;
            }
            std::lock_guard lk(g_k);
            if (imm == 0x17 && e->writable) {  // ResetSignal takes the readable end
                rc = 0xE401;
                break;
            }
            if (imm == 0x17 && !e->state->signaled) rc = 0xFA01;
            e->state->signaled = false;
            break;
        }
        case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
            auto s = std::dynamic_pointer_cast<KSharedMemory>(handle_get(uint32_t(c.x[0])));
            if (!s) {
                rc = 0xE401;
                break;
            }
            rc = map_shared_memory(*s, c.x[1], c.x[2]);
            break;
        }
        case 0x14:  // UnmapSharedMemory(handle, addr, size): the service keeps its view, so the pages stay
            if (!std::dynamic_pointer_cast<KSharedMemory>(handle_get(uint32_t(c.x[0])))) rc = 0xE401;
            break;
        case 0x15: {  // CreateTransferMemory(addr x1, size x2, perm w3) -> handle
            // Page-aligned memory and a permission of none, read or read-write, as Horizon checks.
            if ((c.x[1] | c.x[2]) & 0xFFF || c.x[2] == 0) {
                rc = c.x[2] == 0 || (c.x[2] & 0xFFF) ? 0xCA01 : 0xCC01;  // InvalidSize, InvalidAddress
                break;
            }
            if (const uint32_t perm = uint32_t(c.x[3]); perm != 0 && perm != 1 && perm != 3) {
                rc = 0xD801;  // InvalidNewMemoryPermission
                break;
            }
            auto tm = std::make_shared<KTransferMemory>();
            tm->addr = c.x[1];
            tm->size = c.x[2];
            c.x[1] = handle_add(tm);
            break;
        }
        case 0x16:  // CloseHandle
            // (An unknown handle is closed without complaint: some services' handles, as sm hands them out for
            // services the runtime answers itself, aren't in the table, and the SDK aborts on a failed close.)
            if (uint32_t(c.x[0]) != kPseudoCurrentThread) handle_close(uint32_t(c.x[0]));
            break;
        case 0x18:  // WaitSynchronization(out idx, handles x1, count w2, timeout x3)
            rc = svc_wait_synchronization(c, c.x[1], int32_t(c.x[2]), int64_t(c.x[3]));
            break;
        case 0x19: {  // CancelSynchronization(thread handle)
            auto t = std::dynamic_pointer_cast<KThread>(handle_get(uint32_t(c.x[0])));
            std::lock_guard lk(g_k);
            if (!t) rc = 0xE401;
            if (t) {
                t->cancel = true;
                t->cv.notify_one();
                sched::ready(*t);
            }
            break;
        }
        case 0x1A:
            rc = svc_arbitrate_lock(uint32_t(c.x[0]), c.x[1], uint32_t(c.x[2]));
            break;
        case 0x1B:
            rc = svc_arbitrate_unlock(c.x[0]);
            break;
        case 0x1C:
            rc = svc_wait_process_wide_key(c.x[0], c.x[1], uint32_t(c.x[2]), int64_t(c.x[3]));
            break;
        case 0x1D:
            rc = svc_signal_process_wide_key(c.x[0], int32_t(c.x[1]));
            break;
        case 0x1E:  // GetSystemTick
            c.x[0] = system_tick();
            if (t_self) sched::tick_read(*t_self);
            return;
        case 0x1F: {  // ConnectToNamedPort(name x1) -> handle
            rc = ipc_connect(reinterpret_cast<const char*>(c.x[1]), c.x[1] ? &c.x[1] : nullptr);
            break;
        }
        case 0x21:  // SendSyncRequest(handle)
            rc = ipc_request(c, uint32_t(c.x[0]), t_self->tls, 0x100);
            break;
        case 0x22:  // SendSyncRequestWithUserBuffer(buf, size, handle)
            rc = ipc_request(c, uint32_t(c.x[2]), c.x[0], c.x[1]);
            break;
        case 0x24:  // GetProcessId
            c.x[1] = 0x51;
            break;
        case 0x25: {  // GetThreadId(handle) -> id
            auto t = std::dynamic_pointer_cast<KThread>(handle_get(uint32_t(c.x[1])));
            if (!t) rc = 0xE401;
            c.x[1] = t ? t->id : 0;
            break;
        }
        case 0x26:  // Break(reason, arg, size)
            // Bit 31: a notification only (the SDK's diagnostics, nn::ro): the kernel returns, as with no debugger.
            if (c.x[0] & 0x80000000u) {
                log("svcBreak(%llx) notification from %s", (unsigned long long)c.x[0], describe(c.x[30]).c_str());
                c.x[0] = 0;
                break;
            }
            if (c.x[2] == 4 && c.x[1]) {
                uint32_t r = ld<uint32_t>(c.x[1]);
                log("abort with Result %#x (module %u, description %u)", r, r & 0x1FF, (r >> 9) & 0x1FFF);
            }
            backtrace(c);
            fatal("svcBreak(%llx, %llx, %llx) from %s", (unsigned long long)c.x[0], (unsigned long long)c.x[1],
                  (unsigned long long)c.x[2], describe(c.x[30]).c_str());
        case 0x27: {  // OutputDebugString(str, len)
            // (At most 64 KiB said: a guest length is not trusted with an allocation the size of it.)
            std::string s(reinterpret_cast<const char*>(c.x[0]), std::min<uint64_t>(c.x[1], 0x10000));
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            log("[guest] %s", s.c_str());
            break;
        }
        case 0x28:
            fatal("svcReturnFromException(%llx)", (unsigned long long)c.x[0]);
        case 0x29: {  // GetInfo(type w1, handle w2, sub x3) -> x1
            c.x[1] = get_info(uint32_t(c.x[1]), uint32_t(c.x[2]), c.x[3], rc);
            break;
        }
        case 0x2A:  // FlushEntireDataCache
            break;
        case 0x2C:    // MapPhysicalMemory(addr, size)
        case 0x2D: {  // UnmapPhysicalMemory(addr, size)
            // Page-aligned, and only in the alias region, as Horizon checks: an unmap anywhere else took the heap's
            // or the code's pages away from under the game.
            const uint64_t addr = c.x[0], size = c.x[1];
            const std::lock_guard map_lock(g_map_lock);
            if ((addr | size) & 0xFFF || size == 0) {
                rc = size == 0 || (size & 0xFFF) ? 0xCA01 : 0xCC01;  // InvalidSize, InvalidAddress
                break;
            }
            if (addr + size < addr || addr < kAliasBase || addr + size - kAliasBase > kAliasSize) {
                rc = 0xDC01;  // InvalidMemoryRegion
                break;
            }
            if (imm == 0x2D) {
                decommit(addr, size);
                vm_set(addr, size, kMemFree, 0);
                break;
            }
            if (!commit(addr, size)) {  // (logged)
                rc = 0x10801;
                break;
            }
            vm_set(addr, size, kMemHeap, 3);
            break;
        }
        case 0x34:
            rc = svc_wait_for_address(c.x[0], uint32_t(c.x[1]), int32_t(c.x[2]), int64_t(c.x[3]));
            break;
        case 0x35:
            rc = svc_signal_to_address(c.x[0], uint32_t(c.x[1]), int32_t(c.x[2]), int32_t(c.x[3]));
            break;
        case 0x36:  // SynchronizePreemptionState
            break;
        case 0x45: {  // CreateEvent -> write handle x1, read handle x2
            auto st = std::make_shared<EventState>();
            auto w = std::make_shared<KEvent>();
            auto r = std::make_shared<KEvent>();
            w->state = r->state = st;
            w->writable = true;
            c.x[1] = handle_add(w);
            c.x[2] = handle_add(r);
            break;
        }
        case 0x51:  // MapTransferMemory(handle, addr, size, perm)
            rc = map_transfer_memory(uint32_t(c.x[0]), c.x[1], c.x[2]);
            break;
        case 0x52:  // UnmapTransferMemory(handle, addr, size)
            rc = unmap_transfer_memory(uint32_t(c.x[0]), c.x[1], c.x[2]);
            break;
        default: {
            // NotImplemented, as Horizon answers an SVC it has no handler for (success let the caller go on with
            // whatever its output registers held). Said once per SVC number: a caller retrying it would fill the log.
            static std::array<std::atomic<bool>, 0x80> said{};
            if (!said[imm & 0x7F].exchange(true))
                log("unhandled svc %#x from %s (x0 %llx x1 %llx x2 %llx): NotImplemented", imm, describe(pc).c_str(),
                    (unsigned long long)c.x[0], (unsigned long long)c.x[1], (unsigned long long)c.x[2]);
            if (stub_report_enabled()) {
                char name[16];
                std::snprintf(name, sizeof name, "svc %#x", imm);
                stub_hit("svc", name);
            }
            rc = 0x4201;  // NotImplemented (module 1, description 33)
        }
    }
    c.x[0] = rc;
}

}  // namespace nx
