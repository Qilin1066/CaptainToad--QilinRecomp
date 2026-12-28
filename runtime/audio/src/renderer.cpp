// The audio renderer's server side. The voice lifetime (play state, when wave buffers are taken and given back,
// flushes, end of stream) follows Ryujinx.Audio's VoiceInfo and DataSourceHelper (MIT, see THIRD-PARTY-NOTICES.md);
// the update parsing, mixing, resampling and aux rings are this project's.
#include "nx/audio/renderer.h"
#include "nx/audio/thread_priority.h"
#include "qilin/rt/bytes.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

namespace nx::audio {

namespace {

constexpr uint32_t kMaxSampleCount = 4800;
constexpr uint64_t kMaxStep = uint64_t{8} << 32;  // source samples per output sample (pitch and rate together)
constexpr unsigned kVoiceSlotsPerWord = 64;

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
    active_voice_slots_.resize((voices_.size() + kVoiceSlotsPerWord - 1) / kVoiceSlotsPerWord);
    channels_.resize(channel_resource_count(p));
    update_channels_.resize(channels_.size());
    update_voices_.resize(voices_.size());
    previous_channel_mix_.resize(channels_.size());
    mixes_.resize(size_t(std::max(p.submix_count, 0)) + 1);
    update_mixes_.resize(mixes_.size());
    mix_order_.reserve(mixes_.size());
    mix_depth_.resize(mixes_.size());
    effects_.resize(size_t(std::max(p.effect_count, 0)));
    aux_returns_.resize(effects_.size());
    effect_order_.reserve(effects_.size());
    effect_offsets_.resize(mixes_.size() + 1);
    sinks_.resize(size_t(std::max(p.sink_count, 0)));
    pools_.resize(memory_pool_count(p));
    mix_buffers_.resize(size_t(std::max(p.mix_buffer_count, 0)) * sample_count());
    ends_.resize(size_t(std::max(p.mix_buffer_count, 0)));
    const size_t frame = sample_count();
    for (int c = 0; c < wire::kMaxChannels; c++) {
        source_[c].resize(frame * (kMaxStep >> 32) + dsp::kResampleHistory + 2);
        voice_out_[c].resize(frame);
    }
    unfiltered_.resize(frame);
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
    let_end(v);
    const wire::VoiceIn in = v.in;
    v = Voice{};
    v.in = in;
}

void Renderer::update_voice(const wire::VoiceIn& in) {
    Voice& v = voices_[in.id];
    if (!in.in_use && !v.in.in_use && !in.is_new) {  // a slot nobody uses, as most are: nothing of it to reset again
        v.in = in;
        return;
    }
    if (bool(in.in_use) != bool(v.in.in_use)) {
        const uint64_t slot = uint64_t{1} << (in.id % kVoiceSlotsPerWord);
        auto& slots = active_voice_slots_[in.id / kVoiceSlotsPerWord];
        if (in.in_use) slots |= slot;
        else slots &= ~slot;
    }
    if (in.is_new || !in.in_use) reset_voice(v);
    else if (v.sounding && std::memcmp(v.in.channel_ids, in.channel_ids, sizeof in.channel_ids) != 0) let_end(v);
    const uint64_t old_extra = v.in.extra_address;
    v.in = in;
    if (!in.in_use) return;
    if (in.is_new) v.index = in.wave_buffer_index;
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
    v.flush = std::min(v.flush + in.flush_wave_buffer_count, uint32_t{wire::kWaveBuffers});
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
    const size_t answer_size = update_out_size(p);
    if (out.size() < answer_size || qilin::rt::overlap(in.first(need), out.first(answer_size))) return kResultInvalidArgument;
    if (performance.size() >= sizeof(wire::PerformanceFrameHeader) &&
        qilin::rt::overlap(out.first(answer_size), performance.first(sizeof(wire::PerformanceFrameHeader))))
        return kResultInvalidArgument;

    // Keep the playing state intact until every part of the request has passed validation.
    const uint8_t* behavior = in.data() + sizeof h;
    const uint8_t* pools = behavior + h.behavior;
    const uint8_t* resources = pools + h.memory_pools;
    const uint8_t* voices = resources + h.voice_resources;
    const uint8_t* effects = voices + h.voices;
    const uint8_t* mixes = effects + h.effects;
    const uint8_t* sinks = mixes + h.mixes;
    const auto resources_count = h.voice_resources / sizeof(wire::ChannelResourceIn);

    const AudioPriorityScope boost;
    std::lock_guard lk(mutex_);
    auto incoming_channels = std::span(update_channels_).first(resources_count);
    if (!incoming_channels.empty()) std::memcpy(incoming_channels.data(), resources, h.voice_resources);
    if (h.voices) std::memcpy(update_voices_.data(), voices, h.voices);
    std::memcpy(update_mixes_.data(), mixes, h.mixes);
    for (const auto& ch : incoming_channels)
        if (ch.id >= channels_.size()) return kResultInvalidArgument;
    for (const auto& v : update_voices_)
        if (v.in_use && (v.id >= vc || v.channel_count < 1 || v.channel_count > wire::kMaxChannels ||
                         v.wave_buffer_index >= wire::kWaveBuffers))
            return kResultInvalidArgument;
    int total_buffers = 0;
    for (const auto& mix : update_mixes_) {
        if (!mix.in_use) continue;
        if (mix.buffer_count < 0 || mix.buffer_count > wire::kMaxMixBuffers) return kResultInvalidArgument;
        total_buffers += mix.buffer_count;
    }
    if (total_buffers > p.mix_buffer_count) return kResultInvalidArgument;

    behavior_flags_ = read<wire::BehaviorIn>(behavior).flags;
    for (const auto& ch : incoming_channels) channels_[ch.id] = ch;
    for (const auto& v : update_voices_)
        if (v.id < vc) update_voice(v);
    bool effect_routing_changed = false;
    for (size_t i = 0; i < ec; ++i) {
        const auto x = read<wire::EffectIn>(effects + i * sizeof(wire::EffectIn));
        auto& previous = effects_[i];
        if (x.type != previous.type || x.mix_id != previous.mix_id || x.order != previous.order)
            effect_routing_changed = true;
        if (x.is_new || x.type != previous.type || !x.enabled) aux_returns_[i] = {};
        previous = x;
    }
    if (effect_routing_changed) rebuild_effect_order();
    bool mix_routing_changed = false, mixes_moved = false;
    int offset = 0;
    for (size_t i = 0; i < mc; ++i) {
        auto& mix = mixes_[i];
        const auto& x = update_mixes_[i];
        if (x.in_use != mix.in.in_use || x.dest_mix_id != mix.in.dest_mix_id) mix_routing_changed = true;
        if (x.in_use && !mix.in.in_use) mix.fresh = true;
        mix.in = x;
        if (mix.offset != offset) mixes_moved = true;
        mix.offset = offset;
        if (x.in_use) offset += x.buffer_count;
    }
    if (mix_routing_changed) rebuild_mix_order();
    if (mixes_moved) std::ranges::fill(ends_, 0.0f);  // (the levels are kept by buffer: other mixes' now)
    for (size_t i = 0; i < sc; ++i) {
        const auto s = read<wire::SinkIn>(sinks + i * sizeof(wire::SinkIn));
        Sink& k = sinks_[i];
        if (!s.in_use || s.type != k.in.type ||
            (s.type == wire::SinkType::CircularBuffer &&
             (s.node_id != k.in.node_id || s.circular.address != k.in.circular.address ||
              s.circular.size != k.in.circular.size)))
            k.write_offset = 0;
        k.in = s;
    }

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
    o.total = static_cast<uint32_t>(answer_size);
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
bool buffer_empty(const wire::WaveBufferIn& b) { return !b.address || !b.size || b.start < 0 || b.end <= b.start; }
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
    if (v.state != Voice::State::Started) let_end(v);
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
        v.gap = false;
        std::ranges::fill(v.bridge, 0.0f);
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
// looped and given back, the played count); the rest of the frame is silence.
void Renderer::decode(Voice& v, uint64_t count, float* const* dst) {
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
            dsp::adpcm_decode(data, b.size, first, v.coef, v.adpcm, std::span(dst[0] + produced, size_t(n)));
        } else {
            for (unsigned c = 0; c < channels; c++)
                dsp::pcm_decode(data, b.size, first, fmt, channels, c, std::span(dst[c] + produced, size_t(n)));
        }
        v.offset += n;
        v.played += n;
        produced += n;
        if (v.offset < length) break;
        if (b.loop && (b.loop_count < 0 || v.loops < b.loop_count)) {
            if (b.loop_count >= 0) ++v.loops;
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
    const bool starved = produced < count && !ended && was_playing;
    if (starved) stats_.starved++;
    bridge_gap(v, produced, count, starved, dst);
}

// The rest of the frame filled with silence. Where the queue ran dry in the middle of a wave the sound goes to silence,
// and from it into the late buffer's first sample, over a millisecond or so: each was a step to or from nothing, a click.
void Renderer::bridge_gap(Voice& v, uint64_t produced, uint64_t count, bool starved, float* const* dst) {
    if (!count) return;
    const bool closes = v.gap && produced, opens = starved && (!v.gap || produced);
    for (unsigned c = 0; c < v.in.channel_count; c++) {
        float* const out = dst[c];
        const float last = produced ? out[produced - 1] : v.gap ? 0.0f : v.source_last[c];
        std::fill(out + produced, out + count, 0.0f);
        float left = v.bridge[c];
        if (closes) left -= out[0];
        const auto carry = [&](uint64_t from, uint64_t to) {
            for (uint64_t k = from; k < to && left != 0.0f; k++) {
                out[k] += left;
                left *= 0.93f;  // to a half every ten samples of the source
                if (std::fabs(left) < 0.01f) left = 0.0f;
            }
        };
        carry(0, produced);
        if (opens) left += last;
        carry(produced, count);
        v.bridge[c] = std::isfinite(left) ? left : 0.0f;
        v.source_last[c] = produced ? last : 0.0f;
    }
    v.gap = produced < count && starved;
}

void Renderer::let_end(Voice& v) {
    if (!std::exchange(v.sounding, false)) return;
    if (!mix_used(v.last_mix)) return;
    const Mix& m = mixes_[v.last_mix];
    float most = 0;
    for (unsigned c = 0; c < std::min<unsigned>(v.in.channel_count, wire::kMaxChannels); c++) {
        const int32_t id = v.in.channel_ids[c];
        if (id < 0 || static_cast<size_t>(id) >= channels_.size() || !std::isfinite(v.last[c])) continue;
        const auto& mix = previous_channel_mix_[id];
        for (int b = 0; b < m.in.buffer_count; b++) {
            const float left = v.last[c] * mix[b] * v.previous_volume;
            if (!std::isfinite(left)) continue;
            ends_[size_t(m.offset + b)] += left;
            most = std::max(most, std::fabs(left));
        }
    }
    if (most >= 1.0f) stats_.cut++, stats_.cut_most = std::max(stats_.cut_most, most);
}

void Renderer::fade_ends(const Mix& m) {
    // To a half every 18 samples at 48 kHz (every 12 at 32 kHz): below one step of 16 bits within two frames.
    const float keep = params_.sample_rate == 48000 ? 0.9622f : 0.9438f;
    for (int b = 0; b < m.in.buffer_count; b++) {
        float& left = ends_[size_t(m.offset + b)];
        if (left == 0.0f) continue;
        float* const out = buffer(m.offset + b);
        for (uint32_t k = 0; k < sample_count(); k++) out[k] += left *= keep;
        if (std::fabs(left) < 0.01f) left = 0.0f;
    }
}

void Renderer::render_voice(Voice& v) {
    const unsigned channels = v.in.channel_count;
    const uint32_t frame = sample_count();
    if (v.in.sample_format == wire::SampleFormat::Adpcm && channels != 1) return;
    if (v.in.sample_format != wire::SampleFormat::Adpcm && !dsp::sample_bytes(v.in.sample_format)) return;
    const double pitch = std::isfinite(v.in.pitch) && v.in.pitch > 0 ? v.in.pitch : 1.0;
    const double ratio = double(v.in.sample_rate) * pitch / double(params_.sample_rate);
    const double scaled = std::clamp(ratio * 4294967296.0, 1.0, static_cast<double>(kMaxStep));
    const auto step = static_cast<uint64_t>(std::llround(scaled));
    const uint64_t need = dsp::resample_need(v.fraction, step, frame);

    float* src[wire::kMaxChannels]{};
    for (unsigned c = 0; c < channels; c++) {
        src[c] = source_[c].data();
        std::memcpy(src[c], v.history[c], sizeof v.history[c]);
        src[c] += dsp::kResampleHistory;
    }
    decode(v, need, src);
    for (unsigned c = 0; c < channels; c++) {
        const std::span<const float> all(source_[c].data(), need + dsp::kResampleHistory);
        dsp::resample(all, v.fraction, step, voice_out_[c]);
        std::memcpy(v.history[c], all.data() + need, sizeof v.history[c]);
    }
    v.fraction = (v.fraction + step * frame) & 0xFFFFFFFFu;
    for (unsigned f = 0; f < 2; f++) {
        const bool on = v.in.biquads[f].enable != 0, was_on = std::exchange(v.biquad_on[f], on);
        if (on) v.filter[f] = v.in.biquads[f];
        if (!on && (!was_on || !v.sounding)) continue;
        // Switched on (again, often with new coefficients): from rest, as the console's renderer initialises it,
        // not from the state the filter was left in when it was switched off (a click or a burst).
        if (!was_on) std::ranges::fill(v.biquad[f], dsp::BiquadState{});
        // Switched on or off while it is heard: over the frame from the one sound to the other. At once, a filter from
        // rest starts near nothing in the middle of the wave, and one taken away leaves its delay behind: clicks.
        const bool turning = on != was_on && v.sounding;
        for (unsigned c = 0; c < channels; c++) {
            const std::span<float> out(voice_out_[c]);
            if (turning) std::ranges::copy(out, unfiltered_.begin());
            dsp::biquad(v.filter[f], v.biquad[f][c], out);
            if (!turning) continue;
            const float by = 1.0f / float(frame);
            for (uint32_t k = 0; k < frame; k++) {
                const float t = float(int32_t(k + 1)) * by, filtered = on ? t : 1.0f - t;
                out[k] = unfiltered_[k] + (out[k] - unfiltered_[k]) * filtered;
            }
        }
    }
    stats_.voices_played++;

    // Sent to another mix since the last frame: the old mix's per-buffer volumes say nothing of the new one's
    // buffers, so its ramps start from silence (not from the old mix's levels, a click on the first frame).
    const bool moved = v.last_mix != int32_t(v.in.mix_id);
    if (moved) let_end(v);  // (the old mix hears it no more)
    v.last_mix = int32_t(v.in.mix_id);
    // Not heard in the last frame (new, resumed after a pause, on other channels): from silence too. A resumed voice
    // came back at its full level in the middle of its wave, a click.
    const bool joins = !v.sounding;
    const float volume = v.in.volume, from_volume = v.previous_volume;
    if (mix_used(v.in.mix_id)) {
        const Mix& m = mixes_[v.in.mix_id];
        for (unsigned c = 0; c < channels; c++) {
            const int32_t id = v.in.channel_ids[c];
            if (id < 0 || static_cast<size_t>(id) >= channels_.size()) continue;
            const auto& ch = channels_[id];
            auto& prev = previous_channel_mix_[id];
            for (int b = 0; b < m.in.buffer_count; b++) {
                const float to = ch.mix[b] * volume, from = joins ? 0.0f : prev[b] * from_volume;
                dsp::mix_ramp({buffer(m.offset + b), frame}, voice_out_[c], from, to);
                prev[b] = ch.mix[b];
            }
        }
    }
    v.previous_volume = volume;
    for (unsigned c = 0; c < channels; c++) v.last[c] = voice_out_[c][frame - 1];
    v.sounding = true;
}

// ---- effects -----------------------------------------------------------------------------------------------------

void Renderer::apply_aux(Mix& m, const wire::EffectIn& e, AuxReturn& back) {
    const wire::AuxParam& a = e.aux;
    const uint32_t frame = sample_count();
    const unsigned channels = std::min<uint32_t>(a.channel_count, wire::kMaxMixBuffers);
    auto in_range = [&](int8_t i) { return i >= 0 && i < m.in.buffer_count; };
    for (unsigned c = 0; c < channels; c++)
        if (!in_range(a.inputs[c]) || !in_range(a.outputs[c])) return;
    if (!e.enabled) {  // passes through
        uint32_t written = 0;
        bool overlapping = false;
        for (unsigned c = 0; c < channels; c++) {
            if (written & (1u << a.inputs[c])) {
                overlapping = true;
                break;
            }
            if (a.inputs[c] != a.outputs[c]) written |= 1u << a.outputs[c];
        }
        if (overlapping) {
            // A destination can also be a later input. Read a complete sample before replacing any channels.
            const float* sources[wire::kMaxMixBuffers];
            float* destinations[wire::kMaxMixBuffers];
            for (unsigned c = 0; c < channels; ++c) {
                sources[c] = buffer(m.offset + a.inputs[c]);
                destinations[c] = buffer(m.offset + a.outputs[c]);
            }
            float samples[wire::kMaxMixBuffers];
            for (uint32_t k = 0; k < frame; ++k) {
                for (unsigned c = 0; c < channels; ++c) samples[c] = sources[c][k];
                for (unsigned c = 0; c < channels; ++c) destinations[c][k] = samples[c];
            }
            return;
        }
        for (unsigned c = 0; c < channels; c++)
            if (a.inputs[c] != a.outputs[c])
                std::memcpy(buffer(m.offset + a.outputs[c]), buffer(m.offset + a.inputs[c]), frame * sizeof(float));
        return;
    }
    if (!a.send_address || !a.return_address || !a.capacity || !channels ||
        a.send_address % alignof(wire::AuxRing) || a.return_address % alignof(wire::AuxRing)) return;
    auto* send = reinterpret_cast<wire::AuxRing*>(static_cast<uintptr_t>(a.send_address));
    auto* ret = reinterpret_cast<wire::AuxRing*>(static_cast<uintptr_t>(a.return_address));
    auto* send_data = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(send) + wire::kAuxRingHeaderSize);
    auto* ret_data = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(ret) + wire::kAuxRingHeaderSize);
    const uint64_t cap = a.capacity, total = uint64_t{channels} * frame;
    if (total > cap) return;
    // Out to the game: the frame's input buffers, one channel after another.
    std::atomic_ref<uint64_t> send_write(send->dsp.write_count);
    const uint64_t wpos = send_write.load(std::memory_order_relaxed);
    uint64_t slot = wpos % cap;  // (counted on, not divided for every sample)
    for (unsigned c = 0; c < channels; c++) {
        const float* in = buffer(m.offset + a.inputs[c]);
        for (uint32_t k = 0; k < frame; k++) {
            const float s = std::isfinite(in[k]) ? std::clamp(in[k], -2147483648.0f, 2147483520.0f) : 0.0f;
            // Whole numbers from 2^23 up; below that, rounded as lrint does without calling it.
            const int32_t rounded = std::fabs(s) < 4194304.0f ? std::bit_cast<int32_t>(s + 12582912.0f) - 0x4B400000
                                                              : static_cast<int32_t>(std::lrint(s));
            std::atomic_ref<int32_t>(send_data[slot]).store(rounded, std::memory_order_relaxed);
            if (++slot == cap) slot = 0;
        }
    }
    send_write.store(wpos + total, std::memory_order_release);
    // Back from the game: a whole frame or silence. A frame that is late (the game's sound thread was held up) fades
    // out from where the last one stopped, and the next fades in: both ends of the gap clicked.
    std::atomic_ref<uint64_t> ret_written(ret->cpu.write_count);
    std::atomic_ref<uint64_t> ret_read(ret->dsp.read_count);
    const uint64_t rpos = ret_read.load(std::memory_order_relaxed);
    const auto available = ret_written.load(std::memory_order_acquire) - rpos;
    const bool ready = available >= total && available <= cap;
    if (!ready) stats_.aux_underruns++;
    const uint32_t fade = std::min<uint32_t>(frame, 96);
    slot = rpos % cap;
    for (unsigned c = 0; c < channels; c++) {
        float* out = buffer(m.offset + a.outputs[c]);
        if (!ready) {
            std::fill_n(out, frame, 0.0f);
            const float from = std::exchange(back.last[c], 0.0f);
            if (from != 0.0f)
                for (uint32_t k = 0; k < fade; k++) out[k] = from * (1.0f - float(k + 1) / float(fade));
            continue;
        }
        for (uint32_t k = 0; k < frame;) {  // up to the ring's end, then on from its start
            const auto n = static_cast<uint32_t>(std::min<uint64_t>(frame - k, cap - slot));
            const int32_t* const from = ret_data + slot;
            for (uint32_t j = 0; j < n; j++) out[k + j] = static_cast<float>(from[j]);
            k += n;
            slot = slot + n == cap ? 0 : slot + n;
        }
        back.last[c] = out[frame - 1];
        if (back.missed)
            for (uint32_t k = 0; k < fade; k++) out[k] *= float(k + 1) / float(fade);
    }
    back.missed = !ready && (back.playing || back.missed);
    back.playing = ready;
    if (ready) ret_read.store(rpos + total, std::memory_order_release);
}

