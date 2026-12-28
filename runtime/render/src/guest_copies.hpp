#pragma once
// What a frame has copied of the guest's buffers so far: asked and added to several times a draw, so a flat table that
// keeps its memory from frame to frame, emptied in one step (no Vulkan calls here, for the tests).
#include <volk.h>

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nx::render::detail {

// A slice of the frame's upload memory, host visible.
struct Slice {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    uint8_t* data = nullptr;
    const uint8_t* source = nullptr;  // the guest memory copied (copy_guest's)
};

// A conservative filter shared by guest uploads and deferred shader writes.
class GuestPages {
public:
    void mark(uintptr_t address, uint64_t size) {
        if (!size) return;
        if (size - 1 > UINTPTR_MAX - address) return void(pages_.set());
        const uintptr_t first = address >> kPageBits;
        const uintptr_t last = (address + size - 1) >> kPageBits;
        if (last - first >= kPages) return void(pages_.set());
        for (uintptr_t p = first; p <= last; ++p) pages_.set(p % kPages);
    }

    bool may_touch(uintptr_t address, uint64_t size) const {
        if (!size) return false;
        if (size - 1 > UINTPTR_MAX - address) return pages_.any();
        const uintptr_t first = address >> kPageBits;
        const uintptr_t last = (address + size - 1) >> kPageBits;
        if (last - first >= kPages) return pages_.any();
        for (uintptr_t p = first; p <= last; ++p)
            if (pages_.test(p % kPages)) return true;
        return false;
    }

    void clear() { pages_.reset(); }

private:
    static constexpr size_t kPages = 4096, kPageBits = 12;
    std::bitset<kPages> pages_;
};

class GuestCopies {
public:
    // The copy of `size` bytes at `memory`, if the frame has one at least that long (null: none).
    const Slice* find(const uint8_t* memory, uint64_t size) const {
        if (slots_.empty()) return nullptr;
        const uint32_t at = slots_[probe(memory)];
        if (!at || !copies_[at - 1].size || copies_[at - 1].size < size) return nullptr;
        return &copies_[at - 1];
    }

    // The newest copy of what starts at `copy.source` (a shorter one before it is forgotten): whether it took one's place.
    bool add(const Slice& copy) {
        if (slots_.empty()) grow();
        size_t at = probe(copy.source);
        const bool replaced = slots_[at] != 0;
        if (replaced) {
            copies_[slots_[at] - 1] = copy;
        } else {
            if ((copies_.size() + 1) * 2 > slots_.size()) {
                grow();
                at = probe(copy.source);
            }
            copies_.push_back(copy);
            slots_[at] = uint32_t(copies_.size());
        }
        pages_.mark(address(copy.source), copy.size);
        return replaced;
    }

    // Guest memory from `lo` to `hi` has changed: copies that overlap it are made again. Whether there was one.
    bool forget(const uint8_t* lo, const uint8_t* hi) {
        const uintptr_t from = address(lo), to = address(hi);
        if (from >= to || !pages_.may_touch(from, to - from)) return false;
        // Kept with no size, which nobody finds, until add puts the next copy in its place: the table stays as it is.
        bool any = false;
        for (Slice& c : copies_) {
            const uintptr_t start = address(c.source);
            if (c.size && start < to && (from <= start || from - start < c.size)) c.size = 0, any = true;
        }
        return any;
    }

    void clear() {
        if (copies_.empty()) return;
        // Few copies in a large table: only their slots, not the whole of it.
        if (copies_.size() * 8 < slots_.size()) {
            // (Every slot is found before any is emptied: a gap would cut a later one's probe short.)
            touched_.clear();
            for (const Slice& c : copies_) touched_.push_back(uint32_t(probe(c.source)));
            for (uint32_t s : touched_) slots_[s] = 0;
        } else {
            std::fill(slots_.begin(), slots_.end(), 0u);
        }
        copies_.clear();
        pages_.clear();
    }

    size_t size() const {
        return size_t(std::ranges::count_if(copies_, [](const Slice& c) { return c.size != 0; }));
    }

private:
    static uintptr_t address(const uint8_t* p) { return reinterpret_cast<uintptr_t>(p); }

    size_t probe(const uint8_t* memory) const {
        const size_t mask = slots_.size() - 1;
        size_t at = size_t((uint64_t(address(memory)) * 0x9E3779B97F4A7C15ull) >> 32) & mask;
        while (slots_[at] && copies_[slots_[at] - 1].source != memory) at = (at + 1) & mask;
        return at;
    }
    void grow() {
        slots_.assign(std::max<size_t>(slots_.size() * 2, 1024), 0);
        for (size_t k = 0; k < copies_.size(); ++k) slots_[probe(copies_[k].source)] = uint32_t(k + 1);
    }
    std::vector<Slice> copies_;
    std::vector<uint32_t> slots_;  // 1 + the copy's place, 0: free; a power of two of them
    std::vector<uint32_t> touched_;
    GuestPages pages_;
};

}  // namespace nx::render::detail
