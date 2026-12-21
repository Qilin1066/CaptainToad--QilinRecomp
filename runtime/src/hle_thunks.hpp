#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "nx/runtime.h"

namespace nx::detail {

struct NameHash {
    using is_transparent = void;
    size_t operator()(std::string_view name) const { return std::hash<std::string_view>{}(name); }
};

template <typename Value>
using NameMap = std::unordered_map<std::string, Value, NameHash, std::equal_to<>>;

class HleThunks {
public:
    struct Entry {
        const char* name;
        HleFn fn;
        uint64_t address;
    };

    uint64_t address(const char* name, HleFn (*lookup)(const char*), HleFn fallback) {
        if (!name) return 0;
        const std::lock_guard lock(writer_);
        if (const auto existing = by_name_.find(name); existing != by_name_.end()) return existing->second.address;
        const size_t index = by_name_.size();
        if (index == entries_.size()) return 0;
        const uint64_t address = kThunkBase + index * kStride;
        const HleFn fn = lookup(name);
        const auto added = by_name_.try_emplace(name, Entry{nullptr, fn ? fn : fallback, address}).first;
        added->second.name = added->first.c_str();
        // Dispatchers only read published entries. The map keeps node
        // addresses and names stable when another writer adds a thunk.
        entries_[index].store(&added->second, std::memory_order_release);
        return address;
    }

    const Entry* find(uint64_t address) const {
        const uint64_t offset = address - kThunkBase;
        if (offset >= kThunkSize) return nullptr;
        return entries_[offset / kStride].load(std::memory_order_acquire);
    }

private:
    static constexpr uint64_t kStride = 16;
    std::mutex writer_;
    NameMap<Entry> by_name_;
    std::array<std::atomic<const Entry*>, kThunkSize / kStride> entries_{};
};

}  // namespace nx::detail
