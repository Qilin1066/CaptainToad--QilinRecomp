// The audio renderer's server side. The voice lifetime (play state, when wave buffers are taken and given back,
// flushes, end of stream) follows Ryujinx.Audio's VoiceInfo and DataSourceHelper (MIT, see THIRD-PARTY-NOTICES.md);
// the update parsing, mixing, resampling and aux rings are this project's.
#include "nx/audio/renderer.h"
#include "nx/audio/thread_priority.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace nx::audio {

namespace {

// A stable sort in place: std::stable_sort asks for a buffer each call, and these run on the pump's thread every frame
// over a few entries.
template <class Less>
void insertion_sort(std::vector<int>& v, Less less) {
    for (size_t i = 1; i < v.size(); i++) {
        const int x = v[i];
        size_t j = i;
        for (; j > 0 && less(x, v[j - 1]); j--) v[j] = v[j - 1];
        v[j] = x;
    }
}

constexpr uint32_t kMaxSampleCount = 4800;
constexpr uint64_t kMaxStep = uint64_t{8} << 32;  // source samples per output sample (pitch and rate together)

template <class T>
T read(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

}  // namespace

bool valid_params(const RendererParams& p) {
    if (p.sample_rate != 48000 && p.sample_rate != 32000) return false;
    if (p.sample_count <= 0 || static_cast<uint32_t>(p.sample_count) > kMaxSampleCount) return false;
    if (p.mix_buffer_count <= 0 || p.mix_buffer_count > 0x1000) return false;
    if (p.submix_count < 0 || p.submix_count > 0x100) return false;
    if (p.voice_count <= 0 || p.voice_count > 0x400) return false;
    if (p.sink_count <= 0 || p.sink_count > 0x100) return false;
    if (p.effect_count < 0 || p.effect_count > 0x100) return false;
    if (p.performance_frame_count < 0 || p.splitter_count < 0 || p.splitter_destination_count < 0) return false;
    return true;
}

size_t work_buffer_size(const RendererParams&) { return 0x4000; }

uint32_t memory_pool_count(const RendererParams& p) {
    return static_cast<uint32_t>(p.effect_count) + 4u * static_cast<uint32_t>(p.voice_count);
}
uint32_t channel_resource_count(const RendererParams& p) {
    return static_cast<uint32_t>(p.voice_count) * wire::kMaxChannels;
}

size_t update_in_size(const RendererParams& p) {
    return sizeof(wire::UpdateHeader) + sizeof(wire::BehaviorIn) + memory_pool_count(p) * sizeof(wire::MemoryPoolIn) +
           channel_resource_count(p) * sizeof(wire::ChannelResourceIn) + size_t(p.voice_count) * sizeof(wire::VoiceIn) +
           size_t(p.effect_count) * sizeof(wire::EffectIn) + size_t(p.submix_count + 1) * sizeof(wire::MixIn) +
           size_t(p.sink_count) * sizeof(wire::SinkIn) + sizeof(wire::PerformanceIn);
}

size_t update_out_size(const RendererParams& p) {
    return sizeof(wire::UpdateHeader) + memory_pool_count(p) * sizeof(wire::MemoryPoolOut) +
           size_t(p.voice_count) * sizeof(wire::VoiceOut) + size_t(p.effect_count) * sizeof(wire::EffectOut) +
           size_t(p.sink_count) * sizeof(wire::SinkOut) + sizeof(wire::PerformanceOut) + wire::kBehaviorOutSize +
           wire::kRenderInfoOutSize;
}

Renderer::Renderer(const RendererParams& p) : params_(p) {
    voices_.resize(size_t(std::max(p.voice_count, 0)));
    channels_.resize(channel_resource_count(p));
    previous_channel_mix_.resize(channels_.size());
    mixes_.resize(size_t(std::max(p.submix_count, 0)) + 1);
    mix_order_.reserve(mixes_.size());
    effects_.resize(size_t(std::max(p.effect_count, 0)));
    effect_order_.reserve(effects_.size());
    sinks_.resize(size_t(std::max(p.sink_count, 0)));
    pools_.resize(memory_pool_count(p));
    mix_buffers_.resize(size_t(std::max(p.mix_buffer_count, 0)) * sample_count());
    const size_t frame = sample_count();
    for (int c = 0; c < wire::kMaxChannels; c++) {
        source_[c].resize(frame * (kMaxStep >> 32) + dsp::kResampleHistory + 2);
        voice_out_[c].resize(frame);
    }
    for (auto& m : previous_channel_mix_) m.fill(0);
}

void Renderer::start() {
    std::lock_guard lk(mutex_);
    started_ = true;
}
void Renderer::stop() {
    std::lock_guard lk(mutex_);
    started_ = false;
}
bool Renderer::started() const {
    std::lock_guard lk(mutex_);
    return started_;
}
uint64_t Renderer::elapsed_frames() const {
    std::lock_guard lk(mutex_);
    return elapsed_;
}
uint64_t Renderer::updates() const {
    std::lock_guard lk(mutex_);
    return updates_;
}
void Renderer::set_device_volume(float volume) {
    std::lock_guard lk(mutex_);
    device_volume_ = std::clamp(volume, 0.0f, 1.0f);
}
void Renderer::set_rendering_time_limit(int percent) {
    std::lock_guard lk(mutex_);
    time_limit_ = std::clamp(percent, 0, 100);
}
int Renderer::rendering_time_limit() const {
    std::lock_guard lk(mutex_);
    return time_limit_;
}
Renderer::Stats Renderer::take_stats() {
    std::lock_guard lk(mutex_);
    const Stats s = stats_;
    stats_ = {};  // counts since the last take (the pump sums them per second)
    return s;
}

// ---- update ------------------------------------------------------------------------------------------------------

void Renderer::reset_voice(Voice& v) {
    const wire::VoiceIn in = v.in;
    v = Voice{};
    v.in = in;
}

void Renderer::update_voice(const wire::VoiceIn& in) {
    Voice& v = voices_[in.id];
    if (in.is_new || !in.in_use) reset_voice(v);
    const uint64_t old_extra = v.in.extra_address;
    v.in = in;
    if (!in.in_use) return;
    if (in.sample_format == wire::SampleFormat::Adpcm && in.extra_address &&
        in.extra_size >= sizeof(dsp::AdpcmCoefficients) && (in.is_new || in.extra_address != old_extra))
    {
        const auto* extra = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(in.extra_address));
        std::memcpy(&v.coef, extra, sizeof v.coef);
        // AdpcmParameter: the coefficients, then the context the voice starts from (predictor/scale, two samples).
        if (in.is_new && in.extra_size >= 0x26) {
            std::memcpy(&v.adpcm.h1, extra + 0x22, 2);
            std::memcpy(&v.adpcm.h2, extra + 0x24, 2);
        }
    }
    // The DSP's play state: Stop on a playing voice becomes Stopping, which the next frame turns into Stopped after
    // giving back every queued buffer.
    if (in.play_state == wire::PlayState::Started) {
        v.state = Voice::State::Started;
    } else if (in.play_state == wire::PlayState::Paused) {
        if (v.state != Voice::State::Stopped) v.state = Voice::State::Paused;
    } else if (v.state != Voice::State::Stopped) {
        v.state = Voice::State::Stopping;
    }
    // A buffer the client has not sent before waits until a frame finds the voice playing. Only the client's queue
    // counts: wave_buffer_count slots from wave_buffer_index.
    for (unsigned n = 0; n < std::min<uint32_t>(in.wave_buffer_count, wire::kWaveBuffers); n++) {
        const unsigned i = (in.wave_buffer_index + n) % wire::kWaveBuffers;
        if (in.wave_buffers[i].sent) continue;
        v.buffers[i] = in.wave_buffers[i];
        v.pending[i] = true;
    }
    v.flush += in.flush_wave_buffer_count;
    v.flush_from = in.wave_buffer_index;
    if (in.clear_voice_drop) v.drops = 0;
}

