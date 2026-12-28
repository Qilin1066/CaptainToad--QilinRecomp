// nn::audio's client side on host records: the game's calls change the records, RequestUpdateAudioRenderer turns
// them into the RequestUpdate block, hands it to the renderer and takes the answer back (played samples, wave buffers
// given back, memory pool states, effect states, circular sink positions).
#include "nx/audio/client.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "nx/audio/renderer.h"

namespace nx::audio::api {

namespace {

constexpr uint32_t kNodeVoice = 1u << 28, kNodeMix = 2u << 28, kNodeSink = 4u << 28;

struct Config;

struct VoiceRec {
    Config* config = nullptr;
    uint32_t id = 0;
    bool in_use = false, is_new = false;
    uint32_t sample_rate = 0, channels = 0;
    wire::SampleFormat format = wire::SampleFormat::Invalid;
    int32_t priority = 0;
    float volume = 1, pitch = 1;
    PlayState play = PlayState_Stop;
    wire::BiquadIn biquads[2]{};
    uint64_t parameter = 0, parameter_size = 0;
    int32_t mix_id = wire::kUnusedMixId;
    float mix[wire::kMaxChannels][wire::kMaxMixBuffers]{};
    wire::WaveBufferIn buffers[wire::kWaveBuffers]{};
    const WaveBuffer* buffer_ptr[wire::kWaveBuffers]{};
    int head = 0, count = 0;
    uint32_t released = 0;  // buffers handed back to the game
    uint32_t consumed = 0;  // buffers the renderer has finished (its running count)
    uint64_t played = 0;
    uint32_t drops = 0;
};

struct MixRec {
    Config* config = nullptr;
    int32_t id = 0;
    bool in_use = false;
    int32_t buffer_count = 0;
    uint32_t sample_rate = 0;
    float volume = 1;
    int32_t dest = wire::kUnusedMixId;
    float mix[wire::kMaxMixBuffers][wire::kMaxMixBuffers]{};
};

struct EffectRec {
    Config* config = nullptr;
    uint32_t id = 0;
    bool in_use = false, is_new = false, enabled = false;
    int32_t mix_id = 0, order = 0;
    wire::AuxParam aux{};
    wire::EffectStatus status = wire::EffectStatus::New;
    wire::AuxRing *send = nullptr, *ret = nullptr;
    uint32_t sample_count = 0;  // the renderer's samples a frame (GetAuxSampleCount)
};

// An aux ring's header emptied word by word with atomic stores: the renderer's pump may be reading the counts
// (apply_aux, through atomic_ref) while the game re-enables the effect, and a plain memset could tear them.
void clear_ring_header(wire::AuxRing* ring) {
    auto* words = reinterpret_cast<uint64_t*>(ring);
    for (size_t i = 0; i < wire::kAuxRingHeaderSize / sizeof(uint64_t); ++i)
        std::atomic_ref<uint64_t>(words[i]).store(0, std::memory_order_release);
}

struct SinkRec {
    Config* config = nullptr;
    uint32_t id = 0;
    bool in_use = false;
    wire::SinkIn in{};
    uint32_t read_offset = 0, written_offset = 0;  // circular: the game's read position, the renderer's write one
};

struct PoolRec {
    Config* config = nullptr;
    bool in_use = false;
    uint64_t address = 0, size = 0;
    wire::PoolState state = wire::PoolState::Invalid;
};

struct Config {
    wire::Parameter params{};
    std::vector<VoiceRec> voices;
    std::vector<MixRec> mixes;  // [0] the final mix
    std::vector<EffectRec> effects;
    std::vector<SinkRec> sinks;
    std::vector<PoolRec> pools;
    int32_t next_order = 0;
    uint32_t next_circular_sink = 0;
    uint8_t* performance = nullptr;
    size_t performance_size = 0;
    std::vector<uint8_t> in, out, perf;
};

std::mutex g_lock;  // the registries below
std::map<const void*, std::unique_ptr<Config>> g_configs;  // by the game's AudioRendererConfig
std::map<Renderer*, std::unique_ptr<Renderer>> g_renderers;
struct Listener {
    RendererListener* callback;
    size_t calls = 0;
};
std::mutex g_listener_lock;
std::condition_variable g_listener_idle;
std::shared_ptr<Listener> g_listener;
std::atomic<int> g_output_channels{2};
std::atomic<float> g_device_volume{1.0f};

template <class T>
T* rec(const Handle* h) {  // (every object type derives from Handle)
    return h ? static_cast<T*>(h->record) : nullptr;
}
Config* config_of(const AudioRendererConfig* c) { return c ? static_cast<Config*>(c->record) : nullptr; }

size_t sample_storage(const AudioRendererParameter* p, int frames, int channels, size_t bytes_per_sample) {
    if (!p || p->sample_count <= 0 || frames <= 0 || channels <= 0 || !bytes_per_sample) return 0;
    constexpr size_t limit = std::numeric_limits<size_t>::max();
    const auto samples = size_t(p->sample_count);
    if (samples > limit / size_t(frames)) return 0;
    const auto frames_samples = samples * size_t(frames);
    if (frames_samples > limit / size_t(channels)) return 0;
    const auto interleaved = frames_samples * size_t(channels);
    return interleaved <= limit / bytes_per_sample ? interleaved * bytes_per_sample : 0;
}

wire::Parameter to_wire(const AudioRendererParameter& p) {
    wire::Parameter w{};
    w.sample_rate = p.sample_rate;
    w.sample_count = p.sample_count;
    w.mix_buffer_count = p.mix_buffer_count;
    w.submix_count = p.sub_mix_count;
    w.voice_count = p.voice_count;
    w.sink_count = p.sink_count;
    w.effect_count = p.effect_count;
    w.performance_frame_count = p.performance_frame_count;
    w.voice_drop_enabled = p.is_voice_drop_enabled;
    w.rendering_device = static_cast<uint8_t>(p.rendering_device);
    w.execution_mode = static_cast<uint8_t>(p.execution_mode);
    w.splitter_count = p.splitter_count;
    w.splitter_destination_count = p.splitter_send_channel_count;
    w.revision = wire::is_revision_magic(p.magic) ? p.magic : wire::revision_magic(wire::kRevision);
    return w;
}

uint64_t addr(const void* p) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)); }

