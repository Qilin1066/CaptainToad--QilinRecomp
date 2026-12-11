// agl's sampler table (agl::driver::NVNMgr in 1.3.0), for the registerSampler_ override (docs/engine-map.md,
// section 2): its layout and the order its list is kept in.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nx::game::samplers {

// The NVNMgr's sampler table.
constexpr uint64_t kSlots = 0x158;    // u32: entries
constexpr uint64_t kEntries = 0x160;  // the entries, kEntrySize bytes each
constexpr uint64_t kFirstId = 0x168;  // u16: the sampler pool id of entry 0
constexpr uint64_t kListLen = 0x170;  // s32
constexpr uint64_t kListCap = 0x174;  // s32
constexpr uint64_t kList = 0x178;     // the entries by key (registerSampler looks a sampler up in it by bisection)
constexpr uint64_t kInUse = 0x198;    // u16: entries with users
// An entry: the NVNsampler, its users, its key (a hash of the sampler) and whether it is in the list.
constexpr uint64_t kEntrySize = 0x68;
constexpr uint64_t kSamplerSize = 0x60;
constexpr uint64_t kUsers = 0x60;  // u16
constexpr uint64_t kKey = 0x62;    // u16
constexpr uint64_t kFlags = 0x64;  // u8, bit 0: in the list

// The order registerSampler_ leaves its list in. Its sort (a shaker sort) swaps neighbours only when the first key
// is the greater, so the result is the stable order by key, whatever the list held before. By insertion here: one
// pass over a list already in order, and each element out of place moved down past the greater keys. `key(p)` is
// the key of list element p. Returns the number of places elements moved.
template <class Key>
size_t sort_stable_by_key(uint64_t* list, size_t n, Key key) {
    if (n < 2) return 0;
    size_t moved = 0;
    auto last = key(list[0]);  // the greatest key so far, at list[i - 1]
    for (size_t i = 1; i < n; ++i) {
        const uint64_t p = list[i];
        const auto k = key(p);
        if (!(k < last)) {
            last = k;
            continue;
        }
        size_t j = i;
        do {
            list[j] = list[j - 1];
            --j;
            ++moved;
        } while (j > 0 && k < key(list[j - 1]));
        list[j] = p;  // (list[i] now holds the element with key `last`)
    }
    return moved;
}

// The same order without reading the whole list, when it held it before the call: in 1.3.0 registerSampler_ is the
// only code that adds to the list or sets a key (NVNMgr's initialize makes it empty), and it sorts every time, so
// only `e`, the entry it wrote, can be out of place. `e` is at the end when `appended`, otherwise somewhere in the
// run of `old_key`, its key before. In the stable order e goes after the entries with its new key when that is
// smaller than the old one (they are all before it) or when it was appended, and before them when it is greater.
// Returns the places e moved, or SIZE_MAX (nothing changed) when e is not where its old key says.
template <class Key>
size_t place_entry(uint64_t* list, size_t n, uint64_t e, bool appended, uint16_t old_key, Key key) {
    if (n == 0) return SIZE_MAX;
    size_t p = n - 1;
    if (appended) {
        if (list[p] != e) return SIZE_MAX;
    } else {
        auto old_of = [&](uint64_t q) { return q == e ? old_key : uint16_t(key(q)); };
        size_t lo = 0, hi = n;
        while (lo < hi) {  // the first with old_key or more
            const size_t mid = lo + (hi - lo) / 2;
            if (old_of(list[mid]) < old_key) lo = mid + 1;
            else hi = mid;
        }
        for (p = lo; p < n && list[p] != e && old_of(list[p]) == old_key; ++p) {}
        if (p == n || list[p] != e) return SIZE_MAX;
    }
    const uint16_t k = uint16_t(key(e));
    if (!appended && k == old_key) return 0;
    const bool after = appended || k < old_key;  // after the entries with key k, or before them
    // Bisect the list without e (n - 1 entries; index i is list[i < p ? i : i + 1]).
    size_t lo = 0, hi = n - 1;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const uint16_t km = uint16_t(key(list[mid < p ? mid : mid + 1]));
        if (after ? !(k < km) : km < k) lo = mid + 1;
        else hi = mid;
    }
    if (lo < p) std::memmove(list + lo + 1, list + lo, (p - lo) * sizeof *list);
    else std::memmove(list + p, list + p + 1, (lo - p) * sizeof *list);
    list[lo] = e;
    return lo < p ? p - lo : lo - p;
}

}  // namespace nx::game::samplers
