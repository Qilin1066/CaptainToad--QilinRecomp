// qilin/rt/page_watch.hpp: every write to a watched page is seen, whoever makes it, and goes through.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "qilin/rt/page_watch.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <cstdlib>
#include <sys/mman.h>
#endif

using namespace qilin::rt;

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("page_watch_test: FAILED %s\n", what);
    ++failures;
}

constexpr size_t kPage = 65536;  // (a whole number of any system's pages)
uint8_t* pages(size_t count) {
#if defined(_WIN32)
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, count * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void* const p = mmap(nullptr, count * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
}

#if !defined(_WIN32)
void on_signal(int, siginfo_t* info, void*) {
    if (!page_fault(info->si_addr)) std::_Exit(3);
}
#endif
}  // namespace

int main() {
    expect(page_watch(&failures, 1) == 0 && !page_watch_same(&failures, 1, 1), "nothing is watched before the start");
#if !defined(_WIN32)
    struct sigaction action {};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
#endif
    if (!page_watch_start()) {
        std::puts("page_watch_test: can't watch pages here, skipped");
        return 77;
    }
    uint8_t* const memory = pages(16);
    if (!memory) return 1;
    volatile uint8_t* const bytes = memory;

    // One write, inside; the stamp is right until then and not after.
    std::memset(memory, 7, 16 * kPage);
    uint64_t stamp = page_watch(memory + 100, 3 * kPage);
    uint64_t before = page_watch_writes();
    expect(stamp && page_watch_same(memory + 100, 3 * kPage, stamp), "watched, and the same");
    expect(bytes[kPage] == 7 && page_watch_writes() == before, "a read is no write");
    bytes[kPage + 5] = 9;
    expect(bytes[kPage + 5] == 9, "the write went through");
    expect(page_watch_writes() > before && !page_watch_same(memory + 100, 3 * kPage, stamp), "and was seen");

    // Watched again, by two that share pages: the first one's old stamp stays wrong.
    const uint64_t again = page_watch(memory + 100, 3 * kPage);
    const uint64_t shared = page_watch(memory + 2 * kPage, 2 * kPage);
    expect(again && again != stamp && page_watch_same(memory + 100, 3 * kPage, again) &&
               !page_watch_same(memory + 100, 3 * kPage, stamp), "a new stamp; the old one doesn't come back");
    bytes[4 * kPage - 1] = 1;  // the second's last byte: not the first's
    expect(!page_watch_same(memory + 2 * kPage, 2 * kPage, shared) && page_watch_same(memory + 100, 3 * kPage, again),
           "a write counts for what it touched");

    // Opened by the program, for a write of the system's or because the memory goes.
    stamp = page_watch(memory, 16 * kPage);
    page_watch_open(memory + kPage, 1);
    expect(stamp && !page_watch_same(memory, 16 * kPage, stamp), "opened is as good as written");
    stamp = page_watch(memory, 16 * kPage);
    page_watch_open(nullptr, SIZE_MAX / 2);
    expect(!page_watch_same(memory, 16 * kPage, stamp), "a range larger than the table opens all in it");

    {
        stamp = page_watch(memory, 2 * kPage);
        const SystemWrite write(memory + kPage, 10);
        expect(!page_watch_same(memory, 2 * kPage, stamp) && !page_watch(memory, 2 * kPage) && page_watch(memory + 4 * kPage, kPage),
               "nobody watches what the system writes to meanwhile");
    }
    expect(page_watch(memory, 2 * kPage) != 0, "and afterwards again");

    // Two threads write to a page at once: the first opens it, and the second's fault may be told long after, on a busy
    // computer. It is still one of ours. A page that something else has closed isn't, however often it faults.
    {
        const uint64_t late = page_watch(memory, kPage);
        bytes[3] = 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        expect(late && page_fault(memory + 3), "a fault told late is known");
#if defined(_WIN32)
        DWORD was = 0;
        expect(VirtualProtect(memory, kPage, PAGE_READONLY, &was) != 0, "closed by something else");
#else
        expect(mprotect(memory, kPage, PROT_READ) == 0, "closed by something else");
#endif
        int told = 0;
        while (told < 100000 && page_fault(memory + 3)) ++told;
        expect(told < 100000, "a page closed by something else is a fault in the end");
#if defined(_WIN32)
        expect(VirtualProtect(memory, kPage, PAGE_READWRITE, &was) != 0, "open again");
#else
        expect(mprotect(memory, kPage, PROT_READ | PROT_WRITE) == 0, "open again");
#endif
    }

    // Every second page closed and open again, over a stretch the system must keep in many pieces: writes still go through.
    {
        constexpr size_t kMany = 2048;  // (of 64 KiB: 128 MiB, of which one byte a piece is touched)
        if (uint8_t* const wide = pages(kMany)) {
            const uint64_t whole = page_watch(wide, kMany * kPage);
            expect(whole != 0, "a long stretch is watched");
            for (size_t k = 0; k < kMany; k += 2) const_cast<volatile uint8_t*>(wide)[k * kPage + 3] = uint8_t(k + 1);
            bool kept = true;
            for (size_t k = 0; k < kMany; k += 2) kept &= wide[k * kPage + 3] == uint8_t(k + 1);
            expect(kept && !page_watch_same(wide, kMany * kPage, whole), "every second page of it written to");
            page_watch_open(wide, kMany * kPage);
        }
    }

    // At random against a plain count of each page's writes: a stamp holds as long as none of its pages was written to or
    // opened since, and not a moment longer. (Pages are counted in 64 KiB here; a fault opens up to 16 of the system's
    // pages, so a neighbour's stamp may end early, never late.)
    {
        struct Watch {
            size_t first, count;
            uint64_t stamp, at;
        };
        std::vector<Watch> watches;
        std::vector<uint64_t> written(16, 0);  // the step of each page's last write
        uint32_t seed = 20261225;
        const auto next = [&](uint32_t below) {
            seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
            return seed % below;
        };
        int late = 0, refused = 0, lost = 0, early = 0;
        for (uint64_t step = 1; step <= 20000; ++step) {
            const size_t first = next(16), count = 1 + next(uint32_t(16 - first));
            switch (next(4)) {
                case 0: {
                    const uint64_t s = page_watch(memory + first * kPage, count * kPage);
                    refused += !s;
                    early += !page_watch_same(memory + first * kPage, count * kPage, s);
                    if (watches.size() < 64) watches.push_back({first, count, s, step});
                    else watches[next(64)] = {first, count, s, step};
                    break;
                }
                case 1:
                    page_watch_open(memory + first * kPage, count * kPage);
                    break;
                default: {
                    const size_t at = first * kPage + next(uint32_t(kPage));
                    bytes[at] = uint8_t(step);
                    lost += bytes[at] != uint8_t(step);
                    written[first] = step;
                }
            }
            for (const Watch& w : watches) {
                bool changed = false;
                for (size_t k = 0; k < w.count; ++k) changed |= written[w.first + k] > w.at;
                late += changed && page_watch_same(memory + w.first * kPage, w.count * kPage, w.stamp);
            }
        }
        expect(!refused && !early, "at random: every range is watched, and unchanged at first");
        expect(!lost, "at random: every write goes through");
        expect(!late, "at random: no stamp outlives a write");
    }

    // Many writers at once, on the same pages, while they are being watched again and again: no write is lost.
    std::vector<std::thread> writers;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> missed{0};
    auto* const counters = reinterpret_cast<std::atomic<uint64_t>*>(memory);
    for (size_t k = 0; k < 1024; ++k) counters[k * 128].store(0);
    std::atomic<uint64_t> total{0};
    for (int n = 0; n < 4; ++n)
        writers.emplace_back([&, n] {
            uint64_t done = 0;
            for (uint64_t k = uint64_t(n) * 977; !stop; k += 61) {
                counters[(k % 1024) * 128].fetch_add(1);
                ++done;
            }
            total += done;
        });
    std::vector<uint64_t> copy(1024), now(1024);
    const auto read = [&](std::vector<uint64_t>& to) {
        for (size_t k = 0; k < 1024; ++k) to[k] = counters[k * 128].load();
    };
    for (int round = 0; round < 300; ++round) {
        const uint64_t s = page_watch(memory, 16 * kPage);
        read(copy);
        read(now);
        // Same stamp now: then nothing can have changed between the two readings.
        if (s && page_watch_same(memory, 16 * kPage, s) && copy != now) ++missed;
    }
    stop = true;
    for (auto& t : writers) t.join();
    read(now);
    uint64_t sum = 0;
    for (const uint64_t v : now) sum += v;
    expect(!missed, "no write goes unseen");
    expect(sum == total, "nor is one lost or made twice");

    if (!failures) std::puts("page_watch_test: passed");
    return failures ? 1 : 0;
}