// A NUL-terminated copy into a zeroed field of `size` bytes.
void copy_name(char* dst, size_t size, const char* src) {
    std::memset(dst, 0, size);
    if (src) std::memcpy(dst, src, std::min(std::strlen(src), size - 1));
}

int mix_buffers_used(const Config& c, const MixRec* except = nullptr) {
    int n = 0;
    for (const MixRec& m : c.mixes)
        if (m.in_use && &m != except) n += m.buffer_count;
    return n;
}

void build_update(Config& c) {
    const wire::Parameter& p = c.params;
    c.in.resize(update_in_size(p));  // (every byte of it is written below)
    wire::UpdateHeader h{};
    h.revision = wire::revision_magic(wire::kRevision);
    h.behavior = sizeof(wire::BehaviorIn);
    h.memory_pools = static_cast<uint32_t>(c.pools.size() * sizeof(wire::MemoryPoolIn));
    h.voice_resources = static_cast<uint32_t>(channel_resource_count(p) * sizeof(wire::ChannelResourceIn));
    h.voices = static_cast<uint32_t>(c.voices.size() * sizeof(wire::VoiceIn));
    h.effects = static_cast<uint32_t>(c.effects.size() * sizeof(wire::EffectIn));
    h.mixes = static_cast<uint32_t>(c.mixes.size() * sizeof(wire::MixIn));
    h.sinks = static_cast<uint32_t>(c.sinks.size() * sizeof(wire::SinkIn));
    h.performance = sizeof(wire::PerformanceIn);
    h.total = static_cast<uint32_t>(c.in.size());
    uint8_t* w = c.in.data();
    std::memcpy(w, &h, sizeof h);
    w += sizeof h;
    const wire::BehaviorIn behavior{h.revision, 0, 0};
    std::memcpy(w, &behavior, sizeof behavior);
    w += sizeof behavior;
    for (const PoolRec& pool : c.pools) {
        const wire::MemoryPoolIn pi{pool.address, pool.size, pool.in_use ? pool.state : wire::PoolState::Invalid, {}};
        std::memcpy(w, &pi, sizeof pi);
        w += sizeof pi;
    }
    for (const VoiceRec& v : c.voices)
        for (uint32_t ch = 0; ch < wire::kMaxChannels; ch++) {
            wire::ChannelResourceIn r{};
            r.id = v.id * wire::kMaxChannels + ch;
            r.in_use = v.in_use && ch < v.channels;
            if (r.in_use) std::memcpy(r.mix, v.mix[ch], sizeof r.mix);
            std::memcpy(w, &r, sizeof r);
            w += sizeof r;
        }
    for (const VoiceRec& v : c.voices) {
        wire::VoiceIn vi{};
        vi.id = v.id;
        vi.node_id = kNodeVoice | v.id;
        vi.is_new = v.is_new;
        vi.in_use = v.in_use;
        vi.play_state = v.play == PlayState_Start   ? wire::PlayState::Started
                        : v.play == PlayState_Pause ? wire::PlayState::Paused
                                                    : wire::PlayState::Stopped;
        vi.sample_format = v.format;
        vi.sample_rate = v.sample_rate;
        vi.priority = v.priority;
        vi.channel_count = v.channels;
        vi.pitch = v.pitch;
        vi.volume = v.volume;
        std::memcpy(vi.biquads, v.biquads, sizeof vi.biquads);
        vi.wave_buffer_count = static_cast<uint32_t>(v.count);
        vi.wave_buffer_index = static_cast<uint16_t>(v.head);
        vi.extra_address = v.parameter;
        vi.extra_size = v.parameter_size;
        vi.mix_id = v.mix_id;
        vi.splitter_id = wire::kUnusedSplitterId;
        std::memcpy(vi.wave_buffers, v.buffers, sizeof vi.wave_buffers);
        for (uint32_t ch = 0; ch < wire::kMaxChannels; ch++)
            vi.channel_ids[ch] = ch < v.channels ? static_cast<int32_t>(v.id * wire::kMaxChannels + ch) : -1;
        std::memcpy(w, &vi, sizeof vi);
        w += sizeof vi;
    }
    for (const EffectRec& e : c.effects) {
        wire::EffectIn ei{};
        if (e.in_use) {
            ei.type = wire::EffectType::Aux;
            ei.is_new = e.is_new;
            ei.enabled = e.enabled;
            ei.mix_id = e.mix_id;
            ei.order = e.order;
            ei.aux = e.aux;
        }
        std::memcpy(w, &ei, sizeof ei);
        w += sizeof ei;
    }
    for (const MixRec& m : c.mixes) {
        wire::MixIn mi{};
        mi.volume = m.volume;
        mi.sample_rate = m.sample_rate;
        mi.buffer_count = m.buffer_count;
        mi.in_use = m.in_use;
        mi.dirty = 1;
        mi.mix_id = m.id;
        mi.node_id = kNodeMix | static_cast<uint32_t>(m.id);
        std::memcpy(mi.mix, m.mix, sizeof mi.mix);
        mi.dest_mix_id = m.id == wire::kFinalMixId ? wire::kUnusedMixId : m.dest;
        mi.dest_splitter_id = wire::kUnusedSplitterId;
        std::memcpy(w, &mi, sizeof mi);
        w += sizeof mi;
    }
    for (const SinkRec& s : c.sinks) {
        wire::SinkIn si = s.in;
        si.in_use = s.in_use;
        if (!s.in_use) si = wire::SinkIn{};
        std::memcpy(w, &si, sizeof si);
        w += sizeof si;
    }
    const wire::PerformanceIn perf{};
    std::memcpy(w, &perf, sizeof perf);
}

