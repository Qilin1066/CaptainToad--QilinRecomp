// What the kernel and the NVN layer keep for the session, bounded: guest threads' TLS memory used again once a thread
// is gone (runtime/src/kernel_tls.hpp), and NVN command handles of lists without commands sharing one entry
// (runtime/src/nvn/command_handles.hpp).
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

#include "guest_sched.h"
#include "kernel_tls.hpp"
#include "nvn/command_handles.hpp"
#include "wait_queues.hpp"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

void test_wait_queues() {
    nx::detail::WaitQueues<int> queues;
    int first = 1, second = 2, third = 3, separate = 4;
    queues.push(0x1000, &first);
    queues.push(0x2000, &separate);
    queues.push(0x1000, &second);
    queues.push(0x1000, &third);
    check(queues.size(0x1000) == 3 && queues.contains(0x1000, &second), "kernel waits are grouped by address");
    check(queues.erase(0x1000, &second) && !queues.erase(0x1000, &second), "a timeout removes only its own wait");
    std::vector<int> ready;
    queues.visit(0x1000, [&](int& thread) { ready.push_back(thread); });
    check(ready == std::vector<int>({1, 3}), "notification visits only waiters for the signalled address");
    check(queues.pop(0x1000) == &first && queues.pop(0x1000) == &third && queues.pop(0x1000) == nullptr,
          "remaining waiters wake in registration order");
    check(queues.pop(0x2000) == &separate && queues.size(0x2000) == 0, "other addresses keep their waiters");
}

// The kernel region: a bump allocator over an arena, as kernel_alloc is.
alignas(0x1000) uint8_t g_arena[1 << 20];
uint64_t g_used = 0;
uint64_t arena_alloc(uint64_t size) {
    if (g_used + size > sizeof g_arena) return 0;
    const uint64_t at = uint64_t(reinterpret_cast<uintptr_t>(g_arena + g_used));
    g_used += size;
    return at;
}

bool zero(uint64_t at, uint64_t size) {
    const auto* p = reinterpret_cast<const uint8_t*>(at);
    for (uint64_t k = 0; k < size; ++k)
        if (p[k]) return false;
    return true;
}

void test_tls() {
    nx::TlsPool pool(arena_alloc);
    std::vector<nx::TlsPool::Pages> live;
    for (int k = 0; k < 3; ++k) live.push_back(pool.acquire());
    check(pool.made() == 3 && g_used == 3 * (nx::TlsPool::kRegionBytes + nx::TlsPool::kBlockBytes),
          "tls: three threads, three pairs from the region");
    for (const auto& p : live) {
        std::memset(reinterpret_cast<void*>(p.region), 0xAB, nx::TlsPool::kRegionBytes);
        std::memset(reinterpret_cast<void*>(p.block), 0xCD, nx::TlsPool::kBlockBytes);
    }
    std::set<uint64_t> gone{live[0].region, live[2].region};
    pool.release(live[0]);
    pool.release(live[2]);
    check(pool.spare() == 2, "tls: two threads gone, their pairs spare");
    const auto a = pool.acquire(), b = pool.acquire();
    check(pool.made() == 3 && gone.count(a.region) && gone.count(b.region) && a.region != b.region,
          "tls: the next threads take them, nothing new from the region");
    check(zero(a.region, nx::TlsPool::kRegionBytes) && zero(a.block, nx::TlsPool::kBlockBytes) &&
              zero(b.region, nx::TlsPool::kRegionBytes) && zero(b.block, nx::TlsPool::kBlockBytes),
          "tls: zeroed for the new thread");
    check(pool.acquire().region && pool.made() == 4, "tls: none spare: a new pair");

    // A game that makes and ends threads all session: the region holds as many as were ever alive at once.
    const uint64_t before = g_used;
    for (int k = 0; k < 10000; ++k) {
        const auto x = pool.acquire(), y = pool.acquire();
        pool.release(y);
        pool.release(x);
    }
    check(g_used - before <= 2 * (nx::TlsPool::kRegionBytes + nx::TlsPool::kBlockBytes),
          "tls: 20000 threads come and go in the space of two");
    pool.release({});  // (nothing: ignored)
}

