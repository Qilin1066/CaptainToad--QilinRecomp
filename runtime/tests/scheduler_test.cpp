// Three workers wait for one replay tick. An early wake removes only its own
// timer, and the remaining workers resume in registration order.
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include <nx/replay/replay.hpp>

#include "guest_sched.h"
#include "hle_thunks.hpp"
#include "kernel_state.h"
#include "platform.hpp"

// The scheduler itself and replay clock are real. These dependencies supply
// the kernel locks and diagnostic platform functions for the synthetic threads.
namespace nx {

KThread::~KThread() = default;

void log(const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
}

std::string describe(uint64_t address) { return std::to_string(address); }

namespace kstate {
std::recursive_mutex g_k;
std::mutex g_all_lock;
std::vector<std::weak_ptr<KThread>> g_all;
}  // namespace kstate

namespace plat {
void start_thread(ThreadFn fn, void* arg, size_t) { std::thread(fn, arg).detach(); }
void sleep_ns(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
void set_thread_name(const char*) {}
}  // namespace plat

}  // namespace nx

namespace {

bool check_thunk_registration() {
    static nx::detail::HleThunks thunks;
    const nx::HleFn known = [](nx::CPU& cpu) { cpu.x[0] = 17; };
    const nx::HleFn fallback = [](nx::CPU& cpu) { cpu.x[0] = 23; };
    const auto lookup = [](const char* name) -> nx::HleFn {
        if (std::string_view(name) == "shared") return [](nx::CPU& cpu) { cpu.x[0] = 17; };
        return nullptr;
    };
    std::array<std::thread, 4> registration;
    std::atomic<unsigned> passed{0};
    std::atomic<uint64_t> shared_address{0};
    for (size_t i = 0; i < registration.size(); ++i) {
        registration[i] = std::thread([&, i] {
            const uint64_t shared = thunks.address("shared", lookup, fallback);
            uint64_t empty = 0;
            shared_address.compare_exchange_strong(empty, shared);
            if (shared != shared_address.load()) return;
            const auto* saved = thunks.find(shared);
            if (!saved || std::string_view(saved->name) != "shared") return;
            for (unsigned n = 0; n < 256; ++n) {
                const std::string name = std::to_string(i) + "/" + std::to_string(n);
                const auto address = thunks.address(name.c_str(), lookup, fallback);
                const auto* entry = thunks.find(address);
                if (!entry || entry->fn != fallback || entry->name != name || saved != thunks.find(shared)) return;
            }
            nx::CPU cpu{};
            saved->fn.load()(cpu);
            if (cpu.x[0] == 17) ++passed;
        });
    }
    for (auto& thread : registration) thread.join();
    return passed == registration.size() && thunks.find(nx::kThunkBase + nx::kThunkSize) == nullptr &&
           thunks.address(nullptr, lookup, known) == 0;
}

}  // namespace

int main() {
    if (!check_thunk_registration()) {
        std::fprintf(stderr, "scheduler test: concurrent thunk registration did not publish stable entries\n");
        return 1;
    }
    nx::replay::Settings settings;
    settings.active = true;
    std::string error;
    if (!nx::replay::start(settings, error) || !nx::sched::on()) {
        std::fprintf(stderr, "scheduler test: replay unavailable (%s)\n", error.c_str());
        return 1;
    }

    using nx::kstate::g_k;
    nx::KThread coordinator;
    nx::sched::start(coordinator);
    {
        const std::lock_guard lock(g_k);
        nx::sched::ready(coordinator);
    }
    std::array<nx::KThread, 3> worker;
    std::array<std::thread, 3> threads;
    std::vector<size_t> parked, resumed;
    std::array<bool, 3> woke{};
    for (size_t i = 0; i < worker.size(); ++i) {
        worker[i].id = i + 1;
        nx::sched::start(worker[i]);
        threads[i] = std::thread([&, i] {
            nx::sched::enter(worker[i]);
            std::unique_lock lock(g_k);
            parked.push_back(i);
            woke[i] = nx::sched::park(lock, worker[i], 100);
            resumed.push_back(i);
            nx::sched::leave(worker[i]);
        });
    }
    nx::sched::sleep(coordinator, 0);
    bool timed_out;
    {
        std::unique_lock lock(g_k);
        nx::sched::ready(worker[1]);
        nx::sched::ready(worker[1]);
        timed_out = !nx::sched::park(lock, coordinator, 200);
        nx::sched::leave(coordinator);
    }
    for (auto& thread : threads) thread.join();
    const bool ok = timed_out && nx::replay::clock_now() == 200 && parked == std::vector<size_t>{0, 1, 2} &&
                    resumed == std::vector<size_t>{1, 0, 2} && woke == std::array{false, true, false};
    nx::replay::stop();
    if (!ok) std::fprintf(stderr, "scheduler test: replay handoff order or timeout changed\n");
    return ok ? 0 : 1;
}
