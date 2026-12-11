// What the kernel and the NVN layer keep for the session, bounded: guest threads' TLS memory used again once a thread
// is gone (runtime/src/kernel_tls.hpp), and NVN command handles of lists without commands sharing one entry
// (runtime/src/nvn/command_handles.hpp).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

#include "kernel_tls.hpp"
#include "nvn/command_handles.hpp"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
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
    const uint64_t c = h.add(list(1), 0x10080, 0x10180);  // over both
    check(!h.get(a) && !h.get(b) && h.get(c) && h.get(empty), "handles: lists recorded over are dropped");
    const auto n = h.counts();
    check(n.handles == 2 && n.regions == 1 && n.commands == 1, "handles: counts");

    // Recording into the same memory again and again holds one list.
    for (int k = 0; k < 1000; ++k) h.add(list(4), 0x20000, 0x20040);
    check(h.counts().handles == 3 && h.counts().regions == 2, "handles: a ring of command memory holds one each");
}

}  // namespace

int main() {
    test_tls();
    test_handles();
    std::printf(failures ? "kernel_test: %d failure(s)\n" : "kernel_test: all passed\n", failures);
    return failures ? 1 : 0;
}