void read_answer(Config& c) {
    const uint8_t* r = c.out.data() + sizeof(wire::UpdateHeader);
    for (PoolRec& pool : c.pools) {
        wire::MemoryPoolOut po;
        std::memcpy(&po, r, sizeof po);
        r += sizeof po;
        if (!pool.in_use) continue;
        if (pool.state == wire::PoolState::RequestAttach && po.state == wire::PoolState::Attached)
            pool.state = wire::PoolState::Attached;
        else if (pool.state == wire::PoolState::RequestDetach && po.state == wire::PoolState::Detached)
            pool.state = wire::PoolState::Detached;
    }
    for (VoiceRec& v : c.voices) {
        wire::VoiceOut vo;
        std::memcpy(&vo, r, sizeof vo);
        r += sizeof vo;
        if (!v.in_use) continue;
        v.played = vo.played_samples;
        v.consumed = vo.wave_buffers_consumed;
        v.drops = vo.voice_drops;
        v.is_new = false;
        for (auto& b : v.buffers) b.sent = 1;  // everything queued has now reached the renderer
    }
    for (EffectRec& e : c.effects) {
        wire::EffectOut eo;
        std::memcpy(&eo, r, sizeof eo);
        r += sizeof eo;
        if (!e.in_use) continue;
        e.status = eo.status;
        e.is_new = false;
    }
    for (SinkRec& s : c.sinks) {
        wire::SinkOut so;
        std::memcpy(&so, r, sizeof so);
        r += sizeof so;
        if (s.in_use) s.written_offset = so.last_written_offset;
    }
}

struct Notification {
    std::shared_ptr<Listener> listener;
    Notification() {
        const std::lock_guard lock(g_listener_lock);
        listener = g_listener;
        if (listener) ++listener->calls;
    }
    ~Notification() {
        if (!listener) return;
        const std::lock_guard lock(g_listener_lock);
        if (--listener->calls == 0) g_listener_idle.notify_all();
    }
};

template<class Callback>
void notify_listener(Callback callback) {
    const Notification delivery;
    if (delivery.listener) callback(*delivery.listener->callback);
}

bool change_listener(std::optional<RendererListener*> expected, RendererListener* replacement) {
    std::unique_lock lock(g_listener_lock);
    const auto* current = g_listener ? g_listener->callback : nullptr;
    if (expected && *expected != current) return false;
    if (replacement == current) return true;
    auto next = replacement ? std::make_shared<Listener>(Listener{replacement}) : nullptr;
    const auto previous = std::exchange(g_listener, std::move(next));
    if (previous) g_listener_idle.wait(lock, [&] { return previous->calls == 0; });
    return true;
}

}  // namespace

void set_renderer_listener(RendererListener* listener) {
    change_listener(std::nullopt, listener);
}
bool replace_renderer_listener(RendererListener* expected, RendererListener* replacement) {
    return change_listener(expected, replacement);
}
void set_output_channels(int channels) { g_output_channels.store(channels == 6 ? 6 : 2); }
int output_channels() { return g_output_channels.load(); }
float device_volume() { return g_device_volume.load(); }

Renderer* renderer_of(AudioRendererHandle handle) { return static_cast<Renderer*>(handle.record); }

// ---- renderer ----------------------------------------------------------------------------------------------------

void InitializeAudioRendererParameter(AudioRendererParameter* p) {
    if (!p) return;
    *p = AudioRendererParameter{};
    p->sample_rate = 48000;
    p->sample_count = 240;
    p->mix_buffer_count = 1;
    p->voice_count = 1;
    p->sink_count = 1;
    p->magic = wire::revision_magic(wire::kRevision);
}

bool IsValidAudioRendererParameter(const AudioRendererParameter& p) {
    return valid_params(to_wire(p)) && p.sample_count == p.sample_rate / 200 && p.splitter_count == 0 &&
           (p.execution_mode == 0 || p.execution_mode == 1);
}

size_t GetAudioRendererWorkBufferSize(const AudioRendererParameter& p) { return work_buffer_size(to_wire(p)); }
size_t GetAudioRendererConfigWorkBufferSize(const AudioRendererParameter&) { return 0x1000; }

size_t GetRequiredBufferSizeForPerformanceFrames(const AudioRendererParameter& p) {
    if (p.voice_count < 0 || p.effect_count < 0 || p.sub_mix_count < 0 || p.sink_count < 0 ||
        p.performance_frame_count < 0) return 0;
    const uint64_t records = uint64_t(p.voice_count) + uint64_t(p.effect_count) + uint64_t(p.sub_mix_count) +
                             uint64_t(p.sink_count) + 1;
    const uint64_t per_frame = sizeof(wire::PerformanceFrameHeader) + records *
        (wire::kPerformanceEntrySize + wire::kPerformanceDetailSize);
    const uint64_t frames = uint64_t(p.performance_frame_count) + 1;
    return per_frame <= std::numeric_limits<size_t>::max() / frames ? size_t(per_frame * frames) : 0;
}

Result OpenAudioRenderer(AudioRendererHandle* handle, const AudioRendererParameter& p, void*, size_t) {
    const wire::Parameter w = to_wire(p);
    if (!handle || !valid_params(w)) return kResultInvalidArgument;
    auto r = std::make_unique<Renderer>(w);
    Renderer* raw = r.get();
    {
        std::lock_guard lk(g_lock);
        g_renderers.emplace(raw, std::move(r));
    }
    handle->record = raw;
    notify_listener([&](RendererListener& listener) { listener.opened(*raw, p.execution_mode == 1); });
    return kResultSuccess;
}

void CloseAudioRenderer(AudioRendererHandle handle) {
    Renderer* r = renderer_of(handle);
    if (!r) return;
    std::unique_ptr<Renderer> closing;
    {
        std::lock_guard lk(g_lock);
        const auto found = g_renderers.find(r);
        if (found == g_renderers.end()) return;
        closing = std::move(found->second);
        g_renderers.erase(found);
    }
    notify_listener([&](RendererListener& listener) { listener.closing(*closing); });
}

Result StartAudioRenderer(AudioRendererHandle handle) {
    if (Renderer* r = renderer_of(handle)) r->start();
    return kResultSuccess;
}

void StopAudioRenderer(AudioRendererHandle handle) {
    if (Renderer* r = renderer_of(handle)) r->stop();
}

Result ExecuteAudioRendererRendering(AudioRendererHandle handle) {
    Renderer* r = renderer_of(handle);
    if (!r) return kResultInvalidArgument;
    const int channels = output_channels();
    std::vector<int16_t> pcm(size_t(r->sample_count()) * size_t(channels));
    r->set_device_volume(device_volume());
    r->render(pcm, channels);
    notify_listener([&](RendererListener& listener) { listener.rendered(*r, pcm.data(), r->sample_count(), channels); });
    return kResultSuccess;
}