void Renderer::rebuild_mix_order() {
    // Sub-mixes, deepest first, so each is complete before it is folded into its destination.
    mix_order_.clear();
    for (int i = 1; i < static_cast<int>(mixes_.size()); ++i) {
        if (!mix_used(i)) continue;
        mix_order_.push_back(i);
        int id = i, depth = 0;
        for (; id != wire::kFinalMixId && mix_used(id) && depth < 300; ++depth) id = mixes_[id].in.dest_mix_id;
        mix_depth_[i] = depth;
    }
    std::sort(mix_order_.begin(), mix_order_.end(), [&](int a, int b) {
        return mix_depth_[a] == mix_depth_[b] ? a < b : mix_depth_[a] > mix_depth_[b];
    });
}

void Renderer::rebuild_effect_order() {
    effect_order_.clear();
    for (size_t i = 0; i < effects_.size(); ++i) {
        const auto& effect = effects_[i];
        if (effect.type == wire::EffectType::Aux && effect.mix_id >= 0 && static_cast<size_t>(effect.mix_id) < mixes_.size())
            effect_order_.push_back(static_cast<int>(i));
    }
    std::sort(effect_order_.begin(), effect_order_.end(), [&](int a, int b) {
        const auto& first = effects_[a];
        const auto& second = effects_[b];
        if (first.mix_id != second.mix_id) return first.mix_id < second.mix_id;
        return first.order == second.order ? a < b : first.order < second.order;
    });
    size_t offset = 0;
    for (size_t mix = 0; mix < mixes_.size(); ++mix) {
        effect_offsets_[mix] = offset;
        while (offset < effect_order_.size() && effects_[effect_order_[offset]].mix_id == static_cast<int>(mix)) ++offset;
    }
    effect_offsets_.back() = offset;
}

