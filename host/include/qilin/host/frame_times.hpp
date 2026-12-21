// Frame times: the intervals between frames shown, over a rolling window,
// and what players compare (average fps, 1% and 0.1% lows, the worst frame).
//
// A "low" here is the frame rate of the average of the slowest 1% (or 0.1%)
// of frame times in the window: stricter than the 99th percentile, so one
// bad frame in a thousand shows. Header-only, no locks: one thread adds,
// the same thread asks (the main loop).
#pragma once

#include <algorithm>
#include <span>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <vector>

namespace qilin::host {

class FrameTimes {
public:
    static constexpr double kHistoryMs = 20'000.0;
    static constexpr size_t kWindow = 20'000;  // 20 s at 1000 fps; caps unlimited rendering

    struct Summary {
        size_t frames = 0;      // in the window
        double average_ms = 0;  // mean frame time
        double fps = 0;         // 1000 / average_ms
        double low1_fps = 0;    // 1000 / mean of the slowest 1% of frame times
        double low01_fps = 0;   // the same for the slowest 0.1% (at least one frame)
        double worst_ms = 0;    // the slowest frame
        double p95_ms = 0, p99_ms = 0;
        double mean_change_ms = 0, worst_change_ms = 0;  // consecutive intervals within the same sequence
        size_t changes = 0, over_budget = 0;
    };

    void add(double ms) {
        if (!std::isfinite(ms) || ms <= 0 || ms > std::numeric_limits<float>::max()) return;
        const auto sample = static_cast<float>(ms);
        if (sample == 0) return;  // a positive double can still underflow the stored float
        if (count_ == kWindow) discard_oldest();
        ring_[next_] = sample;
        continued_[next_] = count_ > 0 && !break_pending_;
        break_pending_ = false;
        next_ = (next_ + 1) % kWindow;
        ++count_;
        elapsed_ms_ += contribution(sample);
        // Keep an interval that ends inside the window, including a long
        // stall that starts before it. Its full length matters to the lows.
        while (count_ > 1 && elapsed_ms_ - contribution(ring_[oldest()]) >= kHistoryMs)
            discard_oldest();
        summary_current_ = false;
    }

    void clear() {
        count_ = next_ = 0;
        elapsed_ms_ = 0;
        summary_current_ = false;
        break_pending_ = false;
    }

    void break_sequence() { break_pending_ = true; }
    size_t size() const { return count_; }

    // Fill caller-owned storage with the most recent frame times, oldest first.
    std::span<const float> recent(std::span<float> out) const {
        const size_t n = std::min(out.size(), count_);
        if (!n) return out.first(0);
        const size_t first = (next_ + kWindow - n) % kWindow;
        const size_t before_wrap = std::min(n, kWindow - first);
        std::copy_n(ring_.begin() + first, before_wrap, out.begin());
        std::copy_n(ring_.begin(), n - before_wrap, out.begin() + before_wrap);
        return out.first(n);
    }

    std::vector<float> recent(size_t n) const {
        std::vector<float> out(std::min(n, count_));
        recent(std::span<float>(out));
        return out;
    }

    Summary summary(double budget_ms = 0) const {
        if (count_ == 0) return {};
        if (!std::isfinite(budget_ms) || budget_ms < 0 || budget_ms > std::numeric_limits<float>::max()) budget_ms = 0;
        if (summary_current_ && budget_ms == cached_budget_ms_) return cached_summary_;
        Summary s;
        s.frames = count_;
        const size_t p95_index = count_ / 20, p99_index = count_ / 100;
        const size_t slowest = p95_index + 1;
        // Keep only the slowest 5% plus the nearest-rank percentile sample. The rest contribute to the mean without
        // being copied into scratch storage or reordered.
        std::array<float, kWindow / 20 + 1> t;
        const auto slow_end = t.begin() + slowest;
        const auto order = std::greater<float>();
        size_t sample = oldest();
        double sum = 0, changes = 0;
        double previous = 0;
        const auto add_sample = [&]() {
            const float ms = ring_[sample];
            sum += ms;
            if (budget_ms > 0 && ms > static_cast<float>(budget_ms)) ++s.over_budget;
            if (previous > 0 && continued_[sample]) {
                const double change = std::abs(double(ms) - previous);
                changes += change;
                s.worst_change_ms = std::max(s.worst_change_ms, change);
                ++s.changes;
            }
            previous = ms;
            if (++sample == kWindow) sample = 0;
            return ms;
        };
        for (size_t i = 0; i < slowest; ++i) {
            t[i] = add_sample();
        }
        std::make_heap(t.begin(), slow_end, order);
        for (size_t i = slowest; i < count_; ++i) {
            const float ms = add_sample();
            if (ms <= t[0]) continue;
            std::pop_heap(t.begin(), slow_end, order);
            t[slowest - 1] = ms;
            std::push_heap(t.begin(), slow_end, order);
        }
        std::sort_heap(t.begin(), slow_end, order);

        s.average_ms = sum / double(count_);
        s.fps = 1000.0 / s.average_ms;
        s.worst_ms = t[0];
        s.p95_ms = t[p95_index];
        s.p99_ms = t[p99_index];
        if (s.changes) s.mean_change_ms = changes / double(s.changes);
        const size_t slowest_one = std::max<size_t>(1, p99_index);
        const size_t slowest_tenth = std::max<size_t>(1, count_ / 1000);
        double slow_ms = 0;
        for (size_t i = 0; i < slowest_tenth; ++i) slow_ms += t[i];
        s.low01_fps = (1000.0 * double(slowest_tenth)) / slow_ms;
        for (size_t i = slowest_tenth; i < slowest_one; ++i) slow_ms += t[i];
        s.low1_fps = (1000.0 * double(slowest_one)) / slow_ms;
        cached_summary_ = s;
        cached_budget_ms_ = budget_ms;
        summary_current_ = true;
        return s;
    }

private:
    // Anything longer than the entire window contributes the same cutoff.
    // Bounding the bookkeeping also avoids losing short intervals in sums
    // that contain an extremely large recorded stall.
    static double contribution(float sample) { return std::min(double(sample), kHistoryMs); }
    size_t oldest() const { return (next_ + kWindow - count_) % kWindow; }
    void discard_oldest() {
        elapsed_ms_ -= contribution(ring_[oldest()]);
        --count_;
    }

    std::array<float, kWindow> ring_{};
    std::array<bool, kWindow> continued_{};
    size_t next_ = 0, count_ = 0;
    double elapsed_ms_ = 0;
    bool break_pending_ = false;
    mutable Summary cached_summary_;
    mutable double cached_budget_ms_ = 0;
    mutable bool summary_current_ = false;
};

}  // namespace qilin::host