Result SetAudioRendererRenderingTimeLimit(AudioRendererHandle handle, int percent) {
    if (Renderer* r = renderer_of(handle)) r->set_rendering_time_limit(percent);
    return kResultSuccess;
}

int GetAudioRendererRenderingTimeLimit(AudioRendererHandle handle) {
    Renderer* r = renderer_of(handle);
    return r ? r->rendering_time_limit() : 100;
}

Result InitializeAudioRendererConfig(AudioRendererConfig* config, const AudioRendererParameter& p, void*, size_t) {
    if (!config) return kResultInvalidArgument;
    auto c = std::make_unique<Config>();
    c->params = to_wire(p);
    if (!valid_params(c->params)) return kResultInvalidArgument;
    c->voices.resize(size_t(p.voice_count));
    for (uint32_t i = 0; i < c->voices.size(); i++) c->voices[i].config = c.get(), c->voices[i].id = i;
    c->mixes.resize(size_t(p.sub_mix_count) + 1);
    for (size_t i = 0; i < c->mixes.size(); i++) c->mixes[i].config = c.get(), c->mixes[i].id = int32_t(i);
    c->effects.resize(size_t(p.effect_count));
    for (uint32_t i = 0; i < c->effects.size(); i++) c->effects[i].config = c.get(), c->effects[i].id = i;
    c->sinks.resize(size_t(p.sink_count));
    for (uint32_t i = 0; i < c->sinks.size(); i++) c->sinks[i].config = c.get(), c->sinks[i].id = i;
    c->pools.resize(memory_pool_count(c->params));
    for (PoolRec& pool : c->pools) pool.config = c.get();
    c->out.resize(update_out_size(c->params));
    c->perf.resize(sizeof(wire::PerformanceFrameHeader));
    config->record = c.get();
    std::lock_guard lk(g_lock);
    g_configs[config] = std::move(c);  // a config initialised again replaces its records
    return kResultSuccess;
}

Result RequestUpdateAudioRenderer(AudioRendererHandle handle, const AudioRendererConfig* config) {
    Renderer* r = renderer_of(handle);
    Config* c = config_of(config);
    if (!r || !c) return kResultInvalidArgument;
    build_update(*c);
    const Result rc = r->request_update(c->in, c->out, c->perf);
    if (rc != kResultSuccess) return rc;
    read_answer(*c);
    if (c->performance && c->performance_size >= c->perf.size()) std::memcpy(c->performance, c->perf.data(), c->perf.size());
    return kResultSuccess;
}

Result SetPerformanceFrameBuffer(AudioRendererConfig* config, void* buffer, size_t size) {
    Config* c = config_of(config);
    if (!c) return kResultInvalidArgument;
    c->performance = static_cast<uint8_t*>(buffer);
    c->performance_size = buffer ? size : 0;
    if (c->performance && c->performance_size >= sizeof(wire::PerformanceFrameHeader))
        std::memset(c->performance, 0, sizeof(wire::PerformanceFrameHeader));
    return kResultSuccess;
}

// ---- memory pools ------------------------------------------------------------------------------------------------

bool AcquireMemoryPool(AudioRendererConfig* config, MemoryPoolType* pool, void* address, size_t size) {
    Config* c = config_of(config);
    if (!c || !address || !size) return false;
    for (PoolRec& p : c->pools) {
        if (p.in_use) continue;
        p = PoolRec{c, true, addr(address), size, wire::PoolState::New};
        pool->record = &p;
        return true;
    }
    return false;
}

void ReleaseMemoryPool(AudioRendererConfig*, MemoryPoolType* pool) {
    if (PoolRec* p = rec<PoolRec>(pool)) p->in_use = false, p->state = wire::PoolState::Invalid;
    pool->record = nullptr;
}

bool RequestAttachMemoryPool(MemoryPoolType* pool) {
    PoolRec* p = rec<PoolRec>(pool);
    if (!p || (p->state != wire::PoolState::New && p->state != wire::PoolState::Detached)) return false;
    p->state = wire::PoolState::RequestAttach;
    return true;
}

bool RequestDetachMemoryPool(MemoryPoolType* pool) {
    PoolRec* p = rec<PoolRec>(pool);
    if (!p || (p->state != wire::PoolState::Attached && p->state != wire::PoolState::RequestAttach)) return false;
    p->state = wire::PoolState::RequestDetach;
    return true;
}

bool IsMemoryPoolAttached(const MemoryPoolType* pool) {
    const PoolRec* p = rec<PoolRec>(pool);
    return p && (p->state == wire::PoolState::Attached || p->state == wire::PoolState::RequestDetach);
}

// The SDK's table: New, RequestDetach, Detached, RequestAttach, Attached, Released.
MemoryPoolState GetMemoryPoolState(const MemoryPoolType* pool) {
    const PoolRec* p = rec<PoolRec>(pool);
    if (!p) return MemoryPoolState_Detached;
    switch (p->state) {
    case wire::PoolState::RequestDetach: return MemoryPoolState_RequestDetach;
    case wire::PoolState::RequestAttach: return MemoryPoolState_RequestAttach;
    case wire::PoolState::Attached: return MemoryPoolState_Attached;
    default: return MemoryPoolState_Detached;
    }
}

// ---- mixes -------------------------------------------------------------------------------------------------------

bool AcquireFinalMix(AudioRendererConfig* config, FinalMixType* mix, int buffer_count) {
    Config* c = config_of(config);
    if (!c || buffer_count < 1 || buffer_count > wire::kMaxMixBuffers) return false;
    MixRec& m = c->mixes[wire::kFinalMixId];
    if (m.in_use || mix_buffers_used(*c) + buffer_count > c->params.mix_buffer_count) return false;
    m = MixRec{c, wire::kFinalMixId, true, buffer_count, uint32_t(c->params.sample_rate), 1.0f, wire::kUnusedMixId, {}};
    mix->record = &m;
    return true;
}

void ReleaseFinalMix(AudioRendererConfig*, FinalMixType* mix) {
    if (MixRec* m = rec<MixRec>(mix)) m->in_use = false;
    mix->record = nullptr;
}