uint32_t Renderer::request_update(std::span<const uint8_t> in, std::span<uint8_t> out,
                                  std::span<uint8_t> performance) {
    if (in.size() < sizeof(wire::UpdateHeader)) return kResultInvalidArgument;
    const auto h = read<wire::UpdateHeader>(in.data());
    if (!wire::is_revision_magic(h.revision)) return kResultUnsupportedRevision;
    if (h.total > in.size()) return kResultInvalidArgument;
    const RendererParams& p = params_;
    const size_t vc = voices_.size(), ec = effects_.size(), mc = mixes_.size(), sc = sinks_.size();
    // Every section's size is fixed by the parameters (channel resources and splitters may be fewer / none).
    if (h.behavior != sizeof(wire::BehaviorIn) || h.memory_pools != pools_.size() * sizeof(wire::MemoryPoolIn) ||
        h.voice_resources % sizeof(wire::ChannelResourceIn) ||
        h.voice_resources / sizeof(wire::ChannelResourceIn) > channels_.size() ||
        h.voices != vc * sizeof(wire::VoiceIn) || h.effects != ec * sizeof(wire::EffectIn) ||
        h.mixes != mc * sizeof(wire::MixIn) || h.sinks != sc * sizeof(wire::SinkIn) ||
        (h.performance != 0 && h.performance != sizeof(wire::PerformanceIn)) || h.splitters != 0)
        return kResultInvalidArgument;
    const size_t need = sizeof h + size_t{h.behavior} + h.memory_pools + h.voice_resources + h.voices + h.effects +
                        h.splitters + h.mixes + h.sinks + h.performance + h.render_info;
    if (need != h.total) return kResultInvalidArgument;
    if (out.size() < update_out_size(p)) return kResultInvalidArgument;

    // The pump renders under the same lock: while the game's thread holds it, it runs at the pump's priority.
    const AudioPriorityScope boost;
    std::lock_guard lk(mutex_);
    const uint8_t* at = in.data() + sizeof h;
    behavior_flags_ = read<wire::BehaviorIn>(at).flags;
    at += h.behavior;
    const uint8_t* pools = at;
    at += h.memory_pools;
    for (size_t i = 0; i < h.voice_resources / sizeof(wire::ChannelResourceIn); i++) {
        const auto ch = read<wire::ChannelResourceIn>(at + i * sizeof(wire::ChannelResourceIn));
        if (ch.id >= channels_.size()) return kResultInvalidArgument;
        channels_[ch.id] = ch;
    }
    at += h.voice_resources;
    for (size_t i = 0; i < vc; i++) {
        const auto v = read<wire::VoiceIn>(at + i * sizeof(wire::VoiceIn));
        if (v.in_use && (v.id >= vc || v.channel_count < 1 || v.channel_count > wire::kMaxChannels ||
                         v.wave_buffer_index >= wire::kWaveBuffers))
            return kResultInvalidArgument;
        if (v.id < vc) update_voice(v);
    }
    at += h.voices;
    for (size_t i = 0; i < ec; i++) effects_[i] = read<wire::EffectIn>(at + i * sizeof(wire::EffectIn));
    at += h.effects;
    at += h.splitters;
    for (size_t i = 0; i < mc; i++) {
        Mix& m = mixes_[i];
        const auto x = read<wire::MixIn>(at + i * sizeof(wire::MixIn));
        if (x.in_use && (x.buffer_count < 0 || x.buffer_count > wire::kMaxMixBuffers)) return kResultInvalidArgument;
        if (x.in_use && !m.in.in_use) m.fresh = true;
        m.in = x;
    }
    at += h.mixes;
    for (size_t i = 0; i < sc; i++) {
        const auto s = read<wire::SinkIn>(at + i * sizeof(wire::SinkIn));
        Sink& k = sinks_[i];
        if (!s.in_use || s.type != k.in.type ||
            (s.type == wire::SinkType::CircularBuffer &&
             (s.circular.address != k.in.circular.address || s.circular.size != k.in.circular.size)))
            k.write_offset = 0;
        k.in = s;
    }
    // Mix buffer layout: the final mix first, then each sub-mix in use, in id order.
    int offset = 0;
    for (auto& m : mixes_) {
        m.offset = offset;
        if (m.in.in_use) offset += m.in.buffer_count;
    }
    if (offset > p.mix_buffer_count) return kResultInvalidArgument;

    // ---- the answer
    wire::UpdateHeader o{};
    o.revision = wire::revision_magic(wire::kRevision);
    o.memory_pools = static_cast<uint32_t>(pools_.size() * sizeof(wire::MemoryPoolOut));
    o.voices = static_cast<uint32_t>(vc * sizeof(wire::VoiceOut));
    o.effects = static_cast<uint32_t>(ec * sizeof(wire::EffectOut));
    o.sinks = static_cast<uint32_t>(sc * sizeof(wire::SinkOut));
    o.performance = sizeof(wire::PerformanceOut);
    o.behavior = wire::kBehaviorOutSize;
    o.render_info = wire::kRenderInfoOutSize;
    o.total = static_cast<uint32_t>(update_out_size(p));
    std::memset(out.data(), 0, o.total);
    uint8_t* w = out.data();
    std::memcpy(w, &o, sizeof o);
    w += sizeof o;
    for (size_t i = 0; i < pools_.size(); i++) {
        auto pool = read<wire::MemoryPoolIn>(pools + i * sizeof(wire::MemoryPoolIn));
        if (pool.state == wire::PoolState::RequestAttach) pool.state = wire::PoolState::Attached;
        else if (pool.state == wire::PoolState::RequestDetach) pool.state = wire::PoolState::Detached;
        pools_[i] = pool;
        const wire::MemoryPoolOut po{pool.state, {}};
        std::memcpy(w, &po, sizeof po);
        w += sizeof po;
    }
    for (const Voice& v : voices_) {
        const wire::VoiceOut vo{v.played, v.consumed, v.drops};
        std::memcpy(w, &vo, sizeof vo);
        w += sizeof vo;
    }
    for (const auto& e : effects_) {
        wire::EffectOut eo{};
        eo.status = e.type == wire::EffectType::Invalid ? wire::EffectStatus::Invalid
                    : e.enabled                       ? wire::EffectStatus::Enabled
                                                      : wire::EffectStatus::Disabled;
        std::memcpy(w, &eo, sizeof eo);
        w += sizeof eo;
    }
    for (const Sink& s : sinks_) {
        wire::SinkOut so{};
        if (s.in.in_use && s.in.type == wire::SinkType::CircularBuffer) so.last_written_offset = s.write_offset;
        std::memcpy(w, &so, sizeof so);
        w += sizeof so;
    }
    w += sizeof(wire::PerformanceOut);
    w += wire::kBehaviorOutSize;
    std::memcpy(w, &elapsed_, sizeof elapsed_);

    if (performance.size() >= sizeof(wire::PerformanceFrameHeader)) {
        wire::PerformanceFrameHeader ph{};
        ph.magic = wire::kPerformanceMagic;
        ph.frame_index = static_cast<uint32_t>(elapsed_);
        std::memcpy(performance.data(), &ph, sizeof ph);
    }
    updates_++;
    return kResultSuccess;
}

