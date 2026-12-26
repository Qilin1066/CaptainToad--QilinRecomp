#include "nx/audio/pump.h"

#include <algorithm>
#include <cmath>
#include <thread>

#include "nx/audio/renderer.h"
#include "nx/audio/thread_priority.h"

namespace nx::audio {

namespace {
constexpr auto kIdleFrame = std::chrono::microseconds(5000);
constexpr unsigned kPaceTicksPerSecond = 96000;  // an integer number of ticks per sample at 32 and 48 kHz
}  // namespace

FramePump::FramePump(Output output, FrameDone frame_done)
    : output_(std::move(output)), frame_done_(std::move(frame_done)) {}

FramePump::~FramePump() {
    stop();
    if (attached_) api::replace_renderer_listener(this, nullptr);
}

void FramePump::attach() {
    if (!attached_) attached_ = api::replace_renderer_listener(nullptr, this);
}

void FramePump::start() {
    const std::lock_guard lifecycle(lifecycle_lock_);
    std::lock_guard lk(run_lock_);
    if (running_) return;
    thread_ = std::thread([this] {
        for (;;) {
            {
                std::lock_guard rl(run_lock_);
                if (!running_) return;
            }
            tick(true);
        }
    });
    running_ = true;
}

void FramePump::stop() {
    const std::lock_guard lifecycle(lifecycle_lock_);
    {
        std::lock_guard lk(run_lock_);
        if (!running_) return;
        running_ = false;
        stop_requested_ = true;
    }
    run_cv_.notify_all();
    thread_.join();
    const std::lock_guard lk(run_lock_);
    stop_requested_ = false;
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
        pace_ticks_ = 0;
    }
    pace_ = std::move(pace);
    pace_stall_ = stall;
}

void FramePump::set_lead(std::chrono::milliseconds lead) {
    std::lock_guard lk(lock_);
    lead_ = std::clamp(lead, std::chrono::milliseconds(0), kResync);
}

void FramePump::set_speed(double speed) {
    speed_.store(std::isfinite(speed) ? std::clamp(speed, 0.9, 1.1) : 1.0, std::memory_order_relaxed);
}

void FramePump::set_paused(bool paused) {
    {
        const std::lock_guard lk(lock_);
        const std::lock_guard state(run_lock_);
        if (paused_ == paused) return;
        paused_ = paused;
        ++pause_revision_;
        next_ = {};
    }
    run_cv_.notify_all();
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
    const auto now = time_now();
    const int64_t until = (now + kHurryPulse).time_since_epoch().count();
    int64_t previous = hurry_until_.load(std::memory_order_relaxed);
    while (previous < until && !hurry_until_.compare_exchange_weak(previous, until, std::memory_order_relaxed)) {
    }
    if (previous > now.time_since_epoch().count())
        return;  // already hurried: the pump is not waiting on run_cv_ for long
    std::lock_guard rl(run_lock_);
    run_cv_.notify_all();
}

bool FramePump::hurried() const {
    return hurry_waiters_.load(std::memory_order_relaxed) > 0 ||
           hurry_until_.load(std::memory_order_relaxed) > time_now().time_since_epoch().count();
}

bool FramePump::clients_answered() const {
    const FrameFormat format = automatic_format();
    for (const Entry& e : entries_)
        if (!e.manual && e.renderer->started() && format.matches_duration(*e.renderer) &&
            e.rendered_after != kNoUpdate && e.renderer->updates() == e.rendered_after)
            return false;
    return true;
}

bool FramePump::FrameFormat::matches_duration(const Renderer& renderer) const {
    return uint64_t(samples) * renderer.sample_rate() == uint64_t(rate) * renderer.sample_count();
}

FramePump::FrameFormat FramePump::automatic_format() const {
    FrameFormat format;
    for (const Entry& e : entries_) {
        const Renderer& renderer = *e.renderer;
        if (e.manual || !renderer.started()) continue;
        if (!format.rate || (renderer.sample_rate() > format.rate && format.matches_duration(renderer)))
            format = {renderer.sample_rate(), renderer.sample_count()};
    }
    return format;
}