bool AcquireSubMix(AudioRendererConfig* config, SubMixType* mix, int sample_rate, int buffer_count) {
    Config* c = config_of(config);
    if (!c || buffer_count < 1 || buffer_count > wire::kMaxMixBuffers) return false;
    if (mix_buffers_used(*c) + buffer_count > c->params.mix_buffer_count) return false;
    for (size_t i = 1; i < c->mixes.size(); i++) {
        MixRec& m = c->mixes[i];
        if (m.in_use) continue;
        m = MixRec{c, int32_t(i), true, buffer_count, uint32_t(sample_rate), 1.0f, wire::kUnusedMixId, {}};
        mix->record = &m;
        return true;
    }
    return false;
}

void ReleaseSubMix(AudioRendererConfig*, SubMixType* mix) {
    if (MixRec* m = rec<MixRec>(mix)) m->in_use = false;
    mix->record = nullptr;
}

void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, FinalMixType* destination) {
    MixRec *m = rec<MixRec>(mix), *d = rec<MixRec>(destination);
    if (m && d) m->dest = d->id;
}
void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, SubMixType* destination) {
    MixRec *m = rec<MixRec>(mix), *d = rec<MixRec>(destination);
    if (m && d && d != m) m->dest = d->id;
}

namespace {
void set_sub_mix_volume(MixRec* m, float volume, int source, int dest) {
    if (m && source >= 0 && source < wire::kMaxMixBuffers && dest >= 0 && dest < wire::kMaxMixBuffers)
        m->mix[source][dest] = volume;
}
void set_voice_destination(VoiceRec* v, const MixRec* m) {
    if (v && m) v->mix_id = m->id;
}
void set_voice_mix_volume(VoiceRec* v, float volume, int source, int dest) {
    if (v && source >= 0 && source < wire::kMaxChannels && dest >= 0 && dest < wire::kMaxMixBuffers)
        v->mix[source][dest] = volume;
}
}  // namespace

void SetSubMixMixVolume(SubMixType* mix, FinalMixType*, float volume, int source, int dest) {
    set_sub_mix_volume(rec<MixRec>(mix), volume, source, dest);
}
void SetSubMixMixVolume(SubMixType* mix, SubMixType* destination, float volume, int source, int dest) {
    (void)destination;
    set_sub_mix_volume(rec<MixRec>(mix), volume, source, dest);
}

void SetSubMixVolume(SubMixType* mix, float volume) {
    if (MixRec* m = rec<MixRec>(mix)) m->volume = volume;
}

uint32_t GetSubMixNodeId(const SubMixType* mix) {
    const MixRec* m = rec<MixRec>(mix);
    return m ? kNodeMix | static_cast<uint32_t>(m->id) : 0;
}

// ---- voices ------------------------------------------------------------------------------------------------------

bool AcquireVoiceSlot(AudioRendererConfig* config, VoiceType* voice, int sample_rate, int channel_count,
                      int sample_format, int priority, const void* parameter, size_t parameter_size) {
    Config* c = config_of(config);
    if (!c || sample_rate <= 0 || channel_count < 1 || channel_count > wire::kMaxChannels) return false;
    const auto format = static_cast<wire::SampleFormat>(sample_format);
    if (format == wire::SampleFormat::Adpcm && (channel_count != 1 || !parameter || parameter_size < 32)) return false;
    if (format != wire::SampleFormat::Adpcm && !dsp::sample_bytes(format)) return false;
    for (VoiceRec& v : c->voices) {
        if (v.in_use) continue;
        const uint32_t id = v.id;
        v = VoiceRec{};
        v.config = c;
        v.id = id;
        v.in_use = v.is_new = true;
        v.sample_rate = uint32_t(sample_rate);
        v.channels = uint32_t(channel_count);
        v.format = format;
        v.priority = priority;
        v.parameter = addr(parameter);
        v.parameter_size = parameter ? parameter_size : 0;
        for (auto& b : v.buffers) b.sent = 1;  // empty slots: nothing to send
        voice->record = &v;
        return true;
    }
    return false;
}

void ReleaseVoiceSlot(AudioRendererConfig*, VoiceType* voice) {
    if (VoiceRec* v = rec<VoiceRec>(voice)) v->in_use = false;
    voice->record = nullptr;
}

bool IsVoiceValid(const VoiceType* voice) { return voice && voice->record; }

bool AppendWaveBuffer(VoiceType* voice, const WaveBuffer* b) {
    VoiceRec* v = rec<VoiceRec>(voice);
    if (!v || !b || v->count == wire::kWaveBuffers) return false;
    const int slot = (v->head + v->count) % wire::kWaveBuffers;
    wire::WaveBufferIn& w = v->buffers[slot];
    w = wire::WaveBufferIn{};
    w.address = b->buffer;
    w.size = b->size;
    w.start = b->start_sample_offset;
    w.end = b->end_sample_offset;
    w.loop = b->loop;
    w.end_of_stream = b->is_end_of_stream;
    w.sent = 0;
    w.loop_count = b->loop ? -1 : 0;
    w.context_address = b->context;
    w.context_size = b->context_size;
    v->buffer_ptr[slot] = b;
    v->count++;
    return true;
}

const WaveBuffer* GetReleasedWaveBuffer(VoiceType* voice) {
    VoiceRec* v = rec<VoiceRec>(voice);
    if (!v || v->consumed == v->released || v->count == 0) return nullptr;
    const WaveBuffer* b = v->buffer_ptr[v->head];
    v->buffer_ptr[v->head] = nullptr;
    v->head = (v->head + 1) % wire::kWaveBuffers;
    v->count--;
    v->released++;
    return b;
}

void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, FinalMixType* mix) {
    set_voice_destination(rec<VoiceRec>(voice), rec<MixRec>(mix));
}
void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, SubMixType* mix) {
    set_voice_destination(rec<VoiceRec>(voice), rec<MixRec>(mix));
}

void SetVoiceMixVolume(VoiceType* voice, FinalMixType*, float volume, int source, int dest) {
    set_voice_mix_volume(rec<VoiceRec>(voice), volume, source, dest);
}
void SetVoiceMixVolume(VoiceType* voice, SubMixType*, float volume, int source, int dest) {
    set_voice_mix_volume(rec<VoiceRec>(voice), volume, source, dest);
}