struct List {
    std::vector<int> commands;
};

void test_handles() {
    nx::nvn::CommandHandles<List> h;
    auto list = [](size_t n) {
        auto l = std::make_shared<List>();
        l->commands.assign(n, 7);
        return std::shared_ptr<const List>(l);
    };
    // Lists without commands: one handle for all, however many are recorded.
    uint64_t empty = 0;
    for (int k = 0; k < 1000; ++k) empty = h.add(list(0), 0x1000 + uint64_t(k) * 64, 0x1000 + uint64_t(k) * 64);
    check(empty == nx::nvn::CommandHandles<List>::kEmpty && h.counts().handles == 1,
          "handles: empty lists share one entry");
    check(h.get(empty) && h.get(empty)->commands.empty(), "handles: it names an empty list");
    check(h.add(nullptr, 0, 0) == empty, "handles: (a missing list: the same)");

    // A list stays until another is recorded over its command memory.
    const uint64_t a = h.add(list(3), 0x10000, 0x10100);
    const uint64_t b = h.add(list(2), 0x10100, 0x10200);
    check(a != b && a != empty && h.get(a) && h.get(b) && h.counts().handles == 3, "handles: lists recorded");
    const std::array requested{b, empty, a, b, uint64_t{0}};
    std::vector<uint64_t> missing;
    const auto batch = h.resolve(requested.size(), [&](size_t i) { return requested[i]; },
                                 [&](uint64_t handle) { missing.push_back(handle); });
    check(batch.size() == 3 && batch[0] == h.get(b) && batch[1] == h.get(a) && batch[2] == batch[0] &&
              missing == std::vector<uint64_t>{0}, "handles: a batch retains order and repeated lists");
    const auto in_flight = h.get(a);
    const uint64_t c = h.add(list(1), 0x10080, 0x10180);  // over both
    check(in_flight && in_flight->commands.size() == 3 && batch.size() == 3 && batch[1] == in_flight,
          "handles: submitted work retains evicted command data");
    check(!h.get(a) && !h.get(b) && h.get(c) && h.get(empty), "handles: lists recorded over are dropped");
    const auto n = h.counts();
    check(n.handles == 2 && n.regions == 1 && n.commands == 1, "handles: counts");

    // Recording into the same memory again and again holds one list.
    for (int k = 0; k < 1000; ++k) h.add(list(4), 0x20000, 0x20040);
    const auto final = h.counts();
    check(final.handles == 3 && final.regions == 2 && final.commands == 5,
          "handles: a ring of command memory counts only the live lists and commands");
    using nx::nvn::command_memory_used;
    check(command_memory_used(256, 16, 2, 16) == 48 && command_memory_used(64, 16, 2, 16) == 0,
          "command usage leaves the reserve in full-sized and short buffers");
    check(command_memory_used(UINT64_MAX, UINT64_MAX - 100, 8, 16) == UINT64_MAX - 64 &&
              command_memory_used(256, 16, SIZE_MAX, 16) == 192,
          "command usage saturates on large base addresses and command counts");
}

void test_replay_deadlines() {
    using namespace nx::sched;
    check(deadline_from(10, 10'000) == 202 && deadline_from(10, 1) == 11,
          "a replay timeout converts nanoseconds to ticks and advances at least one");
    check(deadline_from(10, -1) == kNever, "an indefinite wait reserves the no-deadline marker");
    check(deadline_from(kNever - 10, 10'000) == kNever - 1 && deadline_from(kNever, 1) == kNever - 1,
          "an overflowing finite timeout stops at the last finite tick");
    check(next_vsync_tick(kTicksPerFrame - 1) == kTicksPerFrame &&
              next_vsync_tick(kTicksPerFrame) == 2 * kTicksPerFrame, "the next vsync uses the guest clock's grid");
    check(next_vsync_tick(kNever - 1) == kNever, "a vsync beyond the clock horizon is not scheduled in the past");
}

}  // namespace

int main() {
    test_wait_queues();
    test_tls();
    test_handles();
    test_replay_deadlines();
    std::printf(failures ? "kernel_test: %d failure(s)\n" : "kernel_test: all passed\n", failures);
    return failures ? 1 : 0;
}
