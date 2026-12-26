// Kernel objects shared by kernel.cpp and ipc.cpp.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include <string>

#include <nx/runtime.h>
#include <qilin/rt/fine_condition.hpp>

namespace nx {

struct EventState;
struct KThread;
using ReplayTimers = std::multimap<uint64_t, KThread*>;

struct KObject {
    virtual ~KObject() = default;
    virtual bool signaled() const { return false; }
    virtual void consume() {}
    virtual const EventState* event_state() const { return nullptr; }
};

struct KThread : KObject {
    ~KThread() override;  // its TLS memory back to the kernel's pool, once nothing runs on it
    std::weak_ptr<KThread> self;
    uint32_t handle = 0;
    uint64_t id = 0;
    CPU ctx{};
    uint64_t tls = 0;        // the TLS region (TPIDRRO_EL0)
    uint64_t tls_block = 0;  // the static TLS block (TPIDR_EL0)
    uint64_t entry = 0;
    int64_t host_tid = 0;
    std::atomic<int> prio{44}, core{0}, ideal_core{0};  // (core: the one it says it runs on)
    std::atomic<uint64_t> affinity{1};  // the affinity mask SetThreadCoreMask gave (GetThreadCoreMask)
    bool started = false, exited = false, cancel = false;
    // wait state (under the kernel lock)
    bool wake = false;
    uint32_t wait_result = 0;
    uint64_t wait_mutex = 0, wait_key = 0, wait_addr = 0;
    uint32_t wait_tag = 0;
    std::vector<uint32_t> wait_handles;
    uint64_t told = 0;  // of the objects it waits for, the first one signalled since it began (sync_identity; 0: none)
    qilin::rt::FineCondition cv;  // this thread's own wake-up (with the kernel lock)
    // A replay's scheduler (guest_sched.cpp; its lock): waiting for a turn, in the line for one, its deadline (ticks), and
    // whether the deadline ended the wait; tick readings in this turn.
    // Loose: it ran too long without a wait (a spin the kernel doesn't see) and the turn went on without it.
    bool sched_parked = false, sched_queued = false, sched_timed_out = false, sched_loose = false;
    std::condition_variable sched_turn;
    std::optional<ReplayTimers::iterator> sched_timer;
    uint32_t sched_reads = 0;
    std::atomic<const char*> host_fn{nullptr};  // the last host function (HLE) it called (a replay watchdog's report)
    std::atomic<uint64_t> last_hle_return{0};
    bool signaled() const override { return exited; }
};

struct EventState {
    bool signaled = false;
};

struct KEvent : KObject {
    std::shared_ptr<EventState> state;
    // svcCreateEvent's first handle: only it signals (SignalEvent), only the other ends reset (ResetSignal). The
    // events services hand out are readable ends.
    bool writable = false;
    bool signaled() const override { return state->signaled; }
    const EventState* event_state() const override { return state.get(); }
};

struct KSharedMemory : KObject {
    uint64_t size = 0;
    uint64_t host = 0;  // backing memory the service writes to (kernel region)
    std::string name;
};

struct KTransferMemory : KObject {
    uint64_t addr = 0, size = 0;
    uint64_t mapped = 0;  // where MapTransferMemory mapped it (0: not mapped)
};

uint32_t handle_add(std::shared_ptr<KObject> o);
std::shared_ptr<KObject> handle_get(uint32_t h);
void handle_close(uint32_t h);
void signal_event(EventState& event);
void clear_event(EventState& event);
extern constinit thread_local KThread* t_self;  // the guest thread this host thread runs (null: none)
inline KThread* self_thread() { return t_self; }
void backtrace(CPU& c);
uint64_t heap_size();  // svcSetHeapSize's current size
// What the kernel holds now (TOAD_VK_MEMSTATS's "nvn memstats" line): threads made so far and those not yet gone,
// open handles, the kernel region handed out.
struct KernelCounts {
    uint64_t threads_made = 0, threads_live = 0, handles = 0, region_bytes = 0;
};
KernelCounts kernel_counts();

// svc_process.cpp
uint64_t get_info(uint32_t type, uint32_t handle, uint64_t sub, uint32_t& rc);
uint32_t set_thread_core_mask(uint32_t handle, int32_t ideal, uint64_t mask);
uint32_t map_transfer_memory(uint32_t handle, uint64_t addr, uint64_t size);
uint32_t unmap_transfer_memory(uint32_t handle, uint64_t addr, uint64_t size);
// Initial static TLS of main (its .tdata), copied to tp+0x10 of every thread created afterwards.
void set_tls_template(uint64_t start, uint64_t end);
void init_tls_block(uint64_t block);

// ipc.cpp
uint32_t ipc_connect(const char* port, uint64_t* out_handle);
uint32_t ipc_request(CPU& c, uint32_t handle, uint64_t buf, uint64_t size);
uint32_t map_shared_memory(KSharedMemory& s, uint64_t addr, uint64_t size);

}  // namespace nx