void SetVoiceVolume(VoiceType* voice, float volume) {
    if (VoiceRec* v = rec<VoiceRec>(voice)) v->volume = volume;
}
void SetVoicePitch(VoiceType* voice, float pitch) {
    if (VoiceRec* v = rec<VoiceRec>(voice)) v->pitch = pitch;
}
void SetVoicePriority(VoiceType* voice, int priority) {
    if (VoiceRec* v = rec<VoiceRec>(voice)) v->priority = priority;
}
void SetVoicePlayState(VoiceType* voice, PlayState state) {
    if (VoiceRec* v = rec<VoiceRec>(voice)) v->play = state;
}
PlayState GetVoicePlayState(const VoiceType* voice) {
    const VoiceRec* v = rec<VoiceRec>(voice);
    return v ? v->play : PlayState_Stop;
}

void SetVoiceBiquadFilterParameter(VoiceType* voice, int index, const BiquadFilterParameter& p) {
    VoiceRec* v = rec<VoiceRec>(voice);
    if (!v || index < 0 || index > 1) return;
    wire::BiquadIn& b = v->biquads[index];
    b.enable = p.enable;
    std::memcpy(b.numerator, p.numerator, sizeof b.numerator);
    std::memcpy(b.denominator, p.denominator, sizeof b.denominator);
}

int64_t GetVoicePlayedSampleCount(const VoiceType* voice) {
    const VoiceRec* v = rec<VoiceRec>(voice);
    return v ? static_cast<int64_t>(v->played) : 0;
}
bool IsVoiceDroppedFlagOn(const VoiceType* voice) {
    const VoiceRec* v = rec<VoiceRec>(voice);
    return v && v->drops;
}
uint32_t GetVoiceNodeId(const VoiceType* voice) {
    const VoiceRec* v = rec<VoiceRec>(voice);
    return v ? kNodeVoice | v->id : 0;
}

// ---- aux ---------------------------------------------------------------------------------------------------------

size_t GetRequiredBufferSizeForAuxSendReturnBuffer(const AudioRendererParameter* p, int frame_count,
                                                   int channel_count) {
    const size_t bytes = sample_storage(p, frame_count, channel_count, sizeof(int32_t));
    constexpr size_t padding = wire::kAuxRingHeaderSize + 63;
    if (!bytes || bytes > std::numeric_limits<size_t>::max() - padding) return 0;
    return (bytes + padding) & ~size_t{63};
}

namespace {
Result add_aux(AudioRendererConfig* config, AuxType* aux, MixRec* mix, void* send, void* ret, size_t size) {
    Config* c = config_of(config);
    if (!c || !aux || !mix || mix->config != c || !mix->in_use || !send || !ret || size <= wire::kAuxRingHeaderSize)
        return kResultInvalidArgument;
    const auto capacity = (size - wire::kAuxRingHeaderSize) / sizeof(int32_t);
    const auto send_addr = addr(send), ret_addr = addr(ret);
    const auto distance = send_addr <= ret_addr ? ret_addr - send_addr : send_addr - ret_addr;
    if (!capacity || capacity > static_cast<size_t>(INT32_MAX) || distance < size ||
        send_addr % alignof(wire::AuxRing) || ret_addr % alignof(wire::AuxRing)) return kResultInvalidArgument;
    for (EffectRec& e : c->effects) {
        if (e.in_use) continue;
        const uint32_t id = e.id;
        e = EffectRec{};
        e.config = c;
        e.id = id;
        e.in_use = e.is_new = true;
        e.mix_id = mix->id;
        e.order = c->next_order++;
        e.send = static_cast<wire::AuxRing*>(send);
        e.ret = static_cast<wire::AuxRing*>(ret);
        std::memset(send, 0, wire::kAuxRingHeaderSize);
        std::memset(ret, 0, wire::kAuxRingHeaderSize);
        e.aux.sample_rate = uint32_t(c->params.sample_rate);
        e.aux.capacity = static_cast<uint32_t>(capacity);
        e.sample_count = uint32_t(c->params.sample_count);
        e.aux.send_address = send_addr;
        e.aux.return_address = ret_addr;
        aux->record = &e;
        return kResultSuccess;
    }
    return kResultOutOfResource;
}
void remove_aux(AuxType* aux) {
    if (!aux) return;
    if (EffectRec* e = rec<EffectRec>(aux)) e->in_use = false;
    aux->record = nullptr;
}
}  // namespace

Result AddAux(AudioRendererConfig* config, AuxType* aux, FinalMixType* mix, void* send, void* ret, size_t size) {
    return add_aux(config, aux, rec<MixRec>(mix), send, ret, size);
}
Result AddAux(AudioRendererConfig* config, AuxType* aux, SubMixType* mix, void* send, void* ret, size_t size) {
    return add_aux(config, aux, rec<MixRec>(mix), send, ret, size);
}
void RemoveAux(AudioRendererConfig*, AuxType* aux, FinalMixType*) { remove_aux(aux); }
void RemoveAux(AudioRendererConfig*, AuxType* aux, SubMixType*) { remove_aux(aux); }

bool IsAuxRemovable(const AuxType* aux) {
    const EffectRec* e = rec<EffectRec>(aux);
    if (!e) return false;
    return !e->enabled && (e->status == wire::EffectStatus::Disabled || e->status == wire::EffectStatus::New);
}

void SetAuxEnabled(AuxType* aux, bool enabled) {
    EffectRec* e = rec<EffectRec>(aux);
    if (!e) return;
    if (enabled && !e->enabled) {  // a fresh start: the rings begin empty on both sides
        clear_ring_header(e->send);
        clear_ring_header(e->ret);
    }
    e->enabled = enabled;
}

void SetAuxInputOutput(AuxType* aux, const int8_t* input, const int8_t* output, int count) {
    EffectRec* e = rec<EffectRec>(aux);
    if (!e || count < 0 || count > wire::kMaxMixBuffers || (count && (!input || !output))) return;
    if (count) {
        std::memcpy(e->aux.inputs, input, size_t(count));
        std::memcpy(e->aux.outputs, output, size_t(count));
    }
    e->aux.channel_count = uint32_t(count);
}