// ---- voices ------------------------------------------------------------------------------------------------------

namespace {
bool buffer_empty(const wire::WaveBufferIn& b) { return !b.address || !b.size || b.end <= b.start; }
}  // namespace

// A buffer without samples counts as played as soon as it is reached, so it does not hold up those behind it (an
// endless empty loop starves the voice, as on the DSP).
void Renderer::skip_empty(Voice& v) {
    while (v.valid[v.index] && buffer_empty(v.buffers[v.index])) {
        const wire::WaveBufferIn& b = v.buffers[v.index];
        if (b.loop && b.loop_count < 0) break;
        finish_buffer(v);
    }
}

void Renderer::finish_buffer(Voice& v) {
    const bool eos = v.buffers[v.index].end_of_stream;
    v.valid[v.index] = false;
    v.consumed++;
    stats_.buffers_released++;
    v.offset = 0;
    v.loops = 0;
    v.begun = false;
    v.index = (v.index + 1) % wire::kWaveBuffers;
    if (eos) v.played = 0;
}

// Once per frame before mixing: flushes, a stop, buffers sent while not playing.
void Renderer::prepare_voice(Voice& v) {
    if (v.flush) {  // FlushWaveBuffers: from the client's current buffer, the queued ones count as played
        unsigned i = v.flush_from % wire::kWaveBuffers;
        for (uint32_t n = v.flush; n; n--, i = (i + 1) % wire::kWaveBuffers) {
            v.pending[i] = false;
            if (v.valid[i]) {
                v.valid[i] = false;
                v.consumed++;
                v.index = (v.index + 1) % wire::kWaveBuffers;
                v.offset = 0;
                v.loops = 0;
                v.begun = false;
            }
        }
        v.flush = 0;
    }
    if (v.state == Voice::State::Stopping) {  // every queued buffer counts as played
        for (unsigned i = 0; i < wire::kWaveBuffers; i++) {
            if (v.valid[i] || v.pending[i]) {  // sent while stopped: given back unplayed
                v.consumed++;
                stats_.buffers_released++;
                v.index = (v.index + 1) % wire::kWaveBuffers;
            }
            v.valid[i] = v.pending[i] = false;
        }
        v.offset = 0;
        v.played = 0;
        v.fraction = 0;
        v.loops = 0;
        v.begun = false;
        v.adpcm = {};
        std::memset(v.history, 0, sizeof v.history);
        std::memset(v.biquad, 0, sizeof v.biquad);
        v.fresh = true;
        v.state = Voice::State::Stopped;
        return;
    }
    if (v.state == Voice::State::Started) {
        for (unsigned i = 0; i < wire::kWaveBuffers; i++) {
            if (!v.pending[i]) continue;
            v.pending[i] = false;
            v.valid[i] = true;
            if (i == v.index) {
                v.offset = 0;
                v.loops = 0;
                v.begun = false;
            }
        }
        skip_empty(v);
    }
}

