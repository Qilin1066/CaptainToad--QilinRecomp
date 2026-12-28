// The audio renderer's server side: what audren:u does with the client's updates, and the DSP's work for one audio
// frame (voices decoded, resampled, filtered and mixed; sub-mixes folded into the final mix; aux effects; sinks).
// Guest addresses in the updates (wave buffers, ADPCM coefficients and contexts, aux rings, circular sinks) are host
// addresses (docs/runtime-interfaces.md); the renderer reads and writes them directly.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

#include "nx/audio/dsp.h"
#include "nx/audio/wire.h"

namespace nx::audio {

// nn::audio results (module 153).
constexpr uint32_t make_result(uint32_t description) { return 153u | description << 9; }
constexpr uint32_t kResultSuccess = 0;
constexpr uint32_t kResultOutOfResource = make_result(2);
constexpr uint32_t kResultInvalidArgument = make_result(41);  // also a malformed update
constexpr uint32_t kResultUnsupportedRevision = make_result(42);
constexpr uint32_t kResultNotSupported = make_result(513);

using RendererParams = wire::Parameter;

bool valid_params(const RendererParams&);
// The guest work buffer the renderer asks for. Its state is host memory, so this is small.
size_t work_buffer_size(const RendererParams&);
// The sizes RequestUpdate's input, output and performance buffers take for these parameters.
size_t update_in_size(const RendererParams&);
size_t update_out_size(const RendererParams&);
uint32_t memory_pool_count(const RendererParams&);
uint32_t channel_resource_count(const RendererParams&);

class Renderer {
public:
    explicit Renderer(const RendererParams&);
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    const RendererParams& params() const { return params_; }
    uint32_t sample_rate() const { return static_cast<uint32_t>(params_.sample_rate); }
    uint32_t sample_count() const { return static_cast<uint32_t>(params_.sample_count); }

    // The client's update block in, the renderer's answer out (the RequestUpdate format). `performance` (may be
    // empty) gets one frame header. Returns an nn::Result: 0, or kResultInvalidArgument for a malformed block.
    uint32_t request_update(std::span<const uint8_t> in, std::span<uint8_t> out, std::span<uint8_t> performance);

    // One audio frame: sample_count() frames of the first device sink's input, interleaved, `channels` (1, 2 or 6)
    // per frame (6 to 2 through the sink's down-mix). Stopped: silence, and nothing advances.
    void render(std::span<int16_t> out, int channels);

    void start();
    void stop();
    bool started() const;
    uint64_t elapsed_frames() const;
    // Updates the client has made (successful request_update calls): the pump's lockstep under a paced run.
    uint64_t updates() const;
    // The output device's volume (nn::audio::SetAudioDeviceOutputVolume), applied at the device sink.
    void set_device_volume(float volume);
    void set_rendering_time_limit(int percent);
    int rendering_time_limit() const;

    // Statistics for logs and tests.
    struct Stats {
        uint64_t frames = 0, voices_played = 0, buffers_released = 0, aux_underruns = 0;
        uint64_t starved = 0;  // voice frames cut short by an empty queue (not an end of stream)
        float peak = 0;  // largest device sink sample, PCM16 scale
        uint64_t cut = 0;     // voices that stopped, paused or changed mixes with their wave away from zero
        float cut_most = 0;   // the largest such step in a mix buffer, PCM16 scale
    };
    // Everything since the last take (then counted afresh).
    Stats take_stats();

private:
    struct Voice {
        wire::VoiceIn in{};
        dsp::AdpcmCoefficients coef{};
        wire::WaveBufferIn buffers[wire::kWaveBuffers]{};
        bool valid[wire::kWaveBuffers]{}, pending[wire::kWaveBuffers]{};
        enum class State : uint8_t { Stopped, Started, Paused, Stopping } state = State::Stopped;
        uint32_t flush = 0, flush_from = 0;
        unsigned index = 0;
        uint64_t offset = 0;  // samples played of the current buffer, from its start
        int32_t loops = 0;
        bool begun = false;  // the current buffer's start (ADPCM context) has been applied
        dsp::AdpcmHistory adpcm;
        uint64_t played = 0;
        uint32_t consumed = 0, drops = 0;
        uint64_t fraction = 0;
        float history[wire::kMaxChannels][dsp::kResampleHistory]{};
        dsp::BiquadState biquad[2][wire::kMaxChannels]{};
        bool biquad_on[2]{};  // each filter's state as of the last frame: switched on, it starts from rest
        int32_t last_mix = -1;  // the mix the ramps' previous volumes were for (another: they start from 0)
        float previous_volume = 0;
        wire::BiquadIn filter[2]{};  // each filter as it last ran (one switched off is faded out with it)
        bool gap = false;            // the queue ran dry in mid-stream: silence until the game's next buffer
        float source_last[wire::kMaxChannels]{};  // the last decoded sample
        float bridge[wire::kMaxChannels]{};       // what is still added to smooth the gap's edges
        float last[wire::kMaxChannels]{};  // the last frame's last sample, before the volumes
        bool sounding = false;             // it was mixed in the last frame (else its volumes start from 0)
    };
    struct Mix {
        wire::MixIn in{};
        int offset = 0;  // first mix buffer
        float previous_volume = 1;
        float previous_mix[wire::kMaxMixBuffers][wire::kMaxMixBuffers]{};
        bool fresh = true;
    };
    struct Sink {
        wire::SinkIn in{};
        uint32_t write_offset = 0;  // circular: next byte
        float previous_volume = 1;
    };