// The samples of one audio frame on the bus: the renderer's sample count (240 at 48 kHz) times the bus's channels,
// what the game sizes each Read/WriteAux call by (one call a frame). Per channel, a 4-channel bus got a quarter of
// each frame back, and the renderer, waiting for whole frames, played the effect's return (the reverb) silent in
// three frames of four.
int GetAuxSampleCount(const AuxType* aux) {
    const EffectRec* e = rec<EffectRec>(aux);
    return e ? int(e->sample_count * e->aux.channel_count) : 0;
}
int GetAuxSampleRate(const AuxType* aux) {
    const EffectRec* e = rec<EffectRec>(aux);
    return e ? int(e->aux.sample_rate) : 0;
}

int ReadAuxSendBuffer(AuxType* aux, int32_t* buffer, int count) {
    EffectRec* e = rec<EffectRec>(aux);
    if (!e || !buffer || count <= 0 || !e->aux.capacity) return 0;
    const uint64_t cap = e->aux.capacity;
    auto* data = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(e->send) + wire::kAuxRingHeaderSize);
    const uint64_t written = std::atomic_ref<uint64_t>(e->send->dsp.write_count).load(std::memory_order_acquire);
    std::atomic_ref<uint64_t> read(e->send->cpu.read_count);
    uint64_t at = read.load(std::memory_order_relaxed);
    if (written - at > cap) at = written - cap;  // the game fell a whole ring behind: the oldest is gone
    const uint64_t n = std::min<uint64_t>(written - at, uint64_t(count));
    uint64_t slot = at % cap;
    for (uint64_t k = 0; k < n; k++) {
        buffer[k] = std::atomic_ref<int32_t>(data[slot]).load(std::memory_order_relaxed);
        if (++slot == cap) slot = 0;
    }
    read.store(at + n, std::memory_order_release);
    return int(n);
}

int WriteAuxReturnBuffer(AuxType* aux, const int32_t* buffer, int count) {
    EffectRec* e = rec<EffectRec>(aux);
    if (!e || !buffer || count <= 0 || !e->aux.capacity) return 0;
    const uint64_t cap = e->aux.capacity;
    auto* data = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(e->ret) + wire::kAuxRingHeaderSize);
    const uint64_t consumed = std::atomic_ref<uint64_t>(e->ret->dsp.read_count).load(std::memory_order_acquire);
    std::atomic_ref<uint64_t> written(e->ret->cpu.write_count);
    const uint64_t at = written.load(std::memory_order_relaxed);
    const uint64_t used = at - consumed;
    if (used >= cap) return 0;
    const uint64_t n = std::min<uint64_t>(cap - used, uint64_t(count));
    const uint64_t slot = at % cap, first = std::min(n, cap - slot);  // up to the ring's end, the rest at its start
    std::memcpy(data + slot, buffer, size_t(first) * sizeof(int32_t));
    std::memcpy(data, buffer + first, size_t(n - first) * sizeof(int32_t));
    written.store(at + n, std::memory_order_release);
    return int(n);
}

// ---- sinks -------------------------------------------------------------------------------------------------------

namespace {
SinkRec* free_sink(Config* c) {
    for (SinkRec& s : c->sinks)
        if (!s.in_use) return &s;
    return nullptr;
}
}  // namespace

Result AddDeviceSink(AudioRendererConfig* config, DeviceSinkType* sink, FinalMixType* mix, const int8_t* input,
                     int input_count, const char* name) {
    Config* c = config_of(config);
    const auto* source = rec<MixRec>(mix);
    if (!c || !sink || !source || source->config != c || !source->in_use || !input ||
        input_count < 1 || input_count > wire::kMaxChannels) return kResultInvalidArgument;
    SinkRec* s = free_sink(c);
    if (!s) return kResultOutOfResource;
    const uint32_t id = s->id;
    *s = SinkRec{};
    s->config = c;
    s->id = id;
    s->in_use = true;
    s->in.type = wire::SinkType::Device;
    s->in.node_id = kNodeSink | id;
    wire::DeviceSinkIn& d = s->in.device;
    copy_name(d.name, sizeof d.name, name);
    d.input_count = uint32_t(input_count);
    std::memcpy(d.inputs, input, size_t(input_count));
    sink->record = s;
    return kResultSuccess;
}

void SetDownMixParameter(DeviceSinkType* sink, const DownMixParameter* p) {
    if (SinkRec* s = rec<SinkRec>(sink); s && p) std::memcpy(s->in.device.downmix, p->coefficient, sizeof p->coefficient);
}
void SetDownMixParameterEnabled(DeviceSinkType* sink, bool enabled) {
    if (SinkRec* s = rec<SinkRec>(sink)) s->in.device.downmix_enabled = enabled;
}
uint32_t GetSinkNodeId(const DeviceSinkType* sink) {
    const SinkRec* s = rec<SinkRec>(sink);
    return s ? s->in.node_id : 0;
}

size_t GetRequiredBufferSizeForCircularBufferSink(const AudioRendererParameter* p, int frame_count,
                                                  int channel_count, int sample_format) {
    return sample_storage(p, frame_count, channel_count, dsp::sample_bytes(static_cast<wire::SampleFormat>(sample_format)));
}

Result AddCircularBufferSink(AudioRendererConfig* config, CircularBufferSinkType* sink, FinalMixType* mix,
                             const int8_t* input, int input_count, void* buffer, size_t size, int sample_format) {
    Config* c = config_of(config);
    const auto* source = rec<MixRec>(mix);
    if (!c || !sink || !source || source->config != c || !source->in_use || !input || input_count < 1 ||
        input_count > wire::kMaxChannels || !buffer || size < 2 || size > UINT32_MAX ||
        sample_format != int(wire::SampleFormat::PcmInt16))
        return kResultInvalidArgument;
    SinkRec* s = free_sink(c);
    if (!s) return kResultOutOfResource;
    const uint32_t id = s->id;
    *s = SinkRec{};
    s->config = c;
    s->id = id;
    s->in_use = true;
    s->in.type = wire::SinkType::CircularBuffer;
    // Keep the slot in the low bits and change the identity on reattachment,
    // even when the renderer never sees the slot unoccupied.
    s->in.node_id = kNodeSink | ((c->next_circular_sink++ & 0xFFFu) << 16) | id;
    wire::CircularSinkIn& k = s->in.circular;
    k.address = addr(buffer);
    k.size = static_cast<uint32_t>(size);
    k.input_count = uint32_t(input_count);
    k.sample_count = uint32_t(c->params.sample_count);
    k.format = wire::SampleFormat::PcmInt16;
    std::memcpy(k.inputs, input, size_t(input_count));
    sink->record = s;
    return kResultSuccess;
}

