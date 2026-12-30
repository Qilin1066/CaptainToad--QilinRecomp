// qilin::rt's game threads: ahead of other programs, back at once when the game rests or the player wants them back, and
// the thread the sound needs left where it is.
#include "qilin/rt/game_priority.hpp"

#include <atomic>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

using namespace qilin::rt;

#if defined(_WIN32) || defined(__linux__)
namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("game_priority_test: FAILED %s\n", what);
    ++failures;
}

#if defined(_WIN32)
using Id = DWORD;
Id self() { return GetCurrentThreadId(); }
int level(Id id) {  // above 0: ahead
    const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
    const int l = thread ? GetThreadPriority(thread) : 0;
    if (thread) CloseHandle(thread);
    return l;
}
void most() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL); }
#else
using Id = id_t;
Id self() { return static_cast<Id>(::syscall(SYS_gettid)); }
int level(Id id) { return -getpriority(PRIO_PROCESS, id); }
void most() { (void)setpriority(PRIO_PROCESS, self(), -10); }
#endif

// A thread that has done `begin`, until told to end.
template <class F>
struct Worker {
    std::atomic<Id> id{0};
    std::atomic<bool> done{false};
    std::thread thread;
    explicit Worker(F begin) : thread([this, begin] {
        begin();
        id = self();
        id.notify_all();
        done.wait(false);
    }) { id.wait(0); }
    ~Worker() {
        done = true;
        done.notify_all();
        thread.join();
    }
};
}  // namespace

int main() {
    const int plain = level(self());
    raise_game_thread();
    const int ahead = level(self());
    if (ahead <= plain) {
        std::puts("game_priority_test: this system lets no thread go ahead");
        return 0;
    }
    {
        Worker sound([] { raise_game_thread(); sound_needs_this_thread(); });
        Worker loud([] { raise_game_thread(); most(); });  // (one that has asked for more by itself)
        const int more = level(loud.id);
        const auto is = [&](bool game, bool sounds, const char* what) {
            expect(level(self()) == (game ? ahead : plain), what);
            expect(level(sound.id) == (sounds ? ahead : plain), what);
            expect(level(loud.id) == more && more > ahead, what);
        };
        is(true, true, "ahead at first");
        put_game_first(false);
        is(false, true, "the choice takes effect at once, but for the sound");
        rest_game_threads(true);
        is(false, false, "all rest with the game");
        put_game_first(true);
        is(false, false, "the choice doesn't wake a resting game's threads");
        rest_game_threads(false);
        is(true, true, "ahead again after the rest");
        put_game_first(false);
        rest_game_threads(true);
        rest_game_threads(false);
        is(false, true, "after a rest the choice still holds");
        Worker late([] { raise_game_thread(); });
        expect(level(late.id) == plain, "a thread begun later follows the choice");
        Worker late_sound([] { raise_game_thread(); sound_needs_this_thread(); });
        expect(level(late_sound.id) == ahead, "the sound's begun later goes ahead");
        put_game_first(true);
        expect(level(late.id) == ahead, "and comes ahead when it changes");
        // (On Linux one begun by a thread that is ahead is ahead already.)
        Worker heir([] { raise_game_thread(); });
        Worker lowered([] { lower_game_thread(); });
        expect(level(heir.id) == ahead && level(lowered.id) == plain, "one begun by a thread ahead can be lowered at once");
        rest_game_threads(true);
        expect(level(heir.id) == plain, "one begun by a thread ahead rests too");
        Worker resting([] { raise_game_thread(); });
        expect(level(resting.id) == plain, "one begun during a rest rests");
        rest_game_threads(false);
        expect(level(heir.id) == ahead && level(resting.id) == ahead, "and both come back");
    }
    lower_game_thread();
    expect(level(self()) == plain, "given back");
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    lower_game_thread();
    expect(level(self()) == THREAD_PRIORITY_ABOVE_NORMAL, "lowering an unregistered thread preserves its own priority");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    raise_game_thread();
    rest_game_threads(true);
    expect(level(self()) == THREAD_PRIORITY_ABOVE_NORMAL, "resting preserves a registered thread's existing priority");
    rest_game_threads(false);
    lower_game_thread();
    expect(level(self()) == THREAD_PRIORITY_ABOVE_NORMAL, "releasing a registered thread preserves its existing priority");
    SetThreadPriority(GetCurrentThread(), plain);
#endif
    put_game_first(false);
    put_game_first(true);
    expect(level(self()) == plain, "a thread given back stays there");
    if (failures == 0) std::puts("game_priority_test: all passed");
    return failures ? 1 : 0;
}
#else
int main() { return 0; }  // (a thread's class is its own to ask for there)
#endif
