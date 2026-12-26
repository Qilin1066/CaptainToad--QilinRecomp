#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <unordered_map>

namespace nx::detail {

// The waiters for each address, in Horizon's order: the highest priority (the lowest number) first, and among equals
// the one that waits longest. Callers hold the kernel lock.
template <typename Thread>
class WaitQueues {
public:
    void push(uint64_t address, Thread* thread, int priority = 0) {
        auto& queue = queues_[address];
        auto at = queue.end();
        while (at != queue.begin() && std::prev(at)->priority > priority) --at;
        queue.insert(at, {thread, priority});
    }

    // Its priority changed while it waits: it goes where that puts it, behind those that have it already.
    bool reprioritize(uint64_t address, Thread* thread, int priority) {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return false;
        const auto at = std::ranges::find(found->second, thread, &Waiter::thread);
        if (at == found->second.end()) return false;
        if (at->priority == priority) return true;
        found->second.erase(at);
        push(address, thread, priority);
        return true;
    }

    Thread* pop(uint64_t address) {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return nullptr;
        auto& queue = found->second;
        Thread* thread = queue.front().thread;
        queue.pop_front();
        if (queue.empty()) queues_.erase(found);
        return thread;
    }

    bool erase(uint64_t address, Thread* thread) {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return false;
        auto& queue = found->second;
        const auto at = std::ranges::find(queue, thread, &Waiter::thread);
        if (at == queue.end()) return false;
        queue.erase(at);
        if (queue.empty()) queues_.erase(found);
        return true;
    }

    bool contains(uint64_t address, const Thread* thread) const {
        const auto found = queues_.find(address);
        return found != queues_.end() && std::ranges::find(found->second, thread, &Waiter::thread) != found->second.end();
    }

    size_t size(uint64_t address) const {
        const auto found = queues_.find(address);
        return found == queues_.end() ? 0 : found->second.size();
    }

    template <typename Notify>
    void visit(uint64_t address, Notify notify) const {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return;
        for (const Waiter& waiter : found->second) notify(*waiter.thread);
    }

private:
    struct Waiter {
        Thread* thread;
        int priority;
    };
    std::unordered_map<uint64_t, std::list<Waiter>> queues_;
};

}  // namespace nx::detail
