#pragma once
// NVN command handles (nvnCommandBufferEndRecording's): a handle stays good as long as its command memory. A list
// recorded over the same bytes drops the older ones (on the GPU they would be overwritten); engines record some lists
// once and call them for a long time. A memory pool that goes takes its lists along.
//
// A list with no commands takes no command memory, so nothing would ever be recorded over it and drop it: every such
// list shares one handle, kEmpty, kept for good, instead of each keeping an entry for the session.
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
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

// The lists by their handles, which count up: each in the place its handle's low bits name or the next free one after it,
// at most half of them taken. One look finds a list that is called, with what the caller asks about it.
template <class List>
class HandleTable {
public:
    struct Entry {
        uint64_t handle = 0;  // 0: free
        std::shared_ptr<const List> list;
        uint32_t length = 0, more = 0;  // its commands, and what else counts as an entry (counters)
    };
    const Entry* find(uint64_t handle) const {
        if (!handle) return nullptr;
        for (std::size_t k = handle & mask();; k = (k + 1) & mask()) {
            if (places_[k].handle == handle) return &places_[k];
            if (!places_[k].handle) return nullptr;
        }
    }
    void reserve_one() {
        if (2 * (used_ + 1) <= places_.size()) return;
        std::vector<Entry> old(2 * places_.size());
        old.swap(places_);
        for (Entry& e : old)
            if (e.handle) place(e.handle) = std::move(e);
    }
    void add(Entry&& entry) {  // (a handle it doesn't hold)
        reserve_one();
        place(entry.handle) = std::move(entry);
        ++used_;
    }
    std::shared_ptr<const List> remove(uint64_t handle) {  // (one it holds)
        std::size_t hole = std::size_t(find(handle) - places_.data());
        auto list = std::move(places_[hole].list);
        // Those after it move up, unless that would put one ahead of where the look for it begins.
        for (std::size_t k = (hole + 1) & mask(); places_[k].handle; k = (k + 1) & mask())
            if (((k - places_[k].handle) & mask()) >= ((k - hole) & mask())) {
                places_[hole] = std::move(places_[k]);
                hole = k;
            }
        places_[hole] = {};
        --used_;
        return list;
    }
    std::size_t size() const { return used_; }

private:
    std::size_t mask() const { return places_.size() - 1; }
    Entry& place(uint64_t handle) {
        std::size_t k = handle & mask();
        while (places_[k].handle) k = (k + 1) & mask();
        return places_[k];
    }
    std::vector<Entry> places_ = std::vector<Entry>(64);  // (a power of two)
    std::size_t used_ = 0;
};

template <class List>  // with `commands`, a container, and maybe entries(), all it holds (what the lists it calls hold too)
class CommandHandles {
    static std::size_t length(const List& list) {
        if constexpr (requires { list.entries(); }) return list.entries();
        else return list.commands.size();
    }
    static typename HandleTable<List>::Entry entry(uint64_t handle, std::shared_ptr<const List> list) {
        const std::size_t all = length(*list);
        std::size_t commands = all;
        if constexpr (requires { list->length(); }) commands = list->length();
        return {handle, std::move(list), uint32_t(commands), uint32_t(all - commands)};
    }
    std::shared_ptr<const List> drop(uint64_t handle) {
        const auto* held = handles_.find(handle);
        command_count_ -= std::size_t(held->length) + held->more;
        return handles_.remove(handle);
    }

public:
    static constexpr uint64_t kEmpty = 1;

    // The handle of a list just recorded into command memory [start, end) (GPU addresses).
    uint64_t add(std::shared_ptr<const List> list, uint64_t start, uint64_t end) {
        std::lock_guard lk(lock_);
        if (!list || !length(*list)) {
            if (!handles_.find(kEmpty)) handles_.add(entry(kEmpty, list ? std::move(list) : std::make_shared<const List>()));
            return kEmpty;
        }
        const uint64_t handle = next_++;
        // Allocate all there is to before invalidating any existing handles.
        decltype(regions_) new_region;
        if (end > start) new_region.emplace(start, std::pair{end, handle});
        const auto added_commands = length(*list);
        handles_.add(entry(handle, std::move(list)));
        if (!new_region.empty()) {
            auto it = regions_.upper_bound(start);
            if (it != regions_.begin() && std::prev(it)->second.first > start) --it;
            while (it != regions_.end() && it->first < end) {
                drop(it->second.second);
                it = regions_.erase(it);
            }
            regions_.insert(it, new_region.extract(new_region.begin()));
        }
        command_count_ += added_commands;
        return handle;
    }
    // The memory pool at [start, end) is gone, and with it the lists recorded into it. (Its addresses are given
    // again only after all others have been, gpu_addresses.hpp: nothing would be recorded over them for a session.)
    void forget(uint64_t start, uint64_t end) {
        std::vector<std::shared_ptr<const List>> gone;  // (freed after the lock)
        std::lock_guard lk(lock_);
        for (auto it = regions_.lower_bound(start); it != regions_.end() && it->first < end; it = regions_.erase(it)) {
            gone.push_back(drop(it->second.second));
        }
    }
    std::shared_ptr<const List> get(uint64_t handle) const {
        std::lock_guard lk(lock_);
        const auto* held = handles_.find(handle);
        return held ? held->list : nullptr;
    }
    // Capture a whole submission under one lock so its handles all refer to the same table state.
    template <class ReadHandle, class Missing>
    std::vector<std::shared_ptr<const List>> resolve(size_t count, ReadHandle read_handle, Missing missing) const {
        std::vector<std::shared_ptr<const List>> lists;
        lists.reserve(count < 4096 ? count : 4096);  // (the count is the game's word)
        each(count, read_handle, missing, [&](const auto& list, uint32_t, uint32_t) { lists.push_back(list); });
        return lists;
    }
    // use(the list, how many commands it holds, how many entries besides).
    template <class ReadHandle, class Missing, class Use>
    void each(size_t count, ReadHandle read_handle, Missing missing, Use use) const {
        std::lock_guard lk(lock_);
        for (size_t i = 0; i < count; ++i) {
            const uint64_t handle = read_handle(i);
            const auto* held = handles_.find(handle);
            if (!held) {
                missing(handle);
            } else if (handle != kEmpty) {
                use(held->list, held->length, held->more);
            }
        }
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
    HandleTable<List> handles_;
    std::size_t command_count_ = 0;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> regions_;  // start -> (end, handle)
    uint64_t next_ = kEmpty + 1;
};

}  // namespace nx::nvn
