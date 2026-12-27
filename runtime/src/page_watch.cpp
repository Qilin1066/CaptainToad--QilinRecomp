// qilin/rt/page_watch.hpp.
#include "qilin/rt/page_watch.hpp"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <memory>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace qilin::rt {

namespace {

// Pages by number in a flat table that only grows (a page keeps its place, and its count, for good): the fault's side
// must not allocate, nor meet a table being moved. Half full (512 MiB of 4 KiB pages) it takes no new pages.
constexpr size_t kSlots = size_t(1) << 18;
constexpr size_t kMost = kSlots / 2;
struct Page {
    std::atomic<uint64_t> number{0};  // 0: free (no program has the first page)
    std::atomic<uint32_t> writes{0};
    std::atomic<bool> closed{false};
#if !defined(_WIN32)
    std::atomic<uint32_t> late{0};  // faults since it was opened
#endif
};
std::unique_ptr<Page[]> g_pages;
std::atomic<Page*> g_table{nullptr};  // g_pages, once it is ready
size_t g_used = 0;                    // under g_busy
std::atomic<uint64_t> g_closed{0};    // pages closed now
std::atomic<uint64_t> g_writes{1};
size_t g_page = 4096;

// Held for a few instructions and a system call, by no thread that can fault on a watched page meanwhile.
std::atomic_flag g_busy = ATOMIC_FLAG_INIT;
struct Busy {
    Busy() {
        while (g_busy.test_and_set(std::memory_order_acquire)) {
#if defined(_WIN32)
            SwitchToThread();
#else
            sched_yield();
#endif
        }
    }
    ~Busy() { g_busy.clear(std::memory_order_release); }
    Busy(const Busy&) = delete;
    Busy& operator=(const Busy&) = delete;
};

bool protect(uint64_t first, uint64_t count, bool writable) {
    void* const at = reinterpret_cast<void*>(uintptr_t(first * g_page));
#if defined(_WIN32)
    DWORD was = 0;
    return VirtualProtect(at, size_t(count * g_page), writable ? PAGE_READWRITE : PAGE_READONLY, &was) != 0;
#else
    const int before = errno;  // (also from inside a signal's handler)
    const bool ok = mprotect(at, size_t(count * g_page), writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
    errno = before;
    return ok;
#endif
}

#if !defined(_WIN32)
// How many faults an open page may still have before they are taken for something else's. Each thread can have one, from
// before the page was opened, however late it comes to tell (no time limit: a busy computer can keep a thread waiting for long).
constexpr uint32_t kLate = 4096;
#endif

struct Range {
    uint64_t first, count;
};
Range g_system[32];  // the SystemWrites under way (count 0: a free place), under g_busy
Range pages_of(const void* memory, size_t size) {
    const uint64_t at = uint64_t(reinterpret_cast<uintptr_t>(memory));
    const uint64_t first = at / g_page;
    return {first, size ? (at + size - 1) / g_page - first + 1 : 0};
}

// The page's place, or the free one it would take; null: the table holds no more.
Page* find(Page* table, uint64_t number) {
    size_t at = size_t((number * 0x9E3779B97F4A7C15ull) >> 40) & (kSlots - 1);
    for (size_t tried = 0; tried < kSlots; ++tried, at = (at + 1) & (kSlots - 1)) {
        const uint64_t there = table[at].number.load(std::memory_order_acquire);
        if (there == number || !there) return &table[at];
    }
    return nullptr;
}
Page* known(Page* table, uint64_t number) {
    Page* const p = find(table, number);
    return p && p->number.load(std::memory_order_acquire) == number ? p : nullptr;
}

// Written to, or taken to be. Under Busy; the page itself is opened by the caller.
void count_write(Page& p) {
    if (!p.closed.load(std::memory_order_relaxed)) return;
    p.writes.fetch_add(1, std::memory_order_relaxed);
#if !defined(_WIN32)
    p.late.store(0, std::memory_order_relaxed);
#endif
    p.closed.store(false, std::memory_order_release);
    g_closed.fetch_sub(1, std::memory_order_relaxed);
    g_writes.fetch_add(1, std::memory_order_release);
}

// Opens a run of pages, under Busy. A system that can't split its record of the memory once more (Linux keeps 65530
// pieces a program at most) refuses a part of a closed run; the whole of it needs no split.
bool open_run(Page* table, uint64_t first, uint64_t count) {
    for (uint64_t k = 0; k < count; ++k)
        if (Page* const p = known(table, first + k)) count_write(*p);
    if (protect(first, count, true)) return true;
    const auto take = [&](uint64_t number) {
        Page* const p = known(table, number);
        if (!p || !p->closed.load(std::memory_order_relaxed)) return false;
        count_write(*p);
        return true;
    };
    while (take(first + count)) ++count;
    while (take(first - 1)) --first, ++count;
    return protect(first, count, true);
}

#if defined(_WIN32)
LONG CALLBACK on_exception(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    // (Information 0: 1 for a write. The address is the first byte that couldn't be written.)
    if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2 || r.ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    return page_fault(reinterpret_cast<const void*>(r.ExceptionInformation[1])) ? EXCEPTION_CONTINUE_EXECUTION
                                                                                : EXCEPTION_CONTINUE_SEARCH;
}
#endif

}  // namespace

bool page_watch_start() {
    static const bool started = [] {
#if defined(_WIN32)
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        g_page = info.dwPageSize;
#else
        const long page = sysconf(_SC_PAGESIZE);
        if (page <= 0) return false;
        g_page = size_t(page);
#endif
        g_pages = std::make_unique<Page[]>(kSlots);
#if defined(_WIN32)
        if (!AddVectoredExceptionHandler(1, on_exception)) return false;
#endif
        g_table.store(g_pages.get(), std::memory_order_release);
        return true;
    }();
    return started;
}

uint64_t page_watch_writes() { return g_writes.load(std::memory_order_acquire); }

uint64_t page_watch(const void* memory, size_t size) {
    Page* const table = g_table.load(std::memory_order_acquire);
    if (!table || !size) return 0;
    const auto [first, count] = pages_of(memory, size);
    const Busy busy;
    if (count > kMost) return 0;
    if (g_used + count > kMost) {  // no room for that many, but some may be there already
        uint64_t unknown = 0;
        for (uint64_t k = 0; k < count; ++k) unknown += !known(table, first + k);
        if (g_used + unknown > kMost) return 0;
    }
    for (const Range& r : g_system)
        if (r.count && r.first < first + count && first < r.first + r.count) return 0;
    uint64_t stamp = 1;
    // Runs of open pages are closed with one call each.
    uint64_t run = 0;
    for (uint64_t k = 0; k <= count; ++k) {
        Page* p = nullptr;
        if (k < count) {
            p = find(table, first + k);
            if (!p->number.load(std::memory_order_relaxed)) {
                p->number.store(first + k, std::memory_order_release);
                ++g_used;
            }
            stamp += p->writes.load(std::memory_order_relaxed);
            if (!p->closed.load(std::memory_order_relaxed)) {
                ++run;
                continue;
            }
        }
        if (!run) continue;
        const uint64_t from = first + k - run;
        if (!protect(from, run, false)) {
            (void)protect(from, run, true);  // (some of them may have been)
            return 0;
        }
        for (uint64_t n = from; n < from + run; ++n) find(table, n)->closed.store(true, std::memory_order_release);
        g_closed.fetch_add(run, std::memory_order_relaxed);
        run = 0;
    }
    return stamp;
}

bool page_watch_same(const void* memory, size_t size, uint64_t stamp) {
    Page* const table = g_table.load(std::memory_order_acquire);
    if (!table || !stamp) return false;
    const auto [first, count] = pages_of(memory, size);
    uint64_t now = 1;
    for (uint64_t k = 0; k < count; ++k) {
        const Page* const p = known(table, first + k);
        if (!p || !p->closed.load(std::memory_order_acquire)) return false;
        now += p->writes.load(std::memory_order_relaxed);
    }
    return now == stamp;
}

namespace {
void open_range(Page* table, Range range) {  // under Busy
    const auto [first, count] = range;
    if (count > kSlots) {  // (a whole region given back)
        for (size_t k = 0; k < kSlots; ++k)
            if (const uint64_t n = table[k].number.load(std::memory_order_relaxed); n >= first && n - first < count && table[k].closed.load(std::memory_order_relaxed))
                (void)open_run(table, n, 1);
        return;
    }
    // Runs of closed pages are opened with one call each.
    uint64_t run = 0;
    for (uint64_t k = 0; k <= count; ++k) {
        const Page* const p = k < count ? known(table, first + k) : nullptr;
        if (p && p->closed.load(std::memory_order_relaxed)) {
            ++run;
            continue;
        }
        if (run) (void)open_run(table, first + k - run, run);
        run = 0;
    }
}
}  // namespace

void page_watch_open(const void* memory, size_t size) {
    Page* const table = g_table.load(std::memory_order_acquire);
    if (!table || !size || !g_closed.load(std::memory_order_acquire)) return;
    const Busy busy;
    open_range(table, pages_of(memory, size));
}

SystemWrite::SystemWrite(const void* memory, size_t size) {
    Page* const table = g_table.load(std::memory_order_acquire);
    if (!table || !size) return;
    for (;; std::this_thread::yield()) {
        const Busy busy;
        for (int k = 0; k < int(std::size(g_system)); ++k)
            if (!g_system[k].count) {
                g_system[k] = pages_of(memory, size);
                place_ = k;
                open_range(table, g_system[k]);
                return;
            }
    }
}

SystemWrite::~SystemWrite() {
    if (place_ < 0) return;
    const Busy busy;
    g_system[place_].count = 0;
}

bool page_fault(const void* address) {
    Page* const table = g_table.load(std::memory_order_acquire);
    if (!table) return false;
    const uint64_t number = uint64_t(reinterpret_cast<uintptr_t>(address)) / g_page;
    Page* const p = known(table, number);
    if (!p) return false;
    const Busy busy;
    if (!p->closed.load(std::memory_order_relaxed)) {
        // Opened by another thread's write between this one's and now, or a fault that has nothing to do with this: the
        // page can be written to, or it can't be made so.
#if defined(_WIN32)
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(address, &info, sizeof info) && info.State == MEM_COMMIT && info.Protect == PAGE_READWRITE;
#else
        // The system can't be asked here: it is taken for the first, and a fault of the other kind comes again until there
        // have been too many. (The count stops there: under Busy, so that no two threads pass it.)
        const uint32_t late = p->late.load(std::memory_order_relaxed);
        if (late >= kLate) return false;
        p->late.store(late + 1, std::memory_order_relaxed);
        return true;
#endif
    }
    // Data is mostly written upwards: the pages after this one that are watched too come with it, or each would fault.
    uint64_t count = 0;
    for (; count < 16; ++count) {
        Page* const next = known(table, number + count);
        if (!next || !next->closed.load(std::memory_order_relaxed)) break;
    }
    return open_run(table, number, count);
}

}  // namespace qilin::rt
