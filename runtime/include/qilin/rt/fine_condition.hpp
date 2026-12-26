// A condition variable whose timed waits sleep. On Windows the C++ library's (libc++, in the player kit's toolchain)
// hands the system whole milliseconds, cut off: a wait of 0.5 ms, or the last part of any other, comes back at once, and
// a loop around it keeps a processor core busy until the time has come. Here a thread waits on an event of its own and
// a high-resolution timer. On the other systems it is std::condition_variable_any.
//
// As with the standard one: change what is waited for with the lock held, then notify; a wait may return early.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <chrono>
#include <condition_variable>

#if defined(_WIN32)
#include <atomic>
#include <cstdint>
#include <mutex>
#endif

namespace qilin::rt {

class FineCondition {
public:
    using Clock = std::chrono::steady_clock;

    FineCondition() = default;
    FineCondition(const FineCondition&) = delete;
    FineCondition& operator=(const FineCondition&) = delete;

#if defined(_WIN32)
    void notify_one() noexcept {
        if (count_.load()) notify(false);
    }
    void notify_all() noexcept {
        if (count_.load()) notify(true);
    }

    template <class Lock>
    void wait(Lock& lock) {
        (void)sleep(lock, nullptr);
    }
    template <class Lock>
    std::cv_status wait_until(Lock& lock, Clock::time_point until) {
        return sleep(lock, &until) ? std::cv_status::no_timeout : std::cv_status::timeout;
    }

private:
    struct Waiter {
        void* event = nullptr;
        Waiter* next = nullptr;
        bool listed = false;
    };
    // Below this a timer comes later than asked for, and a thread that gives way comes back after a whole turn of
    // another's on a busy computer: the thread waits awake.
    static constexpr std::chrono::microseconds kShort{250};

    static void pause() noexcept;  // a few microseconds at most
    void notify(bool all) noexcept;
    void add(Waiter& w);          // to the end of the list
    bool take_out(Waiter& w);     // false: a notify has already
    static bool sleep_on(Waiter& w, const Clock::time_point* until);  // false: the time came

    // False: the time came and no notify did.
    template <class Lock>
    bool sleep(Lock& lock, const Clock::time_point* until) {
        if (until) {
            const auto left = *until - Clock::now();
            if (left <= Clock::duration::zero()) return false;
            if (left < kShort) {
                lock.unlock();
                pause();
                lock.lock();
                return true;  // (as an early wake: the caller looks again)
            }
        }
        Waiter w;
        add(w);
        lock.unlock();
        bool woken = sleep_on(w, until);
        if (!woken && !take_out(w)) woken = sleep_on(w, nullptr);  // (its event is set, or about to be: used up here)
        lock.lock();
        return woken || (until && Clock::now() < *until);  // (a timer may come a hair early: that isn't the time)
    }

    std::mutex mutex_;  // the list's
    Waiter* first_ = nullptr;
    std::atomic<uint32_t> count_{0};
#else
    void notify_one() noexcept { condition_.notify_one(); }
    void notify_all() noexcept { condition_.notify_all(); }
    template <class Lock>
    void wait(Lock& lock) {
        condition_.wait(lock);
    }
    template <class Lock>
    std::cv_status wait_until(Lock& lock, Clock::time_point until) {
        return condition_.wait_until(lock, until);
    }

private:
    std::condition_variable_any condition_;
#endif

public:
    template <class Lock, class Ready>
    void wait(Lock& lock, Ready ready) {
        while (!ready()) wait(lock);
    }
    // Whether what was waited for is so.
    template <class Lock, class Ready>
    bool wait_until(Lock& lock, Clock::time_point until, Ready ready) {
        while (!ready())
            if (wait_until(lock, until) == std::cv_status::timeout) return ready();
        return true;
    }
    template <class Lock, class Rep, class Period, class Ready>
    bool wait_for(Lock& lock, std::chrono::duration<Rep, Period> time, Ready ready) {
        return wait_until(lock, Clock::now() + time, ready);
    }
};

}  // namespace qilin::rt
