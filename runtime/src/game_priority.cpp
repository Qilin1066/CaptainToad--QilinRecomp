#include "qilin/rt/game_priority.hpp"

#include <algorithm>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "qilin/rt/options.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace qilin::rt {

namespace {

#if defined(_WIN32) || defined(__linux__)

#if defined(_WIN32)
using ThreadId = DWORD;
ThreadId this_thread() noexcept { return GetCurrentThreadId(); }
#else
using ThreadId = id_t;
ThreadId this_thread() noexcept { return static_cast<id_t>(::syscall(SYS_gettid)); }
#endif

struct Thread {
    ThreadId id;
    bool sound = false;
    std::optional<int> previous = std::nullopt;
};

#if defined(_WIN32)
void put(Thread& t, bool ahead) noexcept {
    if (!ahead && !t.previous) return;
    const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION, FALSE, t.id);
    if (!thread) return;
    const int now = GetThreadPriority(thread);
    if (now != THREAD_PRIORITY_ERROR_RETURN) {
        if (now != THREAD_PRIORITY_ABOVE_NORMAL) t.previous.reset();
        if (ahead && now == THREAD_PRIORITY_NORMAL && SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL))
            t.previous = now;
        if (!ahead && t.previous && SetThreadPriority(thread, *t.previous)) t.previous.reset();
    }
    CloseHandle(thread);
}

// (A thread of Windows' starts at the normal priority, whoever begins it.)
void note_inherited(Thread&) noexcept {}
void lower_inherited() noexcept {}
#else
// (Android lets an app do it; elsewhere it takes a limit the system's owner set. -4 is Android's for what is shown; the
// sound's threads ask for more.)
constexpr int kNice = -4;

void put(Thread& t, bool ahead) noexcept {
    if (!ahead && !t.previous) return;
    errno = 0;
    const int now = getpriority(PRIO_PROCESS, t.id);
    if (now == -1 && errno) return;
    if (now != kNice) t.previous.reset();
    if (ahead && now > kNice && setpriority(PRIO_PROCESS, t.id, kNice) == 0) t.previous = now;
    if (!ahead && t.previous && setpriority(PRIO_PROCESS, t.id, *t.previous) == 0) t.previous.reset();
}

std::optional<int> nice_of_this_thread() noexcept {
    errno = 0;
    const int now = getpriority(PRIO_PROCESS, this_thread());
    if (now == -1 && errno) return std::nullopt;
    return now;
}

// What threads had before any was raised: the first call comes ahead of the first put(). (SDL starts Android's game thread
// at -4 itself: then what an ordinary thread has.)
int own_nice() noexcept {
    static const int nice = [] {
        const int now = nice_of_this_thread().value_or(0);
        return now > kNice ? now : 0;
    }();
    return nice;
}

// A thread starts with the priority of the one that begins it: one begun by a raised thread is raised already, and goes
// back to what the game started with.
void note_inherited(Thread& t) noexcept {
    const int own = own_nice();
    if (nice_of_this_thread() == kNice) t.previous = own;
}
void lower_inherited() noexcept {
    const int own = own_nice();
    if (nice_of_this_thread() == kNice) setpriority(PRIO_PROCESS, this_thread(), own);
}
#endif

struct Raised {
    std::mutex lock;
    std::vector<Thread> threads;
    bool resting = false, first = true;
    bool ahead(const Thread& t) const { return !resting && (first || t.sound); }
    void put_all() {
        for (Thread& t : threads) put(t, ahead(t));
    }
};
Raised& raised() {
    static Raised& r = *new Raised;  // (never destroyed: threads end after main's statics)
    return r;
}

void leave(bool restore) noexcept {
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    const auto it = std::ranges::find(r.threads, this_thread(), &Thread::id);
    if (it == r.threads.end()) return;
    if (restore) put(*it, false);
    r.threads.erase(it);
}

// Gone with its thread: the system gives its number to another.
struct Mine {
    bool in = false, sound = false;
    ~Mine() {
        if (in) leave(false);
    }
};
thread_local Mine t_mine;

#endif

bool wanted() noexcept {
    static const bool on = env_switch("QILIN_GAME_PRIORITY", true);
    return on;
}

}  // namespace

void raise_game_thread() noexcept {
    if (!wanted()) return;
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(_WIN32) || defined(__linux__)
    if (t_mine.in) return;
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    try {
        r.threads.push_back({this_thread()});
    } catch (const std::bad_alloc&) {
        return;
    }
    t_mine.in = true;
    Thread& t = r.threads.back();
    note_inherited(t);
    put(t, r.ahead(t));
#endif
}

void lower_game_thread() noexcept {
    if (!wanted()) return;
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
#elif defined(_WIN32) || defined(__linux__)
    if (std::exchange(t_mine.in, false)) leave(true);
    else lower_inherited();
    t_mine.sound = false;
#endif
}

void rest_game_threads(bool rest) noexcept {
#if defined(_WIN32) || defined(__linux__)
    if (!wanted()) return;
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    if (std::exchange(r.resting, rest) == rest) return;
    r.put_all();
#else
    (void)rest;
#endif
}

void put_game_first(bool first) noexcept {
#if defined(_WIN32) || defined(__linux__)
    if (!wanted()) return;
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    if (std::exchange(r.first, first) == first) return;
    r.put_all();
#else
    (void)first;
#endif
}

void sound_needs_this_thread() noexcept {
#if defined(_WIN32) || defined(__linux__)
    if (t_mine.sound || !t_mine.in) return;
    t_mine.sound = true;
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    for (Thread& t : r.threads)
        if (t.id == this_thread()) {
            t.sound = true;
            if (r.ahead(t)) put(t, true);
        }
#endif
}

}  // namespace qilin::rt