    void reset_voice(Voice&);
    void update_voice(const wire::VoiceIn&);
    void prepare_voice(Voice&);
    void skip_empty(Voice&);
    void finish_buffer(Voice&);
    void decode(Voice&, uint64_t count, float* const* dst);
    void bridge_gap(Voice&, uint64_t produced, uint64_t count, bool starved, float* const* dst);
    void render_voice(Voice&);
    // A voice that was heard up to the last frame and isn't any more: what it left each buffer of its mix at fades
    // out from there (fade_ends), where it would have dropped to nothing from one sample to the next, a click.
    void let_end(Voice&);
    void fade_ends(const Mix&);
    void rebuild_mix_order();
    void rebuild_effect_order();
    // An aux effect's return, for the frames the game sends none in time: where it stopped, faded out, and in again.
    struct AuxReturn {
        std::array<float, wire::kMaxMixBuffers> last{};
        bool playing = false, missed = false;
    };
    void apply_effects(int mix);
    void apply_aux(Mix& mix, const wire::EffectIn& e, AuxReturn& back);
    void write_circular(Sink&);
    float* buffer(int index) { return mix_buffers_.data() + static_cast<size_t>(index) * sample_count(); }
    bool mix_used(int32_t id) const { return id >= 0 && id < static_cast<int32_t>(mixes_.size()) && mixes_[id].in.in_use; }
    void render_locked(std::span<int16_t> out, int channels);

    RendererParams params_;
    mutable std::mutex mutex_;
    bool started_ = false;
    uint64_t elapsed_ = 0;
    float device_volume_ = 1;
    int time_limit_ = 100;
    uint64_t behavior_flags_ = 0;
    std::vector<Voice> voices_;
    std::vector<uint64_t> active_voice_slots_;  // bits for the voice allocations currently in use
    std::vector<wire::ChannelResourceIn> channels_;
    std::vector<std::array<float, wire::kMaxMixBuffers>> previous_channel_mix_;
    std::vector<Mix> mixes_;
    std::vector<wire::EffectIn> effects_;
    std::vector<AuxReturn> aux_returns_;
    std::vector<Sink> sinks_;
    std::vector<wire::MemoryPoolIn> pools_;
    std::vector<wire::ChannelResourceIn> update_channels_;
    std::vector<wire::VoiceIn> update_voices_;
    std::vector<wire::MixIn> update_mixes_;
    std::vector<float> mix_buffers_;
    std::vector<float> ends_;  // a mix buffer: the level its ended voices are fading out from
    // scratch: decoded source with history, per channel; one frame per channel
    std::vector<float> source_[wire::kMaxChannels];
    std::vector<float> voice_out_[wire::kMaxChannels];
    std::vector<float> unfiltered_;  // a voice before a filter being switched on or off
    std::vector<int> mix_order_, mix_depth_;
    std::vector<int> effect_order_;
    std::vector<std::size_t> effect_offsets_;
    Stats stats_;
    uint64_t updates_ = 0;
};

}  // namespace nx::audio
