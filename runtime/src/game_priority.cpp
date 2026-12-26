#include "qilin/rt/game_priority.hpp"

#include <mutex>
#include <new>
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

void put(ThreadId id, bool ahead) noexcept {
    const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION, FALSE, id);
    if (!thread) return;
    // (One that has asked for more meanwhile, the sound's, keeps it.)
    const int now = GetThreadPriority(thread), other = ahead ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_ABOVE_NORMAL;
    if (now == other) SetThreadPriority(thread, ahead ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
    CloseHandle(thread);
}
#else
// (Android lets an app do it; elsewhere it takes a limit the system's owner set. -4 is Android's for what is shown; the
// sound's threads ask for more.)
constexpr int kNice = -4;
using ThreadId = id_t;
ThreadId this_thread() noexcept { return static_cast<id_t>(::syscall(SYS_gettid)); }

void put(ThreadId id, bool ahead) noexcept {
    errno = 0;
    const int now = getpriority(PRIO_PROCESS, id);
    if (now == -1 && errno) return;
    if (ahead ? now > kNice : now == kNice) (void)setpriority(PRIO_PROCESS, id, ahead ? kNice : 0);
}
#endif

struct Thread {
    ThreadId id;
    bool sound = false;
};
struct Raised {
    std::mutex lock;
    std::vector<Thread> threads;
    bool resting = false, first = true;
    bool ahead(const Thread& t) const { return !resting && (first || t.sound); }
    void put_all() const {
        for (const Thread& t : threads) put(t.id, ahead(t));
    }
};
Raised& raised() {
    static Raised& r = *new Raised;  // (never destroyed: threads end after main's statics)
    return r;
}

void leave() noexcept {
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    std::erase_if(r.threads, [self = this_thread()](const Thread& t) { return t.id == self; });
}

// Gone with its thread: the system gives its number to another.
struct Mine {
    bool in = false, sound = false;
    ~Mine() {
        if (in) leave();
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
    Raised& r = raised();
    const std::lock_guard lock(r.lock);
    if (!t_mine.in) {
        try {
            r.threads.push_back({this_thread()});
            t_mine.in = true;
        } catch (const std::bad_alloc&) {
            return;
        }
    }
    if (r.ahead({this_thread(), t_mine.sound})) put(this_thread(), true);
#endif
}

void lower_game_thread() noexcept {
    if (!wanted()) return;
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
#elif defined(_WIN32) || defined(__linux__)
    if (std::exchange(t_mine.in, false)) leave();
    t_mine.sound = false;
    put(this_thread(), false);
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
            if (r.ahead(t)) put(t.id, true);
        }
#endif
}

}  // namespace qilin::rt
