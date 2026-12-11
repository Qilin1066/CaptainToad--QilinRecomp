#include "nx/audio/pump.h"

#include <algorithm>

#include "nx/audio/renderer.h"

namespace nx::audio {

namespace {
constexpr auto kIdleFrame = std::chrono::microseconds(5000);
constexpr auto kResync = std::chrono::milliseconds(100);  // further behind than this: start counting again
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
    std::lock_guard lk(lock_);
    entries_.push_back({&r, manual});
}

void FramePump::closing(Renderer& r) {
    std::lock_guard lk(lock_);
    std::erase_if(entries_, [&](const Entry& e) { return e.renderer == &r; });
}

void FramePump::rendered(Renderer& r, const int16_t* pcm, size_t frames, int channels) {
    if (output_) output_(pcm, frames, channels, r.sample_rate());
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
    if (wait) {
        const auto now = clock::now();
        if (next_ == clock::time_point{} || now - next_ > kResync) next_ = now;
        const auto until = next_;
        next_ += period;
        if (until > now) {
            lk.unlock();
            std::unique_lock rl(run_lock_);
            run_cv_.wait_until(rl, until, [&] { return !running_ && thread_.joinable(); });
            rl.unlock();
            lk.lock();
        }
    }
    const int channels = api::output_channels();
    const float volume = api::device_volume();
    acc_.assign(size_t{samples} * size_t(channels), 0);
    int count = 0;
    std::vector<Renderer*> done;
    for (const Entry& e : entries_) {
        Renderer& r = *e.renderer;
        if (e.manual || !r.started() || r.sample_rate() != rate || r.sample_count() != samples) continue;
        frame_.resize(acc_.size());
        r.set_device_volume(volume);
        r.render(frame_, channels);
        for (size_t k = 0; k < acc_.size(); k++) acc_[k] += frame_[k];
        done.push_back(&r);
        count++;
    }
    if (count) {
        sum_.resize(acc_.size());
        for (size_t k = 0; k < acc_.size(); k++) sum_[k] = static_cast<int16_t>(std::clamp(acc_[k], -32768, 32767));
        if (output_) output_(sum_.data(), samples, channels, rate);
    }
    // Reported with the list held, so a renderer is not closed under the callback.
    if (frame_done_)
        for (Renderer* r : done) frame_done_(*r);
    return count;
}

}  // namespace nx::audio
