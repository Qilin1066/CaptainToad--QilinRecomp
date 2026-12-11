// The frame pump: the console's audio DSP renders one frame (5 ms at 48 kHz) of every open renderer on its own
// clock and signals each renderer's event, which is what paces the game's sound thread. Here a loop does that: each
// tick waits for the next frame time, renders every started renderer in the automatic execution mode, sums their
// device sinks and hands the PCM to the output (the family's qilin::host::AudioOut, connected by the core), then
// reports each rendered renderer (the core signals its SystemEvent).
//
// The loop runs either on a thread of the pump's own (start()) or on a thread the caller drives (tick()), for a core
// that wants it on a guest thread so the event can be signalled through the guest's own nn::os.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "nx/audio/client.h"

namespace nx::audio {

class Renderer;

class FramePump : public api::RendererListener {
public:
    // Interleaved PCM16, `channels` per frame, at `rate` Hz.
    using Output = std::function<void(const int16_t* pcm, size_t frames, int channels, unsigned rate)>;
    // After a renderer's frame: the core signals the SystemEvent it gave OpenAudioRenderer.
    using FrameDone = std::function<void(Renderer&)>;

    FramePump(Output output, FrameDone frame_done);
    ~FramePump() override;
    FramePump(const FramePump&) = delete;
    FramePump& operator=(const FramePump&) = delete;

    // Becomes the client's renderer listener (api::set_renderer_listener) until destroyed.
    void attach();

    // Runs the loop on a thread of its own until stop() or destruction.
    void start();
    void stop();

    // One frame: waits for the frame's time (unless `wait` is false), renders, outputs, reports. Returns how many
    // renderers were rendered.
    int tick(bool wait = true);

    // RendererListener
    void opened(Renderer&, bool manual) override;
    void closing(Renderer&) override;
    void rendered(Renderer&, const int16_t* pcm, size_t frames, int channels) override;

private:
    struct Entry {
        Renderer* renderer;
        bool manual;
    };
    Output output_;
    FrameDone frame_done_;
    std::mutex lock_;  // entries_; a renderer is not destroyed while a tick holds it
    std::vector<Entry> entries_;
    std::thread thread_;
    std::mutex run_lock_;
    std::condition_variable run_cv_;
    bool running_ = false;
    bool attached_ = false;
    std::chrono::steady_clock::time_point next_{};
    std::vector<int16_t> frame_, sum_;
    std::vector<int32_t> acc_;
};

}  // namespace nx::audio
