// The frame pump: the console's audio DSP renders one frame (5 ms at 48 kHz) of every open renderer on its own
// clock and signals each renderer's event, which is what paces the game's sound thread. Here a loop does that: each
// tick waits for the next frame time, renders every started renderer in the automatic execution mode, sums their
// device sinks and hands the PCM to the output (the family's qilin::host::AudioOut, connected by the core), then
// reports each rendered renderer (the core signals its SystemEvent).
//
// Under a replay the guest's time is the frames it has shown, not the host's clock: set_pace() then gives the time
// up to which the pump may render, and each frame also waits (a little) for the game's update of the one before, as
// the console's sound thread always has the DSP's 5 ms for it. Sound then follows the game's frames sample for sample
// whatever the host's speed (a capture of a replay is the same length as the frames it covers).
//
// A game thread that waits for its sound thread (a command's reply, a memory pool's attach) waits on the console for
// the DSP's next frame or two, 5 ms each, and some do it several times in one frame. hurry_begin/hurry_end around such
// a wait, or hurry_pulse at each poll, let the frames come as soon as the client has answered the one before rather
// than at their time, up to kHurryAhead early: the wait is then the sound thread's work, not the frame clock. The
// clock keeps its count (each frame still moves the next one's time on a period), so a hurry only renders early.
//
// The loop runs either on a thread of the pump's own (start()) or on a thread the caller drives (tick()), for a core
// that wants it on a guest thread so the event can be signalled through the guest's own nn::os.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "nx/audio/client.h"
#include "qilin/rt/fine_condition.hpp"

namespace nx::audio {

class Renderer;

class FramePump : public api::RendererListener {
public:
    // Interleaved PCM16, `channels` per frame, at `rate` Hz.
    using Output = std::function<void(const int16_t* pcm, size_t frames, int channels, unsigned rate)>;
    // After a renderer's frame: the core signals the SystemEvent it gave OpenAudioRenderer.
    using FrameDone = std::function<void(Renderer&)>;
    // The guest's time in seconds: frames are rendered up to it (see above). Empty: the host's clock.
    using Pace = std::function<double()>;
    // While the guest's time stands still this long, the host's clock paces the frames (a game that waits for its
    // sound without presenting is not held up).
    static constexpr std::chrono::milliseconds kPaceStall{20};
    // How long a paced frame waits for the client's update of the one before it.
    static constexpr std::chrono::milliseconds kUpdateWait{20};
    // By the host's clock: further behind than this, the missed frames are not made up (start counting again).
    static constexpr std::chrono::milliseconds kResync{100};
    // ... and then this much is rendered at once, so the output, run dry by then, plays again at once (set_lead: the
    // output's own fill).
    static constexpr std::chrono::milliseconds kDefaultLead{40};
    // How far ahead of their time (or under a pace, of the guest's time) hurried frames may go.
    static constexpr std::chrono::milliseconds kHurryAhead{20};
    // How long a hurry_pulse lasts.
    static constexpr std::chrono::milliseconds kHurryPulse{2};

    // Since the last take: frames, the time rendering them took (all renderers, on the pump's thread), voices
    // played, aux returns missing, the loudest sample, and under a pace the frames that waited for the guest's time,
    // went by the host's clock (guest stalled), or found the client's update late.
    struct Stats {
        uint64_t frames = 0, voices = 0, aux_underruns = 0, buffers = 0, starved = 0;
        uint64_t paced = 0, stalled = 0, late_updates = 0;
        uint64_t hurried = 0;  // frames rendered before their time for a waiting game thread
        double render_us = 0, render_us_max = 0;
        // By the host's clock: the latest a frame began against its time (the thread held up), and the times it was
        // so late that the frames missed were given up.
        double late_us_max = 0;
        uint64_t resyncs = 0;
        float peak = 0;
        uint64_t cut = 0;    // voices ended in mid-wave (Renderer::Stats), and the largest step that would have been
        float cut_most = 0;
    };

    FramePump(Output output, FrameDone frame_done);
    ~FramePump() override;
    FramePump(const FramePump&) = delete;
    FramePump& operator=(const FramePump&) = delete;

    // Becomes the client's renderer listener until destroyed, if no listener is already registered.
    void attach();

    // Runs the loop on a thread of its own until stop() or destruction. Call from outside the pump callbacks.
    void start();
    void stop();

    // One frame: waits for the frame's time (unless `wait` is false), renders, outputs, reports. Returns how many
    // renderers were rendered.
    int tick(bool wait = true);

