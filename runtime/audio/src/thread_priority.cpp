#include "nx/audio/thread_priority.h"

#include <atomic>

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
#include <cerrno>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace nx::audio {

namespace {
// Once the host has refused a raise, the scopes stop asking (each would be two failing system calls).
std::atomic<bool> g_refused{false};

#if defined(__linux__) && !defined(__APPLE__)
constexpr int kNice = -10;
id_t this_thread() { return static_cast<id_t>(::syscall(SYS_gettid)); }
#endif
}  // namespace

const char* raise_audio_thread() {
#if defined(_WIN32)
    if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL)) return "time critical";
    return nullptr;
#elif defined(__APPLE__)
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0) return "user-interactive";
    return nullptr;
#elif defined(__linux__)
    sched_param p{};
    p.sched_priority = sched_get_priority_min(SCHED_FIFO) + 1;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &p) == 0) return "SCHED_FIFO";
    if (setpriority(PRIO_PROCESS, this_thread(), kNice) == 0) return "nice -10";
    return nullptr;
#else
    return nullptr;
#endif
}

AudioPriorityScope::AudioPriorityScope() {
    if (g_refused.load(std::memory_order_relaxed)) return;
#if defined(_WIN32)
    const HANDLE self = GetCurrentThread();
    was_ = GetThreadPriority(self);
    if (was_ == THREAD_PRIORITY_ERROR_RETURN || was_ >= THREAD_PRIORITY_TIME_CRITICAL) return;
    raised_ = SetThreadPriority(self, THREAD_PRIORITY_TIME_CRITICAL) != 0;
#elif defined(__APPLE__)
    qos_class_t q = QOS_CLASS_UNSPECIFIED;
    int relative = 0;
    if (pthread_get_qos_class_np(pthread_self(), &q, &relative) != 0 || q == QOS_CLASS_USER_INTERACTIVE) return;
    was_ = static_cast<int>(q);
    raised_ = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
#elif defined(__linux__)
    errno = 0;
    was_ = getpriority(PRIO_PROCESS, this_thread());
    if ((was_ == -1 && errno != 0) || was_ <= kNice) return;
    raised_ = setpriority(PRIO_PROCESS, this_thread(), kNice) == 0;
#else
    return;
#endif
    if (!raised_) g_refused.store(true, std::memory_order_relaxed);
}

AudioPriorityScope::~AudioPriorityScope() {
    if (!raised_) return;
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), was_);
#elif defined(__APPLE__)
    // QOS_CLASS_UNSPECIFIED can't be asked for again: the default is the nearest.
    const auto q = static_cast<qos_class_t>(was_);
    pthread_set_qos_class_self_np(q == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : q, 0);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, this_thread(), was_);
#endif
}

}  // namespace nx::audio
