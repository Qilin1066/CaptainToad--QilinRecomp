#include "nx/audio/pump.h"

#include <algorithm>
#include <thread>

#include "nx/audio/renderer.h"
#include "nx/audio/thread_priority.h"

namespace nx::audio {

namespace {
constexpr auto kIdleFrame = std::chrono::microseconds(5000);
}  // namespace

FramePump::FramePump(Output output, FrameDone frame_done)
    : output_(std::move(output)), frame_done_(std::move(frame_done)) {}

FramePump::~FramePump() {
    stop();
    if (attached_) api::set_renderer_listener(nullptr);
}

void FramePump::attach() {
    api::set_renderer_listener(this);
    attached_ = true;
}

void FramePump::start() {
    std::lock_guard lk(run_lock_);
    if (running_) return;
    running_ = true;
    thread_ = std::thread([this] {
        for (;;) {
            {
                std::lock_guard rl(run_lock_);
                if (!running_) return;
            }
            tick(true);
        }
    });
}

void FramePump::stop() {
    {
        std::lock_guard lk(run_lock_);
        if (!running_) return;
        running_ = false;
    }
    run_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void FramePump::opened(Renderer& r, bool manual) {
    const AudioPriorityScope boost;  // the pump waits for lock_: not behind a thread the host put aside
    std::lock_guard lk(lock_);
    entries_.push_back({&r, manual, kNoUpdate});
}

void FramePump::closing(Renderer& r) {
    const AudioPriorityScope boost;
    std::lock_guard lk(lock_);
    std::erase_if(entries_, [&](const Entry& e) { return e.renderer == &r; });
}

void FramePump::rendered(Renderer& r, const int16_t* pcm, size_t frames, int channels) {
    if (output_) output_(pcm, frames, channels, r.sample_rate());
}

void FramePump::set_pace(Pace pace, std::chrono::milliseconds stall) {
    std::lock_guard lk(lock_);
    if (!pace_) {  // a new pace counts from 0; a replaced one keeps its count
        pace_seen_ = -1;
        pace_moved_ = {};
        pace_samples_ = 0;
    }
    pace_ = std::move(pace);
    pace_stall_ = stall;
}

void FramePump::set_lead(std::chrono::milliseconds lead) {
    std::lock_guard lk(lock_);
    lead_ = std::clamp(lead, std::chrono::milliseconds(0), kResync);
}

FramePump::Stats FramePump::take_stats() {
    const AudioPriorityScope boost;
    std::lock_guard lk(lock_);
    const Stats s = stats_;
    stats_ = {};
    return s;
}

void FramePump::set_clock(Clock* clock) { clock_ = clock; }

std::chrono::steady_clock::time_point FramePump::time_now() const {
    return clock_ ? clock_->now() : std::chrono::steady_clock::now();
}

void FramePump::hurry_begin() {
    hurry_waiters_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard rl(run_lock_);  // (the pump's wait checks hurried() under it: the wake is not lost)
    run_cv_.notify_all();
}

void FramePump::hurry_end() { hurry_waiters_.fetch_sub(1, std::memory_order_relaxed); }

void FramePump::hurry_pulse() {
    const int64_t until = (time_now() + kHurryPulse).time_since_epoch().count();
    if (hurry_until_.exchange(until, std::memory_order_relaxed) > time_now().time_since_epoch().count())
        return;  // already hurried: the pump is not waiting on run_cv_ for long
    std::lock_guard rl(run_lock_);
    run_cv_.notify_all();
}

bool FramePump::hurried() const {
    return hurry_waiters_.load(std::memory_order_relaxed) > 0 ||
           hurry_until_.load(std::memory_order_relaxed) > time_now().time_since_epoch().count();
}

bool FramePump::clients_answered() const {
    for (const Entry& e : entries_)
        if (!e.manual && e.renderer->started() && e.rendered_after != kNoUpdate && e.renderer->updates() == e.rendered_after)
            return false;
    return true;
}

bool FramePump::stopping() {
    std::lock_guard rl(run_lock_);
    return !running_ && thread_.joinable();
}

// A short wait with lock_ let go: the host's timers can be coarse (15 ms), so the first 2 ms of a wait yield.
void FramePump::nap(std::unique_lock<std::mutex>& lk, std::chrono::steady_clock::time_point since) {
    lk.unlock();
    if (clock_) clock_->sleep_until(clock_->now() + std::chrono::milliseconds(1));
    else if (std::chrono::steady_clock::now() - since < std::chrono::milliseconds(2)) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::milliseconds(1));
    lk.lock();
}

// Paced: until the guest's time covers the frame, or by the host's clock while the guest's time stands still.
void FramePump::wait_paced(std::unique_lock<std::mutex>& lk, unsigned rate, unsigned samples,
                           std::chrono::steady_clock::duration period) {
    using clock = std::chrono::steady_clock;
    const auto since = time_now();
    while (pace_ && !stopping()) {
        const double guest = pace_();
        const auto now = time_now();
        if (guest != pace_seen_ || pace_moved_ == clock::time_point{}) pace_seen_ = guest, pace_moved_ = now;
        const double ahead = hurried() && clients_answered()
                                 ? double(rate) * std::chrono::duration<double>(kHurryAhead).count()
                                 : 0.0;
        if (double(pace_samples_) + double(samples) <= guest * double(rate) + 0.5 + ahead) {
            pace_samples_ += samples;
            stats_.paced++;
            if (ahead > 0 && double(pace_samples_) > guest * double(rate) + 0.5) stats_.hurried++;
            next_ = {};
            return;
        }
        if (now - pace_moved_ > pace_stall_) {
            if (next_ == clock::time_point{} || now - next_ > kResync) next_ = now;
            if (next_ <= now) {
                next_ += period;
                stats_.stalled++;
                return;
            }
        }
        nap(lk, since);
    }
}

// Paced: each renderer's client has answered the frame before (made an update since), or kUpdateWait went by.
void FramePump::wait_updates(std::unique_lock<std::mutex>& lk) {
    const auto since = time_now();
    for (;;) {
        bool behind = false;
        for (const Entry& e : entries_)
            if (!e.manual && e.renderer->started() && e.rendered_after != kNoUpdate &&
                e.renderer->updates() == e.rendered_after)
                behind = true;
        if (!behind) return;
        if (time_now() - since > kUpdateWait || stopping()) {
            stats_.late_updates++;
            return;
        }
        nap(lk, since);
    }
}

int FramePump::tick(bool wait) {
    using clock = std::chrono::steady_clock;
    std::unique_lock lk(lock_);
    // The frame period: the first renderer's (all of a game's renderers share the output's rate).
    auto period = std::chrono::duration_cast<clock::duration>(kIdleFrame);
    unsigned rate = 48000, samples = 240;
    if (!entries_.empty()) {
        rate = entries_.front().renderer->sample_rate();
        samples = entries_.front().renderer->sample_count();
        period = std::chrono::duration_cast<clock::duration>(std::chrono::nanoseconds(uint64_t{samples} * 1000000000u / rate));
    }
    if (wait && pace_) {
        wait_paced(lk, rate, samples, period);
        wait_updates(lk);
    } else if (wait) {
        const auto now = time_now();
        if (next_ == clock::time_point{}) {
            next_ = now;
        } else if (now - next_ > kResync) {
            // Too far behind to make it all up (the host gave the thread no time, or the computer slept): the time
            // is lost, but the output has run dry, so a lead's worth goes at once and the sound starts again now
            // rather than once the output has gathered its fill at the frame rate.
            stats_.resyncs++;
            stats_.late_us_max = std::max(stats_.late_us_max, std::chrono::duration<double, std::micro>(now - next_).count());
            next_ = now - std::chrono::duration_cast<clock::duration>(lead_);
        } else if (now > next_) {
            stats_.late_us_max = std::max(stats_.late_us_max, std::chrono::duration<double, std::micro>(now - next_).count());
        }
        const auto until = next_;
        next_ += period;
        // Until the frame's time; hurried (a game thread waits for the sound), as soon as the clients have answered
        // the frame before, if no more than kHurryAhead early.
        const auto waiting_since = time_now();
        while (time_now() < until) {
            const bool hurry = hurried();
            if (hurry && until - time_now() <= kHurryAhead) {
                if (clients_answered()) {
                    stats_.hurried++;
                    break;
                }
                nap(lk, waiting_since);  // the sound thread is at work
                continue;
            }
            // Hurried but too early: until kHurryAhead before the time. Else until the time or a hurry.
            const auto wake = hurry ? until - std::chrono::duration_cast<clock::duration>(kHurryAhead) : until;
            bool woken = false;  // by a hurry, not the time
            lk.unlock();
            if (clock_) {
                clock_->sleep_until(wake);
            } else {
                std::unique_lock rl(run_lock_);
                woken = run_cv_.wait_until(rl, wake, [&] { return (!running_ && thread_.joinable()) || (!hurry && hurried()); });
            }
            lk.lock();
            if (stopping()) break;
            if (!hurry && !woken) break;  // the time came (a timer waking a little early counts, as it always has)
        }
    }
    if (!entries_.empty()) {  // the list may have changed while waiting
        rate = entries_.front().renderer->sample_rate();
        samples = entries_.front().renderer->sample_count();
    }
    const auto began = std::chrono::steady_clock::now();
    const int channels = api::output_channels();
    const float volume = api::device_volume();
    acc_.assign(size_t{samples} * size_t(channels), 0);
    int count = 0;
    std::vector<Renderer*>& done = done_;  // kept: no allocation on the pump's thread
    done.clear();
    for (Entry& e : entries_) {
        Renderer& r = *e.renderer;
        if (e.manual || !r.started() || r.sample_rate() != rate || r.sample_count() != samples) continue;
        frame_.resize(acc_.size());
        r.set_device_volume(volume);
        e.rendered_after = r.updates();
        r.render(frame_, channels);
        for (size_t k = 0; k < acc_.size(); k++) acc_[k] += frame_[k];
        const Renderer::Stats rs = r.take_stats();
        stats_.voices += rs.voices_played;
        stats_.aux_underruns += rs.aux_underruns;
        stats_.buffers += rs.buffers_released;
        stats_.starved += rs.starved;
        stats_.peak = std::max(stats_.peak, rs.peak);
        done.push_back(&r);
        count++;
    }
    if (count) {
        sum_.resize(acc_.size());
        for (size_t k = 0; k < acc_.size(); k++) sum_[k] = static_cast<int16_t>(std::clamp(acc_[k], -32768, 32767));
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count();
        stats_.frames++;
        stats_.render_us += us;
        stats_.render_us_max = std::max(stats_.render_us_max, us);
        if (output_) output_(sum_.data(), samples, channels, rate);
    }
    // Reported with the list held, so a renderer is not closed under the callback.
    if (frame_done_)
        for (Renderer* r : done) frame_done_(*r);
    return count;
}

}  // namespace nx::audio
