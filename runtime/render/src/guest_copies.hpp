#pragma once
// What a frame has copied of the guest's buffers so far: asked and added to several times a draw, so a flat table that
// keeps its memory from frame to frame, emptied in one step (no Vulkan calls here, for the tests).
#include <volk.h>

#include <algorithm>
#include <array>
#include <bit>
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
    uint64_t mark(uintptr_t address, uint64_t size) {
        if (!size) return 0;
        if (size - 1 > UINTPTR_MAX - address) {
            words_.fill(UINT64_MAX);
            return UINT64_MAX;
        }
        const uintptr_t first = address >> kPageBits;
        const uintptr_t last = (address + size - 1) >> kPageBits;
        if (first == last) words_[word(first)] |= uint64_t{1} << (first % kWordBits);
        else if (last - first >= kPages - 1) words_.fill(UINT64_MAX);
        else visit(first, last, [&](size_t at, uint64_t mask) { words_[at] |= mask; return false; });
        return fold(first, last);
    }

    static uint64_t folded_range(uintptr_t from, uintptr_t to) {
        return fold(from >> kPageBits, (to - 1) >> kPageBits);
    }
    bool may_touch(uintptr_t address, uint64_t size) const {
        if (!size) return false;
        if (size - 1 > UINTPTR_MAX - address) return any();
        const uintptr_t first = address >> kPageBits;
        const uintptr_t last = (address + size - 1) >> kPageBits;
        if (first == last) return words_[word(first)] & (uint64_t{1} << (first % kWordBits));
        if (last - first >= kPages - 1) return any();
        return visit(first, last, [&](size_t at, uint64_t mask) { return (words_[at] & mask) != 0; });
    }

    void clear() { words_.fill(0); }

private:
    static uint64_t fold(uintptr_t first, uintptr_t last) {
        if (last - first >= 63) return UINT64_MAX;
        return std::rotl((uint64_t{1} << (last - first + 1)) - 1, int(first & 63u));
    }
    static constexpr size_t kPages = 4096, kPageBits = 12, kWordBits = 64, kWords = kPages / kWordBits;
    static size_t word(uintptr_t page) { return (page / kWordBits) % kWords; }

    // Intersect each word with the requested range before wrapping its index.
    template <class Visit>
    static bool visit(uintptr_t first, uintptr_t last, Visit&& action) {
        const uintptr_t first_word = first / kWordBits, last_word = last / kWordBits;
        const uint64_t low = UINT64_MAX << (first % kWordBits);
        const uint64_t high = UINT64_MAX >> (kWordBits - 1 - last % kWordBits);
        if (first_word == last_word) return action(first_word % kWords, low & high);
        if (action(first_word % kWords, low)) return true;
        for (uintptr_t at = first_word + 1; at < last_word; ++at)
            if (action(at % kWords, UINT64_MAX)) return true;
        return action(last_word % kWords, high);
    }

    bool any() const { return std::ranges::any_of(words_, [](uint64_t bits) { return bits != 0; }); }
    std::array<uint64_t, kWords> words_{};
};

class GuestCopies {
public:
    // The copy of `size` bytes at `memory`, if the frame has one at least that long (null: none).
    const Slice* find(const uint8_t* memory, uint64_t size) {
        if (slots_.empty()) return nullptr;
        const size_t slot = probe(memory);
        const uint32_t at = slots_[slot];
        if (at && copies_[at - 1].size && copies_[at - 1].size >= size) return &copies_[at - 1];
        missed_ = {memory, slot};
        return nullptr;
    }

