// The display's refresh as it really is, from the times its pictures were seen to appear (VK_KHR_present_wait). A system may
// call 59.94 Hz "60", and a game that goes by the display's rate needs it to a few parts in a hundred thousand.
//
// Each second's earliest sight counts (a thread is told late, never early), and a line through some twenty of them gives
// the period. Pictures that don't fall on an even grid (a display that follows the game) give no rate. A display that
// followed evenly would only ever show the rate it is given, so what differs by less than kSame is left as it was.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

#include "qilin/host/refresh_rate.hpp"

namespace qilin::host {

class RefreshMeter {
public:
    static constexpr int kSlices = 20, kLeast = 10;  // seconds looked back over; and before the first answer
    static constexpr double kSame = 50e-6;           // no nearer than this: a picture shown twice in five minutes
    static constexpr double kUneven = 500'000;       // ns off the line at most

    // The display and the rate the system gives for it: another one is measured from the start.
    void display(uint32_t id, DisplayRefresh reported) {
        if (id == id_ && reported == reported_) return;
        *this = RefreshMeter{};
        id_ = id, reported_ = reported;
    }
    // A picture was seen to appear at `now` (ns, a steady clock), after a real wait for it.
    void shown(int64_t now) {
        if (reported_.hz() < 1) return;
        const double nominal = 1e9 / reported_.hz();
        if (!running_ || now - last_ > 500'000'000 || now < last_) {
            running_ = true, origin_ = slice_at_ = last_ = now;
            at_ = 0, index_ = 0, count_ = 0, least_ = kNone;
            return;
        }
        last_ = now;
        const double t = double(now - origin_), period = 1e9 / rate().hz();
        // Which refresh it was: counted on from where the last ones say it should be, not from the last one's own jitter.
        const double refreshes = std::round((t - at_) / period);
        if (refreshes >= 1) index_ += int64_t(refreshes), at_ += refreshes * period;
        at_ += (t - at_) * 0.1;
        if (const double late = t - double(index_) * nominal; late < least_) least_ = late, least_index_ = index_;
        if (now - slice_at_ < 1'000'000'000) return;
        slice_at_ = now;
        if (count_ == kSlices) std::move(points_.begin() + 1, points_.end(), points_.begin()), --count_;
        points_[size_t(count_++)] = {double(least_index_), least_};
        least_ = kNone;
        if (count_ >= kLeast) fit(nominal);
    }
    // The measured rate, or the reported one while there is none.
    DisplayRefresh rate() const { return measured_.den ? measured_ : reported_; }

private:
    static constexpr double kNone = std::numeric_limits<double>::infinity();
    struct Point {
        double index, late;
    };
    void fit(double nominal) {
        double mx = 0, my = 0, xx = 0, xy = 0;
        for (int k = 0; k < count_; ++k) mx += points_[size_t(k)].index / count_, my += points_[size_t(k)].late / count_;
        for (int k = 0; k < count_; ++k) {
            const double x = points_[size_t(k)].index - mx;
            xx += x * x, xy += x * (points_[size_t(k)].late - my);
        }
        if (xx <= 0) return;
        const double slope = xy / xx;
        for (int k = 0; k < count_; ++k)
            if (std::fabs(points_[size_t(k)].late - my - slope * (points_[size_t(k)].index - mx)) > kUneven) return;
        const double hz = 1e9 / (nominal + slope);
        if (std::fabs(hz / rate().hz() - 1) > kSame) measured_ = display_refresh(0, 0, hz);
    }

    uint32_t id_ = 0;
    DisplayRefresh reported_, measured_;
    bool running_ = false;
    int64_t origin_ = 0, last_ = 0, slice_at_ = 0, index_ = 0, least_index_ = 0;
    double at_ = 0, least_ = kNone;
    std::array<Point, kSlices> points_{};
    int count_ = 0;
};

}  // namespace qilin::host