void FramePump::mix_frame(Entry& entry, unsigned output_samples, int channels) {
    const unsigned native_samples = entry.renderer->sample_count();
    if (native_samples == output_samples) {
        for (size_t i = 0; i < frame_.size(); ++i) acc_[i] += frame_[i];
    } else {
        // One source-sample delay allows interpolation across frame boundaries
        // without reading from the renderer's next frame.
        unsigned phase = 0;
        for (size_t i = 0; i < acc_.size(); i += size_t(channels), phase += native_samples) {
            const size_t source = size_t(phase / output_samples) * size_t(channels);
            const int weight = int(phase % output_samples);
            for (int c = 0; c < channels; ++c) {
                const int next = frame_[source + size_t(c)];
                const int previous = source ? frame_[source + size_t(c) - size_t(channels)] :
                    entry.last_channels == channels ? entry.last_sample[size_t(c)] : next;
                acc_[i + size_t(c)] += previous + (next - previous) * weight / int(output_samples);
            }
        }
    }
    std::copy_n(frame_.end() - channels, channels, entry.last_sample.begin());
    entry.last_channels = channels;
}

bool FramePump::stopping() {
    std::lock_guard rl(run_lock_);
    return stop_requested_;
}

// A short wait with lock_ let go.
void FramePump::nap(std::unique_lock<std::mutex>& lk, std::chrono::steady_clock::time_point since) {
#if defined(_WIN32)
    constexpr bool coarse_timers = true;
#else
    constexpr bool coarse_timers = false;
#endif
    lk.unlock();
    if (clock_) clock_->sleep_until(clock_->now() + std::chrono::milliseconds(1));
    else if (const auto nap = nap_length(std::chrono::steady_clock::now() - since, coarse_timers); nap.count() == 0) std::this_thread::yield();
    else std::this_thread::sleep_for(nap);
    lk.lock();
}