// Decodes up to `count` source samples per channel from the voice's queued buffers, moving it on (buffers finished,
// looped and given back, the played count). Returns how many were decoded; the rest of the frame is silence.
uint64_t Renderer::decode(Voice& v, uint64_t count, float* const* dst) {
    const unsigned channels = v.in.channel_count;
    const wire::SampleFormat fmt = v.in.sample_format;
    uint64_t produced = 0;
    bool ended = false;  // an end of stream stopped it (not a queue run dry)
    const bool was_playing = v.played > 0;
    while (produced < count) {
        skip_empty(v);
        if (!v.valid[v.index]) break;
        const wire::WaveBufferIn& b = v.buffers[v.index];
        const uint64_t length = static_cast<uint64_t>(b.end - b.start);
        if (v.offset >= length) {  // a buffer replaced under the voice: finish it
            finish_buffer(v);
            continue;
        }
        const uint8_t* data = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(b.address));
        if (fmt == wire::SampleFormat::Adpcm && !v.begun && b.context_address && b.context_size >= 6) {
            int16_t ctx[3];
            std::memcpy(ctx, reinterpret_cast<const void*>(static_cast<uintptr_t>(b.context_address)), sizeof ctx);
            v.adpcm.h1 = ctx[1];
            v.adpcm.h2 = ctx[2];
        }
        v.begun = true;
        const uint64_t n = std::min(count - produced, length - v.offset);
        const uint64_t first = static_cast<uint64_t>(b.start) + v.offset;
        if (fmt == wire::SampleFormat::Adpcm) {
            for (uint64_t k = 0; k < n; k++)
                dst[0][produced + k] = dsp::adpcm_sample(data, b.size, first + k, v.coef, v.adpcm);
        } else {
            const uint32_t bytes = dsp::sample_bytes(fmt);
            const uint64_t stride = uint64_t{bytes} * channels;
            for (uint64_t k = 0; k < n; k++) {
                const uint64_t at = (first + k) * stride;
                for (unsigned c = 0; c < channels; c++) {
                    const uint64_t pos = at + uint64_t{c} * bytes;
                    dst[c][produced + k] = bytes && pos + bytes <= b.size ? dsp::pcm_sample(data + pos, fmt) : 0.0f;
                }
            }
        }
        v.offset += n;
        v.played += n;
        produced += n;
        if (v.offset < length) break;
        if (b.loop && (b.loop_count < 0 || v.loops < b.loop_count)) {
            v.loops++;
            v.offset = b.loop_start > b.start && b.loop_start < b.end ? static_cast<uint64_t>(b.loop_start - b.start) : 0;
            v.begun = v.offset != 0;  // a loop from the start takes the buffer's ADPCM context again
            continue;
        }
        finish_buffer(v);
        // An end of stream only starts the played count again: a buffer queued behind it plays on in the same frame
        // (the game's streams mark every block so). With nothing behind it the rest of the frame is silence.
        if (!v.valid[v.index]) {
            ended = b.end_of_stream;
            break;
        }
    }
    // The client's queue ran dry mid-stream: a gap in the sound (the game was late with its next buffer).
    if (produced < count && !ended && was_playing) stats_.starved++;
    return produced;
}

