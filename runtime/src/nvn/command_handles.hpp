#pragma once
// NVN command handles (nvnCommandBufferEndRecording's): a handle stays good as long as its command memory. A list
// recorded over the same bytes drops the older ones (on the GPU they would be overwritten); engines record some lists
// once and call them for a long time.
//
// A list with no commands takes no command memory, so nothing would ever be recorded over it and drop it: every such
// list shares one handle, kEmpty, kept for good, instead of each keeping an entry for the session.
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace nx::nvn {

template <class List>  // with `commands`, a container
class CommandHandles {
public:
    static constexpr uint64_t kEmpty = 1;

    // The handle of a list just recorded into command memory [start, end) (GPU addresses).
    uint64_t add(std::shared_ptr<const List> list, uint64_t start, uint64_t end) {
        std::lock_guard lk(lock_);
        if (!list || list->commands.empty()) {
            if (!handles_.count(kEmpty)) handles_[kEmpty] = {list ? std::move(list) : std::make_shared<const List>(), 0, 0};
            return kEmpty;
        }
        const uint64_t handle = next_++;
        if (end > start) {  // drop the lists this one was recorded over
            auto it = regions_.upper_bound(start);
            if (it != regions_.begin() && std::prev(it)->second.first > start) --it;
            while (it != regions_.end() && it->first < end) {
                handles_.erase(it->second.second);
                it = regions_.erase(it);
            }
            regions_[start] = {end, handle};
        }
        handles_[handle] = {std::move(list), start, end};
        return handle;
    }
    std::shared_ptr<const List> get(uint64_t handle) const {
        std::lock_guard lk(lock_);
        const auto it = handles_.find(handle);
        return it == handles_.end() ? nullptr : it->second.list;
    }
    struct Counts {
        size_t handles = 0, regions = 0, commands = 0;
    };
    Counts counts() const {
        std::lock_guard lk(lock_);
        Counts c{handles_.size(), regions_.size(), 0};
        for (const auto& [h, entry] : handles_) c.commands += entry.list ? entry.list->commands.size() : 0;
        return c;
    }

private:
    struct Handle {
        std::shared_ptr<const List> list;
        uint64_t start = 0, end = 0;  // command memory used: GPU address range
    };
    mutable std::mutex lock_;
    std::unordered_map<uint64_t, Handle> handles_;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> regions_;  // start -> (end, handle)
    uint64_t next_ = kEmpty + 1;
};

}  // namespace nx::nvn