void Renderer::apply_effects(int mix) {
    for (size_t i = effect_offsets_[mix]; i < effect_offsets_[mix + 1]; ++i)
        apply_aux(mixes_[mix], effects_[effect_order_[i]], aux_returns_[effect_order_[i]]);
}

// ---- sinks and the frame -----------------------------------------------------------------------------------------

void Renderer::write_circular(Sink& s) {
    const wire::CircularSinkIn& p = s.in.circular;
    const uint32_t frame = sample_count();
    if (!p.address || p.size < 2 || p.format != wire::SampleFormat::PcmInt16 || !p.input_count ||
        p.input_count > wire::kMaxChannels)
        return;
    for (uint32_t c = 0; c < p.input_count; ++c)
        if (p.inputs[c] < 0 || p.inputs[c] >= params_.mix_buffer_count) return;
    auto* data = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p.address));
    const uint32_t size = p.size & ~1u;
    uint32_t at = s.write_offset % size;
    for (uint32_t c = 0; c < p.input_count; c++) {
        const float* in = buffer(p.inputs[c]);
        for (uint32_t left = frame; left;) {
            const uint32_t chunk = std::min(left, (size - at) / 2);
            uint8_t* const to = data + at;
            for (uint32_t k = 0; k < chunk; ++k) {
                const int16_t v = dsp::mixed_pcm16(in[k]);
                std::memcpy(to + 2 * k, &v, 2);
            }
            in += chunk;
            left -= chunk;
            at += 2 * chunk;
            if (at == size) at = 0;
        }
    }
    s.write_offset = at;
}

