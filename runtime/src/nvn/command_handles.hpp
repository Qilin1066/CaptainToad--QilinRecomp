#pragma once
// NVN command handles (nvnCommandBufferEndRecording's): a handle stays good as long as its command memory. A list
// recorded over the same bytes drops the older ones (on the GPU they would be overwritten); engines record some lists
// once and call them for a long time.
//
// A list with no commands takes no command memory, so nothing would ever be recorded over it and drop it: every such
// list shares one handle, kEmpty, kept for good, instead of each keeping an entry for the session.
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nx::nvn {

// Command recording keeps a 64-byte reserve in each memory allocation.
inline uint64_t command_memory_used(uint64_t size, uint64_t already_used, std::size_t commands, uint64_t bytes_each) {
    const uint64_t limit = size > 64 ? size - 64 : 0;
    if (already_used >= limit) return limit;
    if (bytes_each && commands > (limit - already_used) / bytes_each) return limit;
    return already_used + commands * bytes_each;
}

template <class List>  // with `commands`, a container
class CommandHandles {
public:
    static constexpr uint64_t kEmpty = 1;

    // The handle of a list just recorded into command memory [start, end) (GPU addresses).
    uint64_t add(std::shared_ptr<const List> list, uint64_t start, uint64_t end) {
        std::lock_guard lk(lock_);
        if (!list || list->commands.empty()) {
            if (!handles_.contains(kEmpty)) handles_.emplace(kEmpty, list ? std::move(list) : std::make_shared<const List>());
            return kEmpty;
        }
        const uint64_t handle = next_++;
        // Allocate both map nodes before invalidating any existing handles.
        decltype(regions_) new_region;
        if (end > start) new_region.emplace(start, std::pair{end, handle});
        const auto added_commands = list->commands.size();
        handles_.emplace(handle, std::move(list));
        if (!new_region.empty()) {
            auto it = regions_.upper_bound(start);
            if (it != regions_.begin() && std::prev(it)->second.first > start) --it;
            while (it != regions_.end() && it->first < end) {
                const auto removed = handles_.find(it->second.second);
                command_count_ -= removed->second->commands.size();
                handles_.erase(removed);
                it = regions_.erase(it);
            }
            regions_.insert(it, new_region.extract(new_region.begin()));
        }
        command_count_ += added_commands;
        return handle;
    }
    std::shared_ptr<const List> get(uint64_t handle) const {
        std::lock_guard lk(lock_);
        const auto it = handles_.find(handle);
        return it == handles_.end() ? nullptr : it->second;
    }
    // Capture a whole submission under one lock so its handles all refer to the same table state.
    template <class ReadHandle, class Missing>
    std::vector<std::shared_ptr<const List>> resolve(size_t count, ReadHandle read_handle, Missing missing) const {
        std::vector<std::shared_ptr<const List>> lists;
        std::lock_guard lk(lock_);
        for (size_t i = 0; i < count; ++i) {
            const uint64_t handle = read_handle(i);
            const auto it = handles_.find(handle);
            if (it == handles_.end()) {
                missing(handle);
            } else if (handle != kEmpty) {
                lists.push_back(it->second);
            }
        }
        return lists;
    }
    struct Counts {
        size_t handles = 0, regions = 0, commands = 0;
    };
    Counts counts() const {
        std::lock_guard lk(lock_);
        return {handles_.size(), regions_.size(), command_count_};
    }

private:
    mutable std::mutex lock_;
    std::unordered_map<uint64_t, std::shared_ptr<const List>> handles_;
    std::size_t command_count_ = 0;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> regions_;  // start -> (end, handle)
    uint64_t next_ = kEmpty + 1;
};

}  // namespace nx::nvn
