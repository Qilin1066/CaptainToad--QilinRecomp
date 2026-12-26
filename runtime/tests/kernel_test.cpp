// What the kernel and the NVN layer keep for the session, bounded: guest threads' TLS memory used again once a thread
// is gone (runtime/src/kernel_tls.hpp), and NVN command handles of lists without commands sharing one entry
// (runtime/src/nvn/command_handles.hpp).
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <vector>

#include "core_mask.hpp"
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

    // As Horizon wakes them: by priority, the lowest number first, and in their order among equals.
    int low = 5, high = 6, high2 = 7, middle = 8;
    queues.push(0x3000, &low, 50);
    queues.push(0x3000, &high, 20);
    queues.push(0x3000, &middle, 44);
    queues.push(0x3000, &high2, 20);
    check(queues.pop(0x3000) == &high && queues.pop(0x3000) == &high2, "the highest priority wakes first, equals in their order");
    check(queues.reprioritize(0x3000, &low, 10) && !queues.reprioritize(0x3000, &high, 1) && !queues.reprioritize(0x4000, &low, 1),
          "a priority changed while waiting counts, for who waits there");
    check(queues.pop(0x3000) == &low && queues.pop(0x3000) == &middle && !queues.pop(0x3000), "and moves the waiter");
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
    size_t called = 0;  // of the lists it calls
    size_t entries() const { return commands.size() + called; }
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
    List caller;  // with no command of its own
    caller.called = 7;
    const uint64_t calls = h.add(std::make_shared<const List>(caller), 0x20000, 0x20040);
    check(calls != nx::nvn::CommandHandles<List>::kEmpty && h.get(calls)->called == 7 &&
              h.counts().commands == 8, "handles: a list that only calls others has a handle of its own");
    // Two pools' lists, then one pool goes (a course left): its lists only, a submission under way keeping its own.
    const uint64_t in_pool = h.add(std::make_shared<List>(List{{1, 2}}), 0x100000, 0x100020);
    const uint64_t in_next = h.add(std::make_shared<List>(List{{1}}), 0x200000, 0x200010);
    const auto submitted_list = h.get(in_pool);
    const auto before = h.counts();
    h.forget(0x100000, 0x200000);
    check(!h.get(in_pool) && h.get(in_next) && submitted_list->commands.size() == 2 &&
              h.counts().handles == before.handles - 1 && h.counts().regions == before.regions - 1 &&
              h.counts().commands == before.commands - 2, "handles: a memory pool's lists go with it");
    // Many lists, recorded over one another and freed at random, against a plain map.
    {
        nx::nvn::CommandHandles<List> many;
        std::map<uint64_t, std::pair<uint64_t, size_t>> plain;  // region -> (handle, commands)
        std::vector<uint64_t> dropped;
        std::mt19937_64 random(11);
        bool same = true;
        for (int k = 0; k < 60000 && same; ++k) {
            const uint64_t region = (random() % (k % 20000 < 10000 ? 3000 : 90)) * 0x100;
            const size_t length = 1 + random() % 3;
            const uint64_t handle = many.add(list(length), 0x10000 + region, 0x10100 + region);
            if (const auto it = plain.find(region); it != plain.end()) dropped.push_back(it->second.first);
            plain[region] = {handle, length};
            if (k % 5000 == 4999) {  // a pool goes
                many.forget(0x10000 + 0x100 * 40, 0x10000 + 0x100 * 80);
                for (uint64_t r = 40; r < 80; ++r)
                    if (const auto it = plain.find(r * 0x100); it != plain.end()) {
                        dropped.push_back(it->second.first);
                        plain.erase(it);
                    }
            }
            if (k % 997 && k % 5000 != 4999) continue;
            size_t commands = 0;
            for (const auto& [r, held] : plain) {
                const auto l = many.get(held.first);
                same &= l && l->commands.size() == held.second;
                commands += held.second;
            }
            for (const uint64_t gone : dropped) same &= !many.get(gone);
            const auto counts = many.counts();
            same &= counts.handles == plain.size() && counts.regions == plain.size() && counts.commands == commands;
        }
        check(same, "handles: 60000 lists at random, as a plain map has them");
    }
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

// svcSetThreadCoreMask as nn::os and the engine's threads use it.
void test_core_mask() {
    nx::Cores c{2, 2, 1ull << 2};  // made on core 2
    constexpr uint32_t kCombination = 0xE801, kCore = 0xE201;
    check(nx::change_cores(c, 1, 0b101) == kCombination && nx::change_cores(c, 1, 0) == kCombination && c.ideal == 2 && c.affinity == 4,
          "cores: an ideal core outside the mask, or no core at all, is refused and changes nothing");
    check(nx::change_cores(c, 4, 0b1111) == kCore && nx::change_cores(c, -4, 1) == kCore && nx::change_cores(c, 0, 0x10001) == kCore, "cores: no such core");
    check(nx::change_cores(c, -1, 0b111) == 0 && c.ideal == -1 && c.running == 2 && c.affinity == 0b111, "cores: any core: it stays where it runs");
    check(nx::change_cores(c, -1, 0b010) == 0 && c.ideal == -1 && c.running == 1 && c.affinity == 0b010, "cores: bound to one, it runs there");
    check(nx::change_cores(c, 0, 0b011) == 0 && c.ideal == 0 && c.running == 0, "cores: its ideal core");
    check(nx::change_cores(c, -3, 0b101) == 0 && c.ideal == 0 && c.affinity == 0b101, "cores: a new mask with the ideal core as it was");
    check(nx::change_cores(c, -3, 0b110) == kCombination && c.affinity == 0b101, "cores: which has to be in it");
    check(nx::change_cores(c, -2, 0b110) == 0 && c.ideal == 0 && c.affinity == 1, "cores: the process's own");
}

int main() {
    test_wait_queues();
    test_tls();
    test_handles();
    test_replay_deadlines();
    test_core_mask();
    std::printf(failures ? "kernel_test: %d failure(s)\n" : "kernel_test: all passed\n", failures);
    return failures ? 1 : 0;
}
