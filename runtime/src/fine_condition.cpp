// Windows' side of qilin/rt/fine_condition.hpp.
#include "qilin/rt/fine_condition.hpp"

#if defined(_WIN32)

#include <algorithm>
#include <system_error>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace qilin::rt {

namespace {
// A thread's own: it waits for one thing at a time.
struct Handles {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    Handles() = default;
    Handles(const Handles&) = delete;
    Handles& operator=(const Handles&) = delete;
    ~Handles() {
        if (event) CloseHandle(event);
        if (timer) CloseHandle(timer);
    }
};
Handles& handles() {
    thread_local Handles mine;
    return mine;
}
}  // namespace

void FineCondition::pause() noexcept {
    for (int k = 0; k < 64; ++k) YieldProcessor();
}

void FineCondition::add(Waiter& w) {
    w.event = handles().event;
    if (!w.event) throw std::system_error(int(GetLastError()), std::system_category(), "CreateEvent");
    std::lock_guard hold(mutex_);
    Waiter** end = &first_;
    while (*end) end = &(*end)->next;
    *end = &w;
    w.listed = true;
    count_.fetch_add(1);
}

bool FineCondition::take_out(Waiter& w) {
    std::lock_guard hold(mutex_);
    if (!w.listed) return false;
    Waiter** at = &first_;
    while (*at != &w) at = &(*at)->next;
    *at = w.next;
    w.listed = false;
    count_.fetch_sub(1);
    return true;
}

void FineCondition::notify(bool all) noexcept {
    std::lock_guard hold(mutex_);  // (a waiter's place is on its stack: it stays until it is out of the list)
    while (Waiter* const w = first_) {
        first_ = w->next;
        w->listed = false;
        count_.fetch_sub(1);
        SetEvent(w->event);
        if (!all) return;
    }
}

bool FineCondition::sleep_on(Waiter& w, const Clock::time_point* until) {
    if (!until) {
        WaitForSingleObject(w.event, INFINITE);
        return true;
    }
    const HANDLE timer = handles().timer;
    const int64_t left = std::chrono::duration_cast<std::chrono::nanoseconds>(*until - Clock::now()).count();
    LARGE_INTEGER due;
    due.QuadPart = -std::max<int64_t>(1, left / 100);  // relative, in 100 ns units
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        const HANDLE both[2] = {w.event, timer};
        return WaitForMultipleObjects(2, both, FALSE, INFINITE) == WAIT_OBJECT_0;
    }
    // Without one (before Windows 10 1803): whole milliseconds, rounded up.
    const int64_t ms = std::clamp<int64_t>((left + 999'999) / 1'000'000, 1, 60'000);
    return WaitForSingleObject(w.event, DWORD(ms)) == WAIT_OBJECT_0;
}

}  // namespace qilin::rt

#endif