void Renderer::render(std::span<int16_t> out, int channels) {
    std::lock_guard lk(mutex_);
    render_locked(out, channels);
}

void Renderer::render_locked(std::span<int16_t> out, int channels) {
    const dsp::FlushDenormals flush;
    const uint32_t frame = sample_count();
    const size_t want = size_t{frame} * size_t(std::max(channels, 0));
    std::fill(out.begin(), out.begin() + std::min(want, out.size()), int16_t{0});
    if (!started_ || out.size() < want || (channels != 1 && channels != 2 && channels != 6)) return;
    std::fill(mix_buffers_.begin(), mix_buffers_.end(), 0.0f);

    for (size_t word = 0; word < active_voice_slots_.size(); ++word) {
        for (uint64_t slots = active_voice_slots_[word]; slots; slots &= slots - 1) {
            Voice& v = voices_[word * kVoiceSlotsPerWord + size_t(std::countr_zero(slots))];
            prepare_voice(v);
            if (v.state != Voice::State::Started || !v.in.sample_rate) continue;
            render_voice(v);
        }
    }

    for (int id : mix_order_) {
        Mix& m = mixes_[id];
        fade_ends(m);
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
        fade_ends(f);
        apply_effects(wire::kFinalMixId);
        const float from = f.fresh ? f.in.volume : f.previous_volume;
        for (int b = 0; b < f.in.buffer_count; b++) dsp::volume_ramp({buffer(f.offset + b), frame}, from, f.in.volume);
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
        const float* ch[wire::kMaxChannels] = {};  // null: silent
        for (uint32_t c = 0; c < inputs; c++)
            if (d.inputs[c] >= 0 && d.inputs[c] < params_.mix_buffer_count) ch[c] = buffer(d.inputs[c]);
        // 5.1 (FL FR FC LFE RL RR) to stereo: the sink's coefficients (front, centre, LFE, rear) when enabled.
        const float c0 = d.downmix_enabled ? d.downmix[0] : 1.0f, c1 = d.downmix_enabled ? d.downmix[1] : 0.707f,
                    c2 = d.downmix_enabled ? d.downmix[2] : 0.251f, c3 = d.downmix_enabled ? d.downmix[3] : 0.707f;
        const float gain = device_volume_;
        const float from_gain = device->previous_volume;
        // At unity gain, directly routed channels already have all the samples needed for the device.
        const bool direct = from_gain == 1.0f && gain == 1.0f && (channels == 6 || (channels == 2 && inputs < 6));
        const auto write_pcm = [&](int c, std::span<const float> samples) {
            stats_.peak = dsp::peak_of(samples, stats_.peak);
            for (uint32_t k = 0; k < frame; k++) out[size_t{k} * size_t(channels) + size_t(c)] = dsp::mixed_pcm16(samples[k]);
        };
        // One output channel after another, each step over the whole frame (voice_out_[0] is free by now).
        const std::span<float> line(voice_out_[0].data(), frame);
        const auto add = [&](uint32_t c, float volume) {
            if (c < inputs && ch[c]) dsp::mix_ramp(line, {ch[c], frame}, volume, volume);
        };
        for (int c = 0; c < channels; c++) {
            const auto side = uint32_t(c);
            if (direct) {
                if (inputs == 6 || c < 2) {
                    if (const float* samples = ch[inputs == 1 ? 0 : side]) write_pcm(c, {samples, frame});
                }
                continue;
            }
            std::fill(line.begin(), line.end(), 0.0f);
            if (channels == 6) {
                if (inputs >= 6) add(side, 1.0f);
                else if (c < 2) add(inputs >= 2 ? side : 0, 1.0f);
            } else {
                const float half = channels == 1 ? 0.5f : 1.0f;  // one speaker: both sides, half of each
                for (uint32_t s = side; s < (channels == 1 ? 2u : side + 1); s++) {
                    if (inputs >= 6) {
                        add(s, c0 * half);
                        add(2, c1 * half);
                        add(3, c2 * half);
                        add(4 + s, c3 * half);
                    } else {
                        add(inputs >= 2 ? s : 0, half);
                    }
                }
            }
            dsp::volume_ramp(line, from_gain, gain);
            write_pcm(c, line);
        }
        device->previous_volume = gain;
    }
    elapsed_++;
    stats_.frames++;
}

}  // namespace nx::audio