void RemoveCircularBufferSink(AudioRendererConfig*, CircularBufferSinkType* sink, FinalMixType*) {
    if (!sink) return;
    if (SinkRec* s = rec<SinkRec>(sink)) s->in_use = false;
    sink->record = nullptr;
}

// What the renderer wrote since the last read, up to `size` bytes; returns the bytes copied.
size_t ReadCircularBufferSink(CircularBufferSinkType* sink, void* buffer, size_t size) {
    SinkRec* s = rec<SinkRec>(sink);
    if (!s || !buffer) return 0;
    const wire::CircularSinkIn& k = s->in.circular;
    const uint32_t ring = k.size & ~1u;
    if (!ring) return 0;
    const auto* data = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(k.address));
    const size_t available = static_cast<size_t>((uint64_t{s->written_offset} + ring - s->read_offset) % ring);
    const size_t n = std::min(available, size);
    auto* out = static_cast<uint8_t*>(buffer);
    for (size_t done = 0; done < n;) {
        const size_t chunk = std::min<size_t>(n - done, ring - s->read_offset);
        std::memcpy(out + done, data + s->read_offset, chunk);
        done += chunk;
        s->read_offset = static_cast<uint32_t>((s->read_offset + chunk) % ring);
    }
    return n;
}

uint32_t GetSinkNodeId(const CircularBufferSinkType* sink) {
    const SinkRec* s = rec<SinkRec>(sink);
    return s ? s->in.node_id : 0;
}

// ---- the output device -------------------------------------------------------------------------------------------

namespace {
constexpr const char* kDeviceNames[] = {"AudioTvOutput", "AudioStereoJackOutput", "AudioBuiltInSpeakerOutput"};
}

int ListAudioDeviceName(AudioDeviceName* names, int count) {
    if (!names) return 0;
    int n = 0;
    for (const char* name : kDeviceNames) {
        if (n >= count) break;
        copy_name(names[n].name, sizeof names[n].name, name);
        n++;
    }
    return n;
}

// The host has one output, the TV's on the console: its volume is the one applied.
void SetAudioDeviceOutputVolume(const AudioDeviceName* name, float volume) {
    if (!name || std::strncmp(name->name, kDeviceNames[0], sizeof name->name) != 0) return;
    const float v = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 1.0f;
    g_device_volume.store(v);
    std::lock_guard lk(g_lock);
    for (auto& [raw, owned] : g_renderers) raw->set_device_volume(v);
}

int GetActiveAudioDeviceChannelCountForOutput() { return output_channels(); }

// ---- PerformanceInfo: a cursor over the frames RequestUpdate wrote ----------------------------------------------

namespace {
bool performance_header(const PerformanceInfo* self, uint64_t header, wire::PerformanceFrameHeader& h) {
    if (!self || !self->buffer || header < self->buffer || self->size > UINT64_MAX - self->buffer ||
        header - self->buffer > self->size || self->size - (header - self->buffer) < sizeof h) return false;
    std::memcpy(&h, reinterpret_cast<const void*>(static_cast<uintptr_t>(header)), sizeof h);
    if (h.magic != wire::kPerformanceMagic || h.entry_count < 0 || h.detail_count < 0 || h.next_offset < 0) return false;
    const uint64_t bytes = sizeof h + uint64_t(h.entry_count) * wire::kPerformanceEntrySize +
                           uint64_t(h.detail_count) * wire::kPerformanceDetailSize;
    return bytes <= self->size - (header - self->buffer) && (!h.next_offset || uint64_t(h.next_offset) >= bytes);
}

void performance_point(PerformanceInfo* self, uint64_t header, const wire::PerformanceFrameHeader& h) {
    self->header = header;
    const uint64_t entries = header + sizeof h;
    self->entries = h.entry_count ? entries : 0;
    self->details = h.detail_count ? entries + uint64_t(h.entry_count) * wire::kPerformanceEntrySize : 0;
}
}  // namespace

void PerformanceInfo_Construct(PerformanceInfo* self) { if (self) *self = PerformanceInfo{}; }
void PerformanceInfo_Destruct(PerformanceInfo*) {}

bool PerformanceInfo_SetBuffer(PerformanceInfo* self, const void* buffer, size_t size) {
    if (!self) return false;
    *self = PerformanceInfo{};
    self->buffer = addr(buffer);
    self->size = size;
    wire::PerformanceFrameHeader h;
    if (!performance_header(self, self->buffer, h)) {
        *self = PerformanceInfo{};
        return false;
    }
    performance_point(self, self->buffer, h);
    return true;
}

bool PerformanceInfo_MoveToNextFrame(PerformanceInfo* self) {
    wire::PerformanceFrameHeader h;
    if (!self || !performance_header(self, self->header, h) || !h.next_offset) return false;
    const auto skip = uint64_t(h.next_offset);
    if (skip > self->size - (self->header - self->buffer)) return false;
    const uint64_t next = self->header + skip;
    if (!performance_header(self, next, h)) return false;
    performance_point(self, next, h);
    return true;
}

const void* PerformanceInfo_GetEntries(const PerformanceInfo* self, int* count) {
    if (count) *count = 0;
    wire::PerformanceFrameHeader h;
    if (!self || !performance_header(self, self->header, h) || !h.entry_count) return nullptr;
    if (count) *count = h.entry_count;
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(self->header + sizeof h));
}

int PerformanceInfo_GetTotalProcessingTime(const PerformanceInfo* self) {
    wire::PerformanceFrameHeader h;
    if (!self || !performance_header(self, self->header, h)) return 0;
    return static_cast<int>(std::min(h.total_processing_time, uint32_t(std::numeric_limits<int>::max())));
}

}  // namespace nx::audio::api