// Paced: until the guest's time covers the frame, or by the host's clock while the guest's time stands still.
void FramePump::wait_paced(std::unique_lock<std::mutex>& lk, unsigned rate, unsigned samples,
                           std::chrono::steady_clock::duration period) {
    using clock = std::chrono::steady_clock;
    const auto since = time_now();
    const uint64_t pause_revision = pause_revision_;
    const uint64_t ticks_per_sample = kPaceTicksPerSecond / rate;
    const uint64_t frame_ticks = samples * ticks_per_sample;
    while (pace_ && pause_revision == pause_revision_ && !stopping()) {
        const double reading = pace_();
        const double guest = std::isfinite(reading) && reading > 0.0 ? reading : 0.0;
        const auto now = time_now();
        if (guest != pace_seen_) pace_seen_ = guest, pace_moved_ = now;
        const double ahead = hurried() && clients_answered()
                                 ? kPaceTicksPerSecond * std::chrono::duration<double>(kHurryAhead).count()
                                 : 0.0;
        const double target = guest * kPaceTicksPerSecond + 0.5 * double(ticks_per_sample);
        if (double(pace_ticks_) + double(frame_ticks) <= target + ahead) {
            pace_ticks_ += frame_ticks;
            stats_.paced++;
            if (ahead > 0 && double(pace_ticks_) > target) stats_.hurried++;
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
    const uint64_t pause_revision = pause_revision_;
    for (;;) {
        if (clients_answered()) return;
        if (pause_revision != pause_revision_ || stopping()) return;
        if (time_now() - since > kUpdateWait) {
            stats_.late_updates++;
            return;
        }
        nap(lk, since);
    }
}

int FramePump::tick(bool wait) {
    using clock = std::chrono::steady_clock;
    std::unique_lock lk(lock_);
    if (paused_) {
        if (wait) {
            std::unique_lock state(run_lock_);
            lk.unlock();
            run_cv_.wait(state, [&] { return !paused_ || stop_requested_; });
        }
        return 0;
    }
    const uint64_t pause_revision = pause_revision_;
    // Manual renderers use a separate output path.
    auto period = std::chrono::duration_cast<clock::duration>(kIdleFrame);
    const FrameFormat scheduled = automatic_format();
    if (scheduled.rate)
        period = std::chrono::duration_cast<clock::duration>(
            std::chrono::nanoseconds(uint64_t{scheduled.samples} * 1'000'000'000u / scheduled.rate));
    if (wait && pace_ && scheduled.rate) {
        wait_paced(lk, scheduled.rate, scheduled.samples, period);
        if (pause_revision == pause_revision_) wait_updates(lk);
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
        const double speed = speed_.load(std::memory_order_relaxed);
        next_ += speed == 1.0 ? period : std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(period) / speed);
        // Until the frame's time; hurried (a game thread waits for the sound), as soon as the clients have answered
        // the frame before, if no more than kHurryAhead early.
        const auto waiting_since = time_now();
        while (pause_revision == pause_revision_ && !stopping() && time_now() < until) {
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
                woken = run_cv_.wait_until(rl, wake, [&] {
                    return pause_revision != pause_revision_ || stop_requested_ || (!hurry && hurried());
                });
            }
            lk.lock();
            if (stopping()) break;
            if (!hurry && !woken) break;  // the time came (a timer waking a little early counts, as it always has)
        }
    }
    if (pause_revision != pause_revision_ || (wait && stopping())) return 0;
    const FrameFormat current = automatic_format();  // the list may have changed while waiting
    if (!current.rate) return 0;
    const auto began = std::chrono::steady_clock::now();
    const int channels = api::output_channels();
    const float volume = api::device_volume();
    // One renderer, as this game has, is the output as it is: only two or more are added up.
    size_t playing = 0;
    for (Entry& e : entries_) {
        e.playing = !e.manual && e.renderer->started() && current.matches_duration(*e.renderer);
        playing += e.playing;
    }
    if (playing > 1) acc_.assign(size_t{current.samples} * size_t(channels), 0);
    int count = 0;
    std::vector<Renderer*>& done = done_;  // kept: no allocation on the pump's thread
    done.clear();
    for (Entry& e : entries_) {
        Renderer& r = *e.renderer;
        if (!e.playing) {
            e.last_channels = 0;
            e.rendered_after = kNoUpdate;
            continue;
        }
        frame_.resize(size_t{r.sample_count()} * size_t(channels));
        r.set_device_volume(volume);
        e.rendered_after = r.updates();
        r.render(frame_, channels);
        if (playing > 1) mix_frame(e, current.samples, channels);
        else e.last_channels = 0;  // (a second one joining starts afresh)
        const Renderer::Stats rs = r.take_stats();
        stats_.voices += rs.voices_played;
        stats_.aux_underruns += rs.aux_underruns;
        stats_.buffers += rs.buffers_released;
        stats_.starved += rs.starved;
        stats_.peak = std::max(stats_.peak, rs.peak);
        stats_.cut += rs.cut;
        stats_.cut_most = std::max(stats_.cut_most, rs.cut_most);
        done.push_back(&r);
        count++;
    }
    if (count) {
        if (playing > 1) {
            sum_.resize(acc_.size());
            for (size_t k = 0; k < acc_.size(); k++) sum_[k] = static_cast<int16_t>(std::clamp(acc_[k], -32768, 32767));
        }
        const std::vector<int16_t>& mixed = playing > 1 ? sum_ : frame_;
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count();
        stats_.frames++;
        stats_.render_us += us;
        stats_.render_us_max = std::max(stats_.render_us_max, us);
        if (output_) output_(mixed.data(), current.samples, channels, current.rate);
    }
    // Reported with the list held, so a renderer is not closed under the callback.
    if (frame_done_)
        for (Renderer* r : done) frame_done_(*r);
    return count;
}

}  // namespace nx::audio
