#pragma once
// The panes a wide screen made wider: what they were before, so that none is widened twice.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>

namespace nx::game {

// The widths changed stay in the game's memory (the drawing after the calculation reads them). A pane is widened already
// only if its width is still the one written: an animation may have set it anew, or the layout be gone and its memory the
// game's again.
class WidenedPanes {
public:
    static constexpr size_t kMost = 16384;

    // The width it had, if `now` is what was written over it.
    std::optional<float> was(uint64_t pane, float now) const {
        const auto it = panes_.find(pane);
        if (it == panes_.end() || it->second.now != now) return std::nullopt;
        return it->second.was;
    }

    // `width_of(pane)`: the width there at the moment. Too many remembered: those no longer as written are forgotten.
    template <class WidthOf>
    void remember(uint64_t pane, float was, float now, WidthOf&& width_of) {
        if (panes_.size() >= most_) {
            std::erase_if(panes_, [&](const auto& e) { return width_of(e.first) != e.second.now; });
            // (Gone ones whose memory nothing has used since stay: not all looked at again for every further pane.)
            most_ = std::max(kMost, 2 * panes_.size());
        }
        panes_.insert_or_assign(pane, Widths{was, now});
    }

    size_t size() const { return panes_.size(); }

private:
    struct Widths {
        float was, now;
    };
    std::unordered_map<uint64_t, Widths> panes_;
    size_t most_ = kMost;  // as many as call for a look at all of them
};

}  // namespace nx::game
