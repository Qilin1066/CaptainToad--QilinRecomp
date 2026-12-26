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
    // Read by every call into the host (thousands a frame): all of one in a place, found with one look into memory.
    struct Entry {
        std::atomic<HleFn> fn{nullptr};
        const char* name = nullptr;
    };

    uint64_t address(const char* name, HleFn (*lookup)(const char*), HleFn fallback) {
        if (!name) return 0;
        const std::lock_guard lock(writer_);
        if (const auto existing = by_name_.find(name); existing != by_name_.end()) return existing->second;
        const size_t index = by_name_.size();
        if (index == entries_.size()) return 0;
        const uint64_t address = kThunkBase + index * kStride;
        const HleFn fn = lookup(name);
        const auto added = by_name_.try_emplace(name, address).first;
        // Dispatchers read an entry once its function is there. The map keeps the names where they are.
        entries_[index].name = added->first.c_str();
        entries_[index].fn.store(fn ? fn : fallback, std::memory_order_release);
        return address;
    }

    const Entry* find(uint64_t address) const {
        const uint64_t offset = address - kThunkBase;
        if (offset >= kThunkSize) return nullptr;
        const Entry& entry = entries_[offset / kStride];
        return entry.fn.load(std::memory_order_acquire) ? &entry : nullptr;
    }

private:
    static constexpr uint64_t kStride = 16;
    std::mutex writer_;
    NameMap<uint64_t> by_name_;
    std::array<Entry, kThunkSize / kStride> entries_{};
};

}  // namespace nx::detail