void Renderer::render_voice(Voice& v) {
    const unsigned channels = v.in.channel_count;
    const uint32_t frame = sample_count();
    if (v.in.sample_format == wire::SampleFormat::Adpcm && channels != 1) return;
    if (v.in.sample_format != wire::SampleFormat::Adpcm && !dsp::sample_bytes(v.in.sample_format)) return;
    const double pitch = std::isfinite(v.in.pitch) && v.in.pitch > 0 ? v.in.pitch : 1.0;
    const double ratio = double(v.in.sample_rate) * pitch / double(params_.sample_rate);
    const uint64_t step = std::clamp<uint64_t>(static_cast<uint64_t>(std::llround(ratio * 4294967296.0)), 1, kMaxStep);
    const uint64_t need = dsp::resample_need(v.fraction, step, frame);

    float* src[wire::kMaxChannels]{};
    for (unsigned c = 0; c < channels; c++) {
        src[c] = source_[c].data();
        std::memcpy(src[c], v.history[c], sizeof v.history[c]);
        src[c] += dsp::kResampleHistory;
    }
    const uint64_t got = decode(v, need, src);
    for (unsigned c = 0; c < channels; c++) {
        std::fill(src[c] + got, src[c] + need, 0.0f);
        const std::span<const float> all(source_[c].data(), need + dsp::kResampleHistory);
        dsp::resample(all, v.fraction, step, voice_out_[c]);
        std::memcpy(v.history[c], all.data() + need, sizeof v.history[c]);
    }
    v.fraction = (v.fraction + step * frame) & 0xFFFFFFFFu;
    for (unsigned f = 0; f < 2; f++) {
        if (!v.in.biquads[f].enable) continue;
        for (unsigned c = 0; c < channels; c++) dsp::biquad(v.in.biquads[f], v.biquad[f][c], voice_out_[c]);
    }
    stats_.voices_played++;

    const float volume = v.in.volume, from_volume = v.fresh ? 0.0f : v.previous_volume;
    if (mix_used(v.in.mix_id)) {
        const Mix& m = mixes_[v.in.mix_id];
        for (unsigned c = 0; c < channels; c++) {
            const int32_t id = v.in.channel_ids[c];
            if (id < 0 || static_cast<size_t>(id) >= channels_.size()) continue;
            const auto& ch = channels_[id];
            auto& prev = previous_channel_mix_[id];
            for (int b = 0; b < m.in.buffer_count; b++) {
                const float to = ch.mix[b] * volume, from = (v.fresh ? 0.0f : prev[b]) * from_volume;
                dsp::mix_ramp({buffer(m.offset + b), frame}, voice_out_[c], from, to);
                prev[b] = ch.mix[b];
            }
        }
    }
    v.previous_volume = volume;
    v.fresh = false;
}

