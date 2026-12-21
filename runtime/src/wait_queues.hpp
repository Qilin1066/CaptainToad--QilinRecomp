#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <list>
#include <unordered_map>

namespace nx::detail {

// FIFO waiters for each address. Callers hold the kernel lock.
template <typename Thread>
class WaitQueues {
public:
    void push(uint64_t address, Thread* thread) {
        const auto [at, added] = queues_.try_emplace(address, size_t{1}, thread);
        if (!added) at->second.push_back(thread);
    }

    Thread* pop(uint64_t address) {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return nullptr;
        auto& queue = found->second;
        Thread* thread = queue.front();
        queue.pop_front();
        if (queue.empty()) queues_.erase(found);
        return thread;
    }

    bool erase(uint64_t address, Thread* thread) {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return false;
        auto& queue = found->second;
        const auto at = std::ranges::find(queue, thread);
        if (at == queue.end()) return false;
        queue.erase(at);
        if (queue.empty()) queues_.erase(found);
        return true;
    }

    bool contains(uint64_t address, const Thread* thread) const {
        const auto found = queues_.find(address);
        return found != queues_.end() && std::ranges::find(found->second, thread) != found->second.end();
    }

    size_t size(uint64_t address) const {
        const auto found = queues_.find(address);
        return found == queues_.end() ? 0 : found->second.size();
    }

    template <typename Notify>
    void visit(uint64_t address, Notify notify) const {
        const auto found = queues_.find(address);
        if (found == queues_.end()) return;
        for (Thread* thread : found->second) notify(*thread);
    }

private:
    std::unordered_map<uint64_t, std::list<Thread*>> queues_;
};

}  // namespace nx::detail