    // The newest copy of what starts at `copy.source` (a shorter one before it is forgotten): whether it took one's place.
    bool add(const Slice& copy, uint64_t* probes_reused = nullptr) {
        if (slots_.empty()) grow();
        const bool reuse = missed_.slot != SIZE_MAX && missed_.source == copy.source;
        size_t at = reuse ? missed_.slot : probe(copy.source);
        // Any insertion can occupy a slot a previous miss saw as free.
        missed_.slot = SIZE_MAX;
        if (reuse && probes_reused) ++*probes_reused;
        const bool replaced = slots_[at] != 0;
        const size_t index = replaced ? slots_[at] - 1 : copies_.size();
        if (replaced) {
            copies_[index] = copy;
        } else {
            if ((copies_.size() + 1) * 2 > slots_.size()) {
                grow();
                at = probe(copy.source);
            }
            // Do not publish the slot until all three parallel arrays can describe it.
            copies_.push_back(copy);
            try {
                occupied_slots_.push_back(uint32_t(at));
                if (index % kBlockSize == 0) block_pages_.push_back(0);
            } catch (...) {
                occupied_slots_.resize(index);
                copies_.pop_back();
                throw;
            }
            slots_[at] = uint32_t(copies_.size());
        }
        block_pages_[index / kBlockSize] |= pages_.mark(address(copy.source), copy.size);
        return replaced;
    }

    // Guest memory from `lo` to `hi` has changed: copies that overlap it are made again. Whether there was one.
    bool forget(const uint8_t* lo, const uint8_t* hi, uint64_t* skipped = nullptr) {
        const uintptr_t from = address(lo), to = address(hi);
        if (from >= to || !pages_.may_touch(from, to - from)) return false;
        // Kept with no size, which nobody finds, until add puts the next copy in its place: the table stays as it is.
        const uint64_t mask = GuestPages::folded_range(from, to);
        bool any = false;
        for (size_t base = 0; base < copies_.size(); base += kBlockSize) {
            const size_t end = std::min(base + kBlockSize, copies_.size());
            // Replacements can add pages to a block. Old bits are harmless until the frame is cleared.
            if (!(block_pages_[base / kBlockSize] & mask)) {
                if (skipped) *skipped += end - base;
                continue;
            }
            for (size_t k = base; k < end; ++k) {
                Slice& c = copies_[k];
                const uintptr_t start = address(c.source);
                if (c.size && start < to && (from <= start || from - start < c.size)) c.size = 0, any = true;
            }
        }
        return any;
    }

    void clear(uint64_t* sparse_slots = nullptr) {
        missed_.slot = SIZE_MAX;
        if (copies_.empty()) return;
        // Few copies in a large table: only their slots, not the whole of it.
        if (copies_.size() * 8 < slots_.size()) {
            if (sparse_slots) *sparse_slots += occupied_slots_.size();
            for (uint32_t s : occupied_slots_) slots_[s] = 0;
        } else {
            std::fill(slots_.begin(), slots_.end(), 0u);
        }
        copies_.clear();
        occupied_slots_.clear();
        block_pages_.clear();
        pages_.clear();
    }

    size_t size() const {
        return size_t(std::ranges::count_if(copies_, [](const Slice& c) { return c.size != 0; }));
    }

private:
    static constexpr size_t kBlockSize = 32;
    static uintptr_t address(const uint8_t* p) { return reinterpret_cast<uintptr_t>(p); }

    size_t probe(const uint8_t* memory) const {
        const size_t mask = slots_.size() - 1;
        size_t at = size_t((uint64_t(address(memory)) * 0x9E3779B97F4A7C15ull) >> 32) & mask;
        while (slots_[at] && copies_[slots_[at] - 1].source != memory) at = (at + 1) & mask;
        return at;
    }
    void grow() {
        slots_.assign(std::max<size_t>(slots_.size() * 2, 1024), 0);
        occupied_slots_.clear();
        for (size_t k = 0; k < copies_.size(); ++k) {
            const size_t at = probe(copies_[k].source);
            slots_[at] = uint32_t(k + 1);
            occupied_slots_.push_back(uint32_t(at));
        }
    }
    std::vector<Slice> copies_;
    std::vector<uint32_t> slots_;  // 1 + the copy's place, 0: free; a power of two of them
    std::vector<uint32_t> occupied_slots_;
    std::vector<uint64_t> block_pages_;  // folded pages of each group of consecutive copies
    GuestPages pages_;
    struct {
        const uint8_t* source = nullptr;
        size_t slot = SIZE_MAX;
    } missed_;
};

}  // namespace nx::render::detail