// ---- effects -----------------------------------------------------------------------------------------------------

void Renderer::apply_aux(Mix& m, const wire::EffectIn& e) {
    const wire::AuxParam& a = e.aux;
    const uint32_t frame = sample_count();
    const unsigned channels = std::min<uint32_t>(a.channel_count, wire::kMaxMixBuffers);
    auto in_range = [&](int8_t i) { return i >= 0 && i < m.in.buffer_count; };
    for (unsigned c = 0; c < channels; c++)
        if (!in_range(a.inputs[c]) || !in_range(a.outputs[c])) return;
    if (!e.enabled) {  // passes through
        for (unsigned c = 0; c < channels; c++)
            if (a.inputs[c] != a.outputs[c])
                std::memcpy(buffer(m.offset + a.outputs[c]), buffer(m.offset + a.inputs[c]), frame * sizeof(float));
        return;
    }
    if (!a.send_address || !a.return_address || !a.capacity || !channels) return;
    auto* send = reinterpret_cast<wire::AuxRing*>(static_cast<uintptr_t>(a.send_address));
    auto* ret = reinterpret_cast<wire::AuxRing*>(static_cast<uintptr_t>(a.return_address));
    auto* send_data = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(send) + wire::kAuxRingHeaderSize);
    auto* ret_data = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(ret) + wire::kAuxRingHeaderSize);
    const uint64_t cap = a.capacity, total = uint64_t{channels} * frame;
    if (total > cap) return;
    // Out to the game: the frame's input buffers, one channel after another.
    std::atomic_ref<uint64_t> send_write(send->dsp.write_count);
    uint64_t wpos = send_write.load(std::memory_order_relaxed);
    for (unsigned c = 0; c < channels; c++) {
        const float* in = buffer(m.offset + a.inputs[c]);
        for (uint32_t k = 0; k < frame; k++, wpos++) {
            const float s = std::isfinite(in[k]) ? std::clamp(in[k], -2147483648.0f, 2147483520.0f) : 0.0f;
            send_data[wpos % cap] = static_cast<int32_t>(std::lrint(s));
        }
    }
    send_write.store(wpos, std::memory_order_release);
    // Back from the game: a whole frame or silence.
    std::atomic_ref<uint64_t> ret_written(ret->cpu.write_count);
    std::atomic_ref<uint64_t> ret_read(ret->dsp.read_count);
    uint64_t rpos = ret_read.load(std::memory_order_relaxed);
    const bool ready = ret_written.load(std::memory_order_acquire) - rpos >= total;
    if (!ready) stats_.aux_underruns++;
    for (unsigned c = 0; c < channels; c++) {
        float* out = buffer(m.offset + a.outputs[c]);
        for (uint32_t k = 0; k < frame; k++) out[k] = ready ? static_cast<float>(ret_data[(rpos + k) % cap]) : 0.0f;
        if (ready) rpos += frame;
    }
    if (ready) ret_read.store(rpos, std::memory_order_release);
}

