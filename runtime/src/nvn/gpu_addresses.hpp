#pragma once
// The GPU addresses memory pools get. A range that comes back isn't given again until all the others have been: the
// next one is always looked for above the last, and from the bottom again only at the top. So whatever still holds an
// address of a pool that is gone (a list the GPU has yet to draw, a stale pointer of the game's) finds nothing there
// for as long as there is room, rather than another pool's memory. A range also rests for kRest presents after its pool
// went, for the one case the order doesn't cover: a long-lived pool that goes just as the search comes round to it.
#include <cstdint>
#include <iterator>
#include <map>

namespace nx::nvn {

class GpuAddresses {
public:
    static constexpr uint64_t kAlign = 0x10000, kGap = 0x10000;  // (the gap: an address past a pool's end is no pool's)
    static constexpr uint64_t kRest = 16;

    GpuAddresses(uint64_t first, uint64_t limit) : first_(first), limit_(limit), next_(first) {}

    // A range of `size` bytes; 0: no room. `now`: the presents so far. `rested`: the GPU has finished all it had, so
    // ranges at rest can be given too.
    uint64_t give(uint64_t size, uint64_t now, bool rested = false) {
        if (size > limit_ - first_) return 0;
        const uint64_t room = (size + kGap + kAlign - 1) / kAlign * kAlign;
        for (auto it = resting_.begin(); it != resting_.end();)
            it = rested || now >= it->second.second ? resting_.erase(it) : std::next(it);
        uint64_t at = fit(next_, limit_, room);
        if (!at) at = fit(first_, limit_, room);
        if (!at) return 0;
        used_.emplace(at, room);
        next_ = at + room;
        given_ += room;
        return at;
    }
    // The pool at `at` is gone.
    void take_back(uint64_t at, uint64_t now) {
        const auto it = used_.find(at);
        if (it == used_.end()) return;
        resting_.emplace(at, std::pair{it->second, now + kRest});
        used_.erase(it);
    }
    uint64_t given() const { return given_; }  // in all, those that came back too

private:
    // The end of whatever covers [at, at + room), or 0: it is free.
    template <class Ranges, class Length>
    static uint64_t in_the_way(const Ranges& ranges, uint64_t at, uint64_t room, Length length) {
        auto it = ranges.lower_bound(at + room);
        if (it == ranges.begin()) return 0;
        --it;
        const uint64_t end = it->first + length(it->second);
        return end > at ? end : 0;
    }
    uint64_t fit(uint64_t at, uint64_t limit, uint64_t room) const {
        while (at < limit && room <= limit - at) {
            uint64_t end = in_the_way(used_, at, room, [](uint64_t n) { return n; });
            if (!end) end = in_the_way(resting_, at, room, [](const auto& r) { return r.first; });
            if (!end) return at;
            at = end;
        }
        return 0;
    }

    uint64_t first_, limit_, next_, given_ = 0;
    std::map<uint64_t, uint64_t> used_;                             // start -> bytes, the gap with them
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> resting_;     // start -> (bytes, the present it may be given at)
};

}  // namespace nx::nvn