    // `stall`: how long the guest's time may stand still before the host's clock takes over (tests lengthen it).
    void set_pace(Pace pace, std::chrono::milliseconds stall = kPaceStall);
    // How much is rendered at once after falling too far behind (kResync), at most kResync.
    void set_lead(std::chrono::milliseconds lead);
    // How fast the game runs against the console (1: as fast): by the host's clock, frames come that much closer together.
    void set_speed(double speed);
    // Suspend automatic rendering until resumed. A resumed pump starts a fresh wall-clock schedule.
    void set_paused(bool paused);
    // See above: any thread, any time.
    void hurry_begin();
    void hurry_end();
    void hurry_pulse();
    Stats take_stats();

    // The pump's time: the steady clock, or a test's own (whose time moves only when the test moves it or a wait ends,
    // so a test's timings are exact under any load). Set before the pump runs.
    class Clock {
    public:
        virtual ~Clock() = default;
        virtual std::chrono::steady_clock::time_point now() = 0;
        // Returns at `t` (a wait the steady clock's pump would make, by sleeping or by its condition variable).
        virtual void sleep_until(std::chrono::steady_clock::time_point t) = 0;
    };
    void set_clock(Clock* clock);

    // RendererListener
    void opened(Renderer&, bool manual) override;
    void closing(Renderer&) override;
    void rendered(Renderer&, const int16_t* pcm, size_t frames, int channels) override;

    // How long a short wait sleeps before it looks again, `waited` after it began; 0: it only yields. Windows' timers can be
    // coarse (15 ms), so there the first 2 ms yield; elsewhere a sleep of a quarter of a millisecond ends in time, and
    // yielding would keep a core busy (a phone's battery) for nothing.
    static constexpr std::chrono::microseconds nap_length(std::chrono::nanoseconds waited, bool coarse_timers) {
        if (waited >= std::chrono::milliseconds(2)) return std::chrono::milliseconds(1);
        return std::chrono::microseconds(coarse_timers ? 0 : 250);
    }

private:
    static constexpr uint64_t kNoUpdate = ~uint64_t{0};
    struct Entry {
        Renderer* renderer;
        bool manual;
        uint64_t rendered_after = kNoUpdate;  // the renderer's update count when the pump last rendered it
        std::array<int16_t, wire::kMaxChannels> last_sample{};
        int last_channels = 0;
        bool playing = false;  // rendered in the frame under way (decided once: a start or stop meanwhile is the next one's)
    };
    struct FrameFormat {
        unsigned rate = 0, samples = 0;
        bool matches_duration(const Renderer& renderer) const;
    };
    bool stopping();
    bool hurried() const;
    std::chrono::steady_clock::time_point time_now() const;
    bool clients_answered() const;  // lock_ held: each started renderer updated since its last frame
    FrameFormat automatic_format() const;  // lock_ held
    void mix_frame(Entry& entry, unsigned output_samples, int channels);
    void nap(std::unique_lock<std::mutex>& lk, std::chrono::steady_clock::time_point since);
    void wait_paced(std::unique_lock<std::mutex>& lk, unsigned rate, unsigned samples,
                    std::chrono::steady_clock::duration period);
    void wait_updates(std::unique_lock<std::mutex>& lk);
    Output output_;
    FrameDone frame_done_;
    std::mutex lock_;  // entries_; a renderer is not destroyed while a tick holds it
    std::vector<Entry> entries_;
    std::thread thread_;
    std::mutex lifecycle_lock_;  // start and stop, including ownership of the thread while joining
    std::mutex run_lock_;
    qilin::rt::FineCondition run_cv_;  // (waited on for parts of a sound frame, 5 ms)
    bool running_ = false;
    bool stop_requested_ = false;
    bool paused_ = false;  // written with both lock_ and run_lock_ held
    uint64_t pause_revision_ = 0;
    bool attached_ = false;
    std::chrono::steady_clock::time_point next_{};
    std::chrono::milliseconds lead_ = kDefaultLead;
    std::vector<Renderer*> done_;
    // Paced: clock ticks of audio rendered against the guest's time. Audio rendered during a stall is not counted.
    Pace pace_;
    std::chrono::milliseconds pace_stall_ = kPaceStall;
    double pace_seen_ = -1;
    std::chrono::steady_clock::time_point pace_moved_{};
    uint64_t pace_ticks_ = 0;
    Stats stats_;
    Clock* clock_ = nullptr;
    std::atomic<double> speed_{1.0};
    std::atomic<int> hurry_waiters_{0};
    std::atomic<int64_t> hurry_until_{0};  // steady_clock ticks
    std::vector<int16_t> frame_, sum_;
    std::vector<int32_t> acc_;
};

}  // namespace nx::audio