void Renderer::apply_effects(int mix) {
    std::vector<int>& order = effect_order_;  // kept: no allocation on the pump's thread
    order.clear();
    for (size_t i = 0; i < effects_.size(); i++)
        if (effects_[i].type != wire::EffectType::Invalid && effects_[i].mix_id == mix) order.push_back(int(i));
    insertion_sort(order, [&](int a, int b) { return effects_[a].order < effects_[b].order; });
    for (int i : order)
        if (effects_[i].type == wire::EffectType::Aux) apply_aux(mixes_[mix], effects_[i]);
}

// ---- sinks and the frame -----------------------------------------------------------------------------------------

void Renderer::write_circular(Sink& s) {
    const wire::CircularSinkIn& p = s.in.circular;
    const uint32_t frame = sample_count();
    if (!p.address || p.size < 2 || p.format != wire::SampleFormat::PcmInt16 || !p.input_count ||
        p.input_count > wire::kMaxChannels)
        return;
    auto* data = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p.address));
    const uint32_t size = p.size & ~1u;
    uint32_t at = s.write_offset % size;
    for (uint32_t c = 0; c < p.input_count; c++) {
        const int b = p.inputs[c];
        if (b < 0 || b >= params_.mix_buffer_count) return;
        const float* in = buffer(b);
        for (uint32_t k = 0; k < frame; k++) {
            const int16_t v = dsp::clamp16(std::isfinite(in[k]) ? std::lrint(in[k]) : 0);
            std::memcpy(data + at, &v, 2);
            at = (at + 2) % size;
        }
    }
    s.write_offset = at;
}

void Renderer::render(std::span<int16_t> out, int channels) {
    std::lock_guard lk(mutex_);
    render_locked(out, channels);
}

