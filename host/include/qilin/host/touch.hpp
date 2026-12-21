#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

namespace qilin::host {

// Keep the first finger until it lifts. Contacts that start and end within one event poll still count as taps.
class PrimaryTouch {
public:
    enum class Event { down, motion, up, cancel };

    void begin_poll() { pressed_.reset(); }
    void clear() { pressed_.reset(); held_.reset(); }

    void update(Event event, uint64_t device, uint64_t finger, float x, float y) {
        if (event == Event::down) {
            if (!held_ && std::isfinite(x) && std::isfinite(y)) {
                held_ = Contact{device, finger, x, y};
                pressed_ = held_;
            }
            return;
        }
        if (!held_ || held_->device != device || held_->finger != finger) return;
        if (event == Event::motion) {
            if (std::isfinite(x) && std::isfinite(y)) {
                held_->x = x;
                held_->y = y;
            }
        } else {
            held_.reset();
            if (event == Event::cancel) pressed_.reset();
        }
    }

    bool position(float& x, float& y) const {
        const auto& contact = held_ ? held_ : pressed_;
        if (!contact) return false;
        x = contact->x;
        y = contact->y;
        return true;
    }

private:
    struct Contact {
        uint64_t device, finger;
        float x, y;
    };
    std::optional<Contact> held_, pressed_;
};

}  // namespace qilin::host
