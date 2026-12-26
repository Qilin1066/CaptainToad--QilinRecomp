// qilin::rt::FineCondition: nothing lost, no timeout before its time, and short waits that sleep.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "qilin/rt/fine_condition.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <ctime>
#endif

using namespace std::chrono_literals;
using qilin::rt::FineCondition;
using Clock = FineCondition::Clock;

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("fine_condition_test: FAILED %s\n", what);
    ++failures;
}

// This thread's time on a processor.
std::chrono::nanoseconds busy() {
#if defined(_WIN32)
    FILETIME made, gone, kernel, user;
    GetThreadTimes(GetCurrentThread(), &made, &gone, &kernel, &user);
    const auto ticks = [](const FILETIME& t) { return (int64_t(t.dwHighDateTime) << 32) | int64_t(t.dwLowDateTime); };
    return std::chrono::nanoseconds((ticks(kernel) + ticks(user)) * 100);
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return std::chrono::seconds(t.tv_sec) + std::chrono::nanoseconds(t.tv_nsec);
#endif
}

void timeouts() {
    std::mutex mutex;
    FineCondition condition;
    std::unique_lock lock(mutex);
    const auto began = Clock::now();
    const auto worked = busy();
    bool early = false;
    for (int k = 0; k < 200; ++k) {
        const auto until = Clock::now() + 1ms;
        const bool ready = condition.wait_until(lock, until, [] { return false; });
        early |= ready || Clock::now() < until;
    }
    const auto took = Clock::now() - began;
    expect(!early, "a timeout never comes before its time");
    expect((busy() - worked) * 2 < took, "waits of a millisecond sleep");
    expect(condition.wait_until(lock, Clock::now() - 1s, [] { return true; }), "what is ready is ready, the time gone or not");
    expect(lock.owns_lock(), "the lock is held again");
}

// Two threads by turns, with a timeout that comes near the notify; and several woken at once.
void handovers() {
    std::recursive_mutex mutex;
    FineCondition condition;
    int turn = 0;
    constexpr int kTurns = 4000;
    std::atomic<int> lost{0};  // (a wait that ended by its long timeout: nobody woke it)
    const auto play = [&](int mine) {
        std::unique_lock lock(mutex);
        while (turn < kTurns) {
            const bool patient = turn % 3 != 0;
            const auto until = Clock::now() + (patient ? std::chrono::microseconds(20s) : 300us);
            if (!condition.wait_until(lock, until, [&] { return turn % 2 == mine || turn >= kTurns; })) {
                if (patient) ++lost;
                continue;
            }
            ++turn;
            condition.notify_one();
        }
    };
    std::thread other(play, 1);
    play(0);
    other.join();
    expect(turn >= kTurns && !lost, "no notify is lost");

    bool go = false;
    int through = 0;
    std::vector<std::thread> many;
    for (int k = 0; k < 6; ++k)
        many.emplace_back([&] {
            std::unique_lock lock(mutex);
            condition.wait(lock, [&] { return go; });
            ++through;
        });
    std::this_thread::sleep_for(20ms);
    {
        std::lock_guard lock(mutex);
        go = true;
    }
    condition.notify_all();
    for (auto& t : many) t.join();
    expect(through == 6, "notify_all wakes everyone");
}
}  // namespace

int main() {
    timeouts();
    handovers();
    if (!failures) std::puts("fine_condition_test: passed");
    return failures ? 1 : 0;
}