void Renderer::render_locked(std::span<int16_t> out, int channels) {
    const uint32_t frame = sample_count();
    const size_t want = size_t{frame} * size_t(std::max(channels, 0));
    std::fill(out.begin(), out.begin() + std::min(want, out.size()), int16_t{0});
    if (!started_ || out.size() < want || (channels != 1 && channels != 2 && channels != 6)) return;
    std::fill(mix_buffers_.begin(), mix_buffers_.end(), 0.0f);

    for (uint32_t i = 0; i < voices_.size(); i++) {
        Voice& v = voices_[i];
        if (!v.in.in_use) continue;
        prepare_voice(v);
        if (v.state != Voice::State::Started || !v.in.sample_rate) continue;
        render_voice(v);
    }

    // Sub-mixes, deepest first, so each is complete before it is folded into its destination.
    auto depth = [&](int id) {
        int d = 0;
        for (int guard = 0; id != wire::kFinalMixId && mix_used(id) && guard < 300; guard++, d++)
            id = mixes_[id].in.dest_mix_id;
        return d;
    };
    mix_order_.clear();
    for (int i = 1; i < static_cast<int>(mixes_.size()); i++)
        if (mixes_[i].in.in_use) mix_order_.push_back(i);
    insertion_sort(mix_order_, [&](int a, int b) { return depth(a) > depth(b); });
    for (int id : mix_order_) {
        Mix& m = mixes_[id];
        apply_effects(id);
        const int32_t dest = m.in.dest_mix_id;
        if (dest != id && mix_used(dest)) {
            const Mix& d = mixes_[dest];
            const float from_volume = m.fresh ? m.in.volume : m.previous_volume;
            for (int c = 0; c < m.in.buffer_count; c++)
                for (int b = 0; b < d.in.buffer_count; b++) {
                    const float from = (m.fresh ? m.in.mix[c][b] : m.previous_mix[c][b]) * from_volume;
                    dsp::mix_ramp({buffer(d.offset + b), frame}, {buffer(m.offset + c), frame}, from,
                                  m.in.mix[c][b] * m.in.volume);
                }
        }
        m.previous_volume = m.in.volume;
        std::memcpy(m.previous_mix, m.in.mix, sizeof m.previous_mix);
        m.fresh = false;
    }

    // The final mix: its effects, then its volume.
    if (mix_used(wire::kFinalMixId)) {
        Mix& f = mixes_[wire::kFinalMixId];
        apply_effects(wire::kFinalMixId);
        const float from = f.fresh ? f.in.volume : f.previous_volume;
        for (int b = 0; b < f.in.buffer_count; b++) {
            float* x = buffer(f.offset + b);
            const float delta = (f.in.volume - from) / float(frame);
            for (uint32_t k = 0; k < frame; k++) x[k] *= from + delta * float(k);
        }
        f.previous_volume = f.in.volume;
        f.fresh = false;
    }

    // Sinks: circular ones are written for the game; the first device sink is the host's output.
    Sink* device = nullptr;
    for (Sink& s : sinks_) {
        if (!s.in.in_use) continue;
        if (s.in.type == wire::SinkType::CircularBuffer) write_circular(s);
        else if (s.in.type == wire::SinkType::Device && !device) device = &s;
    }
    if (device && device->in.device.input_count >= 1) {
        const wire::DeviceSinkIn& d = device->in.device;
        const uint32_t inputs = std::min<uint32_t>(d.input_count, wire::kMaxChannels);
        const float* ch[wire::kMaxChannels] = {};
        for (uint32_t c = 0; c < inputs; c++)
            if (d.inputs[c] >= 0 && d.inputs[c] < params_.mix_buffer_count) ch[c] = buffer(d.inputs[c]);
        auto at = [&](uint32_t c, uint32_t k) { return c < inputs && ch[c] ? ch[c][k] : 0.0f; };
        // 5.1 (FL FR FC LFE RL RR) to stereo: the sink's coefficients (front, centre, LFE, rear) when enabled.
        const float c0 = d.downmix_enabled ? d.downmix[0] : 1.0f, c1 = d.downmix_enabled ? d.downmix[1] : 0.707f,
                    c2 = d.downmix_enabled ? d.downmix[2] : 0.251f, c3 = d.downmix_enabled ? d.downmix[3] : 0.707f;
        const float gain = device_volume_;
        const float from_gain = device->previous_volume;
        float peak = stats_.peak;
        for (uint32_t k = 0; k < frame; k++) {
            float s[wire::kMaxChannels] = {};
            if (channels == 6) {
                if (inputs >= 6) {
                    for (int c = 0; c < 6; c++) s[c] = at(uint32_t(c), k);
                } else {
                    s[0] = at(0, k);
                    s[1] = inputs >= 2 ? at(1, k) : s[0];
                }
            } else if (inputs >= 6) {
                s[0] = at(0, k) * c0 + at(2, k) * c1 + at(3, k) * c2 + at(4, k) * c3;
                s[1] = at(1, k) * c0 + at(2, k) * c1 + at(3, k) * c2 + at(5, k) * c3;
            } else {
                s[0] = at(0, k);
                s[1] = inputs >= 2 ? at(1, k) : s[0];
            }
            if (channels == 1) s[0] = (s[0] + s[1]) * 0.5f;
            const float g = from_gain + (gain - from_gain) * float(k) / float(frame);
            for (int c = 0; c < channels; c++) {
                const float v = std::isfinite(s[c]) ? s[c] * g : 0.0f;
                peak = std::max(peak, std::fabs(v));
                out[size_t(k) * size_t(channels) + size_t(c)] = dsp::clamp16(std::lrint(v));
            }
        }
        stats_.peak = peak;
        device->previous_volume = gain;
    }
    elapsed_++;
    stats_.frames++;
}

}  // namespace nx::audio
