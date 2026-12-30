// The audio renderer without the game: synthetic voices, updates and frames, checked against values worked out by
// hand. `toad_audio_test <name>` runs one test (ctest runs each).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "nx/audio/client.h"
#include "nx/audio/dsp.h"
#include "nx/audio/pump.h"
#include "nx/audio/renderer.h"
#include "nx/audio/thread_priority.h"
#include "nx/audio/wav.h"

using namespace nx::audio;
using namespace nx::audio::api;

namespace {

int g_failures = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);        \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

bool near(double a, double b, double tolerance) { return std::fabs(a - b) <= tolerance; }

// A renderer with a stereo final mix and a device sink on it, opened and configured through the API as the game does.
struct Fixture {
    AudioRendererParameter param{};
    AudioRendererConfig config{};
    AudioRendererHandle handle{};
    FinalMixType final_mix{};
    DeviceSinkType sink{};
    std::vector<uint8_t> work, config_work;
    std::vector<int16_t> out;
    int channels = 2;

    explicit Fixture(int final_channels = 2, int voices = 8, int sample_rate = 48000) {
        InitializeAudioRendererParameter(&param);
        param.sample_rate = sample_rate;
        param.sample_count = sample_rate / 200;
        param.mix_buffer_count = 24;
        param.sub_mix_count = 4;
        param.voice_count = voices;
        param.sink_count = 2;
        param.effect_count = 2;
        param.performance_frame_count = 1;
        CHECK(IsValidAudioRendererParameter(param), "parameter");
        work.resize(GetAudioRendererWorkBufferSize(param));
        config_work.resize(GetAudioRendererConfigWorkBufferSize(param));
        CHECK(OpenAudioRenderer(&handle, param, work.data(), work.size()) == 0, "open");
        CHECK(InitializeAudioRendererConfig(&config, param, config_work.data(), config_work.size()) == 0, "config");
        CHECK(AcquireFinalMix(&config, &final_mix, final_channels), "final mix");
        const int8_t inputs[6] = {0, 1, 2, 3, 4, 5};
        CHECK(AddDeviceSink(&config, &sink, &final_mix, inputs, final_channels, "MainAudioOut") == 0, "sink");
        CHECK(StartAudioRenderer(handle) == 0, "start");
        update();
    }
    ~Fixture() { CloseAudioRenderer(handle); }
    Renderer& renderer() { return *renderer_of(handle); }
    void update() { CHECK(RequestUpdateAudioRenderer(handle, &config) == 0, "update"); }
    const std::vector<int16_t>& frame(int ch = 2) {
        channels = ch;
        out.assign(size_t(param.sample_count) * size_t(ch), 0);
        renderer().render(out, ch);
        return out;
    }
    int16_t at(int k, int c) const { return out[size_t(k) * size_t(channels) + size_t(c)]; }
};

std::vector<int16_t> constant_pcm(size_t frames, std::initializer_list<int16_t> per_channel) {
    std::vector<int16_t> v;
    for (size_t k = 0; k < frames; k++) v.insert(v.end(), per_channel);
    return v;
}

WaveBuffer wave(const void* data, size_t bytes, int samples, bool eos = false, bool loop = false) {
    WaveBuffer b{};
    b.buffer = reinterpret_cast<uintptr_t>(data);
    b.size = bytes;
    b.start_sample_offset = 0;
    b.end_sample_offset = samples;
    b.is_end_of_stream = eos;
    b.loop = loop;
    return b;
}

// ---- ADPCM against hand-worked vectors ----
void test_adpcm() {
    dsp::AdpcmCoefficients coef{};
    coef.c[0] = 2048, coef.c[1] = 0;      // predictor 0: s = n * 2^scale + h1
    coef.c[2] = 4096, coef.c[3] = -2048;  // predictor 1: s = n * 2^scale + 2 h1 - h2

    // Predictor 0, scale 0: a running sum of the nibbles 1, 2, 3, -1, 7, -8, 0, ...
    const uint8_t a[8] = {0x00, 0x12, 0x3F, 0x78, 0x00, 0x00, 0x00, 0x00};
    int16_t got[14];
    dsp::AdpcmHistory h;
    dsp::adpcm_decode(a, sizeof a, 0, coef, h, got);
    const int16_t want_a[14] = {1, 3, 6, 5, 12, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    for (int k = 0; k < 14; k++) CHECK(got[k] == want_a[k], "sum vector [%d]: %d, want %d", k, got[k], want_a[k]);
    CHECK(h.h1 == 4 && h.h2 == 4, "history after the frame: %d %d", h.h1, h.h2);

    // Predictor 1, scale 4: 16, then the line continued: 32, 48, 64.
    const uint8_t b[8] = {0x14, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    h = {};
    dsp::adpcm_decode(b, sizeof b, 0, coef, h, std::span<int16_t>(got, 4));
    const int16_t want_b[4] = {16, 32, 48, 64};
    for (int k = 0; k < 4; k++) CHECK(got[k] == want_b[k], "line vector [%d]: %d, want %d", k, got[k], want_b[k]);

    // Clamping, and the second frame's own header: scale 12, 7 7 -8 -> 28672, 32767 (clamped), -1.
    const uint8_t c[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x77, 0x80, 0, 0, 0, 0, 0};
    h = {};
    dsp::adpcm_decode(c, sizeof c, 14, coef, h, std::span<int16_t>(got, 3));
    CHECK(got[0] == 28672 && got[1] == 32767 && got[2] == -1, "clamp vector: %d %d %d", got[0], got[1], got[2]);
    CHECK(dsp::adpcm_bytes(14) == 8 && dsp::adpcm_bytes(15) == 10 && dsp::adpcm_bytes(28) == 16, "adpcm sizes");

    // Any bytes, from any sample on, also a buffer cut short: a run at once gives what one sample after another does.
    uint32_t seed = 1;
    const auto random = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    for (int round = 0; round < 2000; round++) {
        uint8_t bytes[64];
        for (auto& x : bytes) x = uint8_t(random());
        dsp::AdpcmCoefficients any{};
        for (auto& x : any.c) x = int16_t(random());
        const uint64_t size = random() % (sizeof bytes + 1), first = random() % 130;
        dsp::AdpcmHistory one{int16_t(random()), int16_t(random())}, run = one;
        float out[70];
        const size_t count = random() % 71;
        dsp::adpcm_decode(bytes, size, first, any, run, std::span(out, count));
        bool same = true;
        for (size_t k = 0; k < count; k++) same &= out[k] == float(dsp::adpcm_sample(bytes, size, first + k, any, one));
        CHECK(same && one.h1 == run.h1 && one.h2 == run.h2, "round %d: %zu samples from %d of %d bytes", round, count,
              int(first), int(size));
    }

    // Through the renderer: a 48 kHz ADPCM voice at pitch 1 comes out sample for sample, three samples late (the
    // resampler's history), from the second frame on (the first ramps its volume in).
    Fixture f;
    std::vector<uint8_t> data(dsp::adpcm_bytes(14 * 60));
    for (size_t fr = 0; fr < data.size() / 8; fr++) {
        data[fr * 8] = 0x02;  // predictor 0, scale 2
        for (int k = 1; k < 8; k++) data[fr * 8 + size_t(k)] = uint8_t(((fr + size_t(k)) % 3 == 0) ? 0x71 : 0x9F);
    }
    AdpcmParameter p{};
    p.coefficients[0] = 2048;
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::Adpcm), 0, &p, sizeof p), "voice");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    WaveBuffer wb = wave(data.data(), data.size(), 14 * 60);
    CHECK(AppendWaveBuffer(&v, &wb), "append");
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    std::vector<int16_t> ref(14 * 60);
    dsp::AdpcmHistory rh;
    dsp::AdpcmCoefficients rc{};
    rc.c[0] = 2048;
    dsp::adpcm_decode(data.data(), data.size(), 0, rc, rh, ref);
    f.frame();
    f.frame();
    int bad = 0;
    for (int k = 0; k < 240; k++)
        if (f.at(k, 0) != ref[size_t(240 + k - 3)] || f.at(k, 1) != 0) bad++;
    CHECK(bad == 0, "renderer ADPCM output differs at %d samples", bad);
}

void test_pcm_formats() {
    const int8_t s8[2] = {-128, 127};
    CHECK(dsp::pcm_sample(reinterpret_cast<const uint8_t*>(&s8[0]), wire::SampleFormat::PcmInt8) == -32768.0f, "s8 min");
    CHECK(dsp::pcm_sample(reinterpret_cast<const uint8_t*>(&s8[1]), wire::SampleFormat::PcmInt8) == 32512.0f, "s8 max");
    const int16_t s16 = -12345;
    CHECK(dsp::pcm_sample(reinterpret_cast<const uint8_t*>(&s16), wire::SampleFormat::PcmInt16) == -12345.0f, "s16");
    const uint8_t s24[3] = {0x00, 0x00, 0x80};  // -2^23
    CHECK(dsp::pcm_sample(s24, wire::SampleFormat::PcmInt24) == -32768.0f, "s24");
    const int32_t s32 = 1 << 30;
    CHECK(dsp::pcm_sample(reinterpret_cast<const uint8_t*>(&s32), wire::SampleFormat::PcmInt32) == 16384.0f, "s32");
    const float f32 = -0.25f;
    CHECK(dsp::pcm_sample(reinterpret_cast<const uint8_t*>(&f32), wire::SampleFormat::PcmFloat) == -8192.0f, "f32");
    // One channel of an interleaved buffer; what lies past its last byte is silence.
    const int16_t pairs[6] = {1, -1, 2, -2, 3, -3};
    const auto* bytes = reinterpret_cast<const uint8_t*>(pairs);
    float out[4];
    dsp::pcm_decode(bytes, sizeof pairs - 2, 1, wire::SampleFormat::PcmInt16, 2, 1, out);  // the last right one is cut off
    CHECK(out[0] == -2 && out[1] == 0 && out[2] == 0, "right channel: %g %g %g", double(out[0]), double(out[1]), double(out[2]));
    dsp::pcm_decode(bytes, sizeof pairs - 2, 1, wire::SampleFormat::PcmInt16, 2, 0, out);
    CHECK(out[0] == 2 && out[1] == 3 && out[2] == 0, "left channel: %g %g %g", double(out[0]), double(out[1]), double(out[2]));
    dsp::pcm_decode(bytes, sizeof pairs, 9, wire::SampleFormat::PcmInt16, 2, 0, out);
    CHECK(out[0] == 0 && out[3] == 0, "from past the end");
    // The output's rounding: as lrint's, held at the ends, and nothing for what is no number.
    int wrong = 0;
    for (int k = -33000 * 8; k <= 33000 * 8; k++) {
        const float v = float(k) / 8;
        wrong += dsp::mixed_pcm16(v) != std::lrint(std::clamp(v, -32768.0f, 32767.0f));
    }
    CHECK(wrong == 0, "rounding differs at %d values", wrong);
    CHECK(dsp::mixed_pcm16(std::numeric_limits<float>::quiet_NaN()) == 0 && dsp::mixed_pcm16(1e30f) == 32767 &&
              dsp::mixed_pcm16(-std::numeric_limits<float>::infinity()) == 0, "not a number");
    const float loud[11] = {1, -5, 2, std::numeric_limits<float>::quiet_NaN(), 3, std::numeric_limits<float>::infinity(), 0, 1, 2, 4, -7};
    CHECK(dsp::peak_of(loud, 0) == 7 && dsp::peak_of(std::span(loud, 9), 6) == 6, "peak");
    CHECK(dsp::sample_bytes(wire::SampleFormat::PcmInt24) == 3 && dsp::sample_bytes(wire::SampleFormat::Adpcm) == 0, "bytes");
}

void test_resample() {
    // Pitch 1: the source three samples late, exactly.
    const uint64_t one = uint64_t{1} << 32;
    std::vector<float> src(4 + 240);
    for (size_t k = 0; k < 240; k++) src[4 + k] = float(k * 7 % 101);
    std::vector<float> out(240);
    CHECK(dsp::resample_need(0, one, 240) == 240, "need at 1:1");
    CHECK(dsp::resample(src, 0, one, out) == 0, "fraction at 1:1");
    int bad = 0;
    for (size_t k = 3; k < 240; k++) bad += out[k] != src[4 + k - 3];
    CHECK(bad == 0, "1:1 output differs at %d", bad);

    const uint64_t double_step = one * 2;
    std::vector<float> skipped(4 + out.size() * 2, std::numeric_limits<float>::quiet_NaN());
    for (size_t k = 0; k < out.size(); ++k) skipped[1 + 2 * k] = float(k);
    CHECK(dsp::resample(skipped, 0, double_step, out) == 0, "double-rate playback stays on whole source samples");
    bad = 0;
    for (size_t k = 0; k < out.size(); ++k) bad += out[k] != float(k);
    CHECK(bad == 0, "skipped source samples do not affect the selected samples at double rate");

    for (size_t k = 0; k < skipped.size(); ++k) skipped[k] = float(k);
    const uint64_t half_sample = one / 2;
    CHECK(dsp::resample(skipped, half_sample, double_step, out) == half_sample &&
              out[0] == 1.5f && out[239] == 479.5f,
          "an integer rate change preserves the previous fractional phase");

    // A line stays a line at any step (Catmull-Rom reproduces linear signals): 24 kHz to 48 kHz and 44.1 kHz.
    for (const double ratio : {0.5, 44100.0 / 48000.0, 1.7}) {
        const uint64_t step = uint64_t(std::llround(ratio * 4294967296.0));
        uint64_t frac = 0;
        double worst = 0;
        double pos = 0;  // source samples consumed so far
        std::vector<float> hist(4, 0.0f);
        for (int frame = 0; frame < 3; frame++) {
            const uint64_t need = dsp::resample_need(frac, step, 240);
            std::vector<float> s(hist);
            for (uint64_t j = 0; j < need; j++) s.push_back(float((pos + double(j)) * 10.0));
            std::vector<float> o(240);
            const uint64_t next = dsp::resample(s, frac, step, o);
            for (int k = 0; k < 240; k++) {
                const double q = double(frac) / 4294967296.0 + double(k) * double(step) / 4294967296.0;
                const double want = (pos + q - 3.0) * 10.0;  // three samples late (and the zero history before the line)
                if (pos + q >= 4.0) worst = std::max(worst, std::fabs(o[size_t(k)] - want));
            }
            hist.assign(s.end() - 4, s.end());
            pos += double(need);
            frac = next;
        }
        CHECK(worst < 0.05, "ratio %.4f: line off by %.4f", ratio, worst);
    }
}

void test_wire_layout() {
    const uint32_t magic = wire::revision_magic(7);
    CHECK(std::memcmp(&magic, "REV7", 4) == 0, "revision magic");
    CHECK(wire::revision_number(magic) == 7 && wire::is_revision_magic(magic), "revision number");
    AudioRendererParameter p;
    std::memset(&p, 0xAB, sizeof p);
    InitializeAudioRendererParameter(&p);
    CHECK(p.sample_rate == 48000 && p.sample_count == 240 && p.mix_buffer_count == 1 && p.sub_mix_count == 0 &&
              p.voice_count == 1 && p.sink_count == 1 && p.effect_count == 0 && p.performance_frame_count == 0 &&
              !p.is_voice_drop_enabled && p.splitter_count == 0 && p.rendering_device == 0 && p.execution_mode == 0,
          "parameter defaults");
    CHECK(p.magic == magic, "parameter magic");
    // Sizes the SDK computes the same way.
    p.sample_count = 240;
    CHECK(GetRequiredBufferSizeForAuxSendReturnBuffer(&p, 3, 2) == ((240 * 3 * 2 * 4 + 0xBF) & ~size_t{0x3F}), "aux size");
    CHECK(GetRequiredBufferSizeForCircularBufferSink(&p, 2, 2, int(wire::SampleFormat::PcmInt16)) == 240 * 2 * 2 * 2,
          "circular size");
    const auto huge = std::numeric_limits<int>::max();
    CHECK(GetRequiredBufferSizeForAuxSendReturnBuffer(nullptr, 1, 2) == 0 &&
              GetRequiredBufferSizeForAuxSendReturnBuffer(&p, -1, 2) == 0 &&
              GetRequiredBufferSizeForAuxSendReturnBuffer(&p, huge, huge) == 0,
          "invalid aux buffer shape does not wrap");
    CHECK(GetRequiredBufferSizeForCircularBufferSink(&p, huge, huge, int(wire::SampleFormat::PcmInt16)) == 0,
          "overflowing circular buffer shape is rejected");
    auto invalid = p;
    invalid.voice_count = invalid.effect_count = invalid.performance_frame_count = huge;
    CHECK(GetRequiredBufferSizeForPerformanceFrames(invalid) == 0, "oversized performance buffer request is rejected");
    CHECK(OpenAudioRenderer(nullptr, p, nullptr, 0) != 0 && InitializeAudioRendererConfig(nullptr, p, nullptr, 0) != 0,
          "audio initialization needs a destination");
    AudioDeviceName names[4];
    CHECK(ListAudioDeviceName(names, 4) == 3 && std::strcmp(names[0].name, "AudioTvOutput") == 0, "device names");
    CHECK(ListAudioDeviceName(nullptr, 3) == 0, "listing without a destination writes no device names");
    CHECK(GetActiveAudioDeviceChannelCountForOutput() == 2, "channels");
}

void test_update_roundtrip() {
    wire::Parameter p{};
    p.sample_rate = 48000, p.sample_count = 240, p.mix_buffer_count = 4, p.voice_count = 2, p.sink_count = 1;
    p.revision = wire::revision_magic(7);
    Renderer r(p);
    std::vector<uint8_t> in(update_in_size(p), 0), out(update_out_size(p), 0), perf(0x30, 0);
    wire::UpdateHeader h{};
    h.revision = p.revision;
    h.behavior = sizeof(wire::BehaviorIn);
    h.memory_pools = memory_pool_count(p) * sizeof(wire::MemoryPoolIn);
    h.voice_resources = channel_resource_count(p) * sizeof(wire::ChannelResourceIn);
    h.voices = 2 * sizeof(wire::VoiceIn);
    h.mixes = sizeof(wire::MixIn);
    h.sinks = sizeof(wire::SinkIn);
    h.performance = sizeof(wire::PerformanceIn);
    h.total = uint32_t(in.size());
    std::memcpy(in.data(), &h, sizeof h);
    // A pool asking to attach.
    wire::MemoryPoolIn pool{};
    pool.address = 0x1000, pool.size = 0x1000, pool.state = wire::PoolState::RequestAttach;
    std::memcpy(in.data() + sizeof h + sizeof(wire::BehaviorIn), &pool, sizeof pool);
    CHECK(r.request_update(in, out, perf) == 0, "update");
    wire::UpdateHeader o;
    std::memcpy(&o, out.data(), sizeof o);
    CHECK(o.total == update_out_size(p) && o.voices == 2 * sizeof(wire::VoiceOut) && o.memory_pools == memory_pool_count(p) * 16,
          "answer sizes: total %u voices %u pools %u", o.total, o.voices, o.memory_pools);
    wire::MemoryPoolOut po;
    std::memcpy(&po, out.data() + sizeof o, sizeof po);
    CHECK(po.state == wire::PoolState::Attached, "pool attached: %u", unsigned(po.state));
    uint32_t pmagic;
    std::memcpy(&pmagic, perf.data(), 4);
    CHECK(pmagic == wire::kPerformanceMagic, "performance frame");
    // Malformed blocks are refused, not read past.
    CHECK(r.request_update(std::span<const uint8_t>(in.data(), in.size() - 16), out, {}) != 0, "short input");
    auto bad = in;
    wire::UpdateHeader hb = h;
    hb.voices -= 16;
    std::memcpy(bad.data(), &hb, sizeof hb);
    CHECK(r.request_update(bad, out, {}) != 0, "voice section size");
    hb = h;
    hb.revision = 0x12345678;
    std::memcpy(bad.data(), &hb, sizeof hb);
    CHECK(r.request_update(bad, out, {}) == kResultUnsupportedRevision, "revision");
    CHECK(r.request_update(in, std::span<uint8_t>(out.data(), 32), {}) != 0, "short output");

    const auto put = [&](size_t offset, const auto& value) { std::memcpy(in.data() + offset, &value, sizeof value); };
    const auto resources_at = sizeof h + h.behavior + h.memory_pools;
    for (uint32_t i = 0; i < channel_resource_count(p); ++i) {
        wire::ChannelResourceIn channel{};
        channel.id = i;
        channel.in_use = 1;
        channel.mix[0] = 1;
        put(resources_at + i * sizeof channel, channel);
    }
    const auto voices_at = resources_at + h.voice_resources;
    auto pcm = constant_pcm(960, {4096});
    wire::VoiceIn voice{};
    voice.is_new = voice.in_use = 1;
    voice.play_state = wire::PlayState::Started;
    voice.sample_format = wire::SampleFormat::PcmInt16;
    voice.sample_rate = 48000;
    voice.channel_count = voice.wave_buffer_count = 1;
    voice.wave_buffer_index = 2;
    voice.volume = voice.pitch = 1;
    auto& buffer = voice.wave_buffers[voice.wave_buffer_index];
    buffer.address = reinterpret_cast<uintptr_t>(pcm.data());
    buffer.size = pcm.size() * sizeof(int16_t);
    buffer.end = static_cast<int32_t>(pcm.size());
    put(voices_at, voice);
    wire::VoiceIn inactive{};
    inactive.id = 1;
    put(voices_at + sizeof voice, inactive);
    const auto mixes_at = voices_at + h.voices + h.effects;
    wire::MixIn mix{};
    mix.in_use = 1;
    mix.buffer_count = 2;
    mix.volume = 1.0f;
    put(mixes_at, mix);
    wire::SinkIn sink{};
    sink.in_use = 1;
    sink.type = wire::SinkType::Device;
    sink.device.input_count = 2;
    sink.device.inputs[1] = 1;
    put(mixes_at + h.mixes, sink);
    r.start();
    CHECK(r.request_update(in, out, {}) == 0, "configure the playing voice before a rejected update");
    std::vector<int16_t> sounds(p.sample_count * 2);
    r.render(sounds, 2);
    r.render(sounds, 2);
    CHECK(sounds[0] == 4096 && sounds[1] == 0, "baseline mono voice through the first channel");
    const auto previous_answer = out;
    const auto accepted = r.updates();
    bad = in;
    inactive.id = 0;
    std::memcpy(bad.data() + voices_at, &inactive, sizeof inactive);
    mix.buffer_count = 5;  // this is representable in a mix but exceeds the renderer's four buffers
    std::memcpy(bad.data() + mixes_at, &mix, sizeof mix);
    CHECK(r.request_update(bad, out, {}) == kResultInvalidArgument && out == previous_answer && r.updates() == accepted,
          "a late invalid mix leaves the answer and update count alone");
    r.render(sounds, 2);
    CHECK(sounds[0] == 4096 && sounds[1] == 0, "a rejected update leaves voices and output routing intact");
    const auto previous_request = in;
    CHECK(r.request_update(in, in, {}) == kResultInvalidArgument && in == previous_request,
          "overlapping request and response buffers are refused");
    CHECK(r.request_update(in, out, out) == kResultInvalidArgument && out == previous_answer,
          "overlapping response and performance buffers are refused");
    CHECK(dsp::mixed_pcm16(1e30f) == INT16_MAX && dsp::mixed_pcm16(-1e30f) == INT16_MIN &&
              dsp::mixed_pcm16(std::numeric_limits<float>::infinity()) == 0,
          "large finite mixed samples saturate and nonfinite samples become silence");
}

// Queues made at random (sections of any length, the last one often a loop, one or two channels, any rate and pitch)
// against the whole source written out beforehand and the curve between its samples from the formula: each sample in
// its place, across every seam, and none too many or too few played over a long run.
void test_random_queues() {
    uint32_t seed = 11;
    const auto random = [&](uint32_t below) { return seed = seed * 1664525u + 1013904223u, (seed >> 8) % below; };
    int whole_rounds = 0;
    for (int round = 0; round < 40; round++) {
        const bool long_run = round == 0;
        Fixture f(2, 8, round % 5 == 4 ? 32000 : 48000);
        const int channels = 1 + int(random(2)), frame = f.param.sample_count;
        const int rates[] = {48000, 32000, 24000, 44100, 22050, 8000, 11025};
        const int rate = long_run ? 44100 : rates[random(7)];
        const float pitch = long_run ? 1.0f : random(3) ? 1.0f : 0.25f + float(random(1000)) / 500.0f;
        // Smooth enough to have no clipping, never twice the same.
        std::vector<int16_t> pcm(size_t(channels) * 6000);
        for (auto& x : pcm) x = int16_t(int(random(20001)) - 10000);
        struct Section { int start, end; bool loop; };
        std::vector<Section> queue;
        for (int k = 0, n = 1 + int(random(6)); k < n; k++) {
            const int start = int(random(5000)), end = start + 1 + int(random(k % 2 ? 900 : 12));
            queue.push_back({start, end, k == n - 1});
        }
        VoiceType v{};
        CHECK(AcquireVoiceSlot(&f.config, &v, rate, channels, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "voice");
        SetVoiceDestination(&f.config, &v, &f.final_mix);
        for (int c = 0; c < channels; c++) SetVoiceMixVolume(&v, &f.final_mix, 1.0f, c, c);
        SetVoicePitch(&v, pitch);
        SetVoicePlayState(&v, PlayState_Start);
        std::vector<WaveBuffer> waves(queue.size());
        size_t sent = 0;
        // The source position `at` of the voice as a sample of `pcm`.
        std::vector<int> order;
        for (const Section& s : queue)
            for (int k = s.start; k < s.end; k++) order.push_back(k);
        const Section last = queue.back();
        const auto source = [&](int64_t at, int c) -> double {
            if (at < 0) return 0;
            const int64_t n = int64_t(order.size());
            const int k = at < n ? order[size_t(at)] : last.start + int((at - n) % (last.end - last.start));
            return pcm[size_t(k * channels + c)];
        };
        const double step = std::round(double(rate) * double(pitch) / f.param.sample_rate * 4294967296.0) / 4294967296.0;
        const int frames = long_run ? 20000 : 80;  // (100 seconds)
        double worst = 0;
        int bad = 0;
        bool starved = false;
        for (int fr = 0; fr < frames; fr++) {
            for (; sent < queue.size(); sent++) {
                WaveBuffer& w = waves[sent];
                w = wave(pcm.data(), pcm.size() * 2, queue[sent].end, false, queue[sent].loop);
                w.start_sample_offset = queue[sent].start;
                if (!AppendWaveBuffer(&v, &w)) break;
            }
            f.update();
            f.frame();
            // (Four short sections can be over before the frame is, and then the queue rightly ran dry.)
            if ((starved = f.renderer().take_stats().starved > 0)) break;
            while (GetReleasedWaveBuffer(&v)) {}
            if (!fr || (long_run && fr % 97)) continue;  // (the first frame's volume ramps in)
            for (int k = 0; k < frame; k++)
                for (int c = 0; c < channels; c++) {
                    const double at = (double(fr) * frame + k) * step;
                    const auto whole = int64_t(std::floor(at));
                    const double t = at - double(whole);
                    // Catmull-Rom between p1 and p2; the newest sample of the four is the one at `whole` - 1.
                    const double p0 = source(whole - 4, c), p1 = source(whole - 3, c), p2 = source(whole - 2, c),
                                 p3 = source(whole - 1, c);
                    const double want = 0.5 * (2 * p1 + (p2 - p0) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t * t +
                                               (3 * p1 - p0 - 3 * p2 + p3) * t * t * t);
                    const double off = std::fabs(f.at(k, c) - std::clamp(want, -32768.0, 32767.0));
                    worst = std::max(worst, off), bad += off > 1.0;
                }
        }
        CHECK(!bad, "round %d (%d Hz, pitch %g, %d channels, %zu sections): %d samples off, by %g at most", round, rate,
              double(pitch), channels, queue.size(), bad, worst);
        if (!starved) {
            whole_rounds++;
            f.update();
            const auto want = int64_t(std::floor(double(frames) * frame * step));
            CHECK(std::llabs(GetVoicePlayedSampleCount(&v) - want) <= 0, "round %d: played %lld, want %lld", round,
                  (long long)GetVoicePlayedSampleCount(&v), (long long)want);
        }
        if (long_run) CHECK(!starved, "the long run ran dry");
    }
    CHECK(whole_rounds >= 20, "only %d rounds were compared to their end", whole_rounds);
}

void test_voice_lifecycle() {
    Fixture f;
    auto pcm = constant_pcm(480, {1000});
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "voice");
    CHECK(IsVoiceValid(&v) && GetVoiceNodeId(&v) != 0, "valid");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    WaveBuffer b1 = wave(pcm.data(), pcm.size() * 2, 480), b2 = wave(pcm.data(), pcm.size() * 2, 480, true);
    CHECK(AppendWaveBuffer(&v, &b1) && AppendWaveBuffer(&v, &b2), "append");
    // Not started: buffers wait, nothing is played.
    f.update();
    f.frame();
    f.update();
    CHECK(GetVoicePlayedSampleCount(&v) == 0 && GetReleasedWaveBuffer(&v) == nullptr, "stopped voice plays nothing");
    SetVoicePlayState(&v, PlayState_Start);
    CHECK(GetVoicePlayState(&v) == PlayState_Start, "play state");
    f.update();
    f.frame();
    f.update();
    CHECK(GetVoicePlayedSampleCount(&v) == 240, "played %lld", (long long)GetVoicePlayedSampleCount(&v));
    CHECK(GetReleasedWaveBuffer(&v) == nullptr, "first buffer still playing");
    f.frame();
    f.update();
    CHECK(GetVoicePlayedSampleCount(&v) == 480, "played 480");
    CHECK(GetReleasedWaveBuffer(&v) == &b1, "first buffer given back");
    CHECK(GetReleasedWaveBuffer(&v) == nullptr, "only once");
    f.frame();
    f.frame();
    f.update();
    CHECK(GetReleasedWaveBuffer(&v) == &b2, "second buffer given back");
    CHECK(GetVoicePlayedSampleCount(&v) == 0, "end of stream resets the count: %lld", (long long)GetVoicePlayedSampleCount(&v));
    // Sound to the end of the stream, then silence (after the resampler's three samples of history).
    CHECK(f.at(239, 0) == 1000, "sound to the end: %d", f.at(239, 0));
    f.frame();
    CHECK(f.at(2, 0) == 1000 && f.at(3, 0) == 0 && f.at(239, 0) == 0, "silent after the end: %d %d", f.at(2, 0), f.at(3, 0));

    // A looping buffer is never given back; Pause holds, Stop gives everything back.
    WaveBuffer lb = wave(pcm.data(), 200, 100, false, true);
    CHECK(AppendWaveBuffer(&v, &lb), "append loop");
    f.update();
    for (int i = 0; i < 5; i++) f.frame();
    f.update();
    CHECK(GetReleasedWaveBuffer(&v) == nullptr && GetVoicePlayedSampleCount(&v) == 1200, "loop keeps playing: %lld",
          (long long)GetVoicePlayedSampleCount(&v));
    CHECK(f.at(100, 0) == 1000, "looping sound: %d", f.at(100, 0));
    SetVoicePlayState(&v, PlayState_Pause);
    f.update();
    f.frame();
    f.update();
    CHECK(GetVoicePlayedSampleCount(&v) == 1200, "paused");
    f.frame();
    CHECK(f.at(0, 0) == 0, "and silent by the second frame: %d", f.at(0, 0));
    SetVoicePlayState(&v, PlayState_Stop);
    f.update();
    f.frame();
    f.update();
    CHECK(GetReleasedWaveBuffer(&v) == &lb, "stop gives the loop back");
    // Four buffers at most.
    WaveBuffer q[5];
    int appended = 0;
    for (auto& w : q) {
        w = wave(pcm.data(), 2, 1);
        appended += AppendWaveBuffer(&v, &w);
    }
    CHECK(appended == 4, "four slots: %d", appended);
    ReleaseVoiceSlot(&f.config, &v);
    CHECK(!IsVoiceValid(&v), "released");

    Fixture sparse(2, 65);
    VoiceType slots[65]{};
    for (auto& slot : slots)
        CHECK(AcquireVoiceSlot(&sparse.config, &slot, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0),
              "acquire a slot in the sparse renderer");
    for (size_t k = 1; k < 64; ++k) ReleaseVoiceSlot(&sparse.config, &slots[k]);
    const WaveBuffer loop = wave(pcm.data(), pcm.size() * 2, 480, false, true);
    for (int c = 0; c < 2; ++c) {
        VoiceType& slot = slots[c * 64];
        SetVoiceDestination(&sparse.config, &slot, &sparse.final_mix);
        SetVoiceMixVolume(&slot, &sparse.final_mix, 1.0f, 0, c);
        CHECK(AppendWaveBuffer(&slot, &loop), "queue samples in both voice groups");
        SetVoicePlayState(&slot, PlayState_Start);
    }
    sparse.update();
    sparse.frame();
    sparse.frame();
    CHECK(sparse.at(0, 0) == 1000 && sparse.at(0, 1) == 1000, "slots 0 and 64 both contribute to the output");
    ReleaseVoiceSlot(&sparse.config, &slots[64]);
    sparse.update();
    sparse.frame();
    sparse.frame();
    CHECK(sparse.at(0, 0) == 1000 && sparse.at(0, 1) == 0, "releasing slot 64 leaves slot 0 playing");
}

// A voice cut off in mid-wave fades out within a frame, in every way it can be cut off; it never steps to silence.
void test_ends() {
    enum { kStop, kPause, kRelease, kElsewhere, kRestart };
    for (const int how : {kStop, kPause, kRelease, kElsewhere, kRestart}) {
        Fixture f;
        auto pcm = constant_pcm(4800, {10000});
        SubMixType sub{};
        CHECK(AcquireSubMix(&f.config, &sub, 48000, 1), "sub mix");
        SetSubMixDestination(&f.config, &sub, &f.final_mix);
        SetSubMixMixVolume(&sub, &f.final_mix, 1.0f, 0, 1);
        VoiceType v{};
        AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
        SetVoiceDestination(&f.config, &v, &f.final_mix);
        SetVoiceMixVolume(&v, &f.final_mix, 0.5f, 0, 0);
        SetVoiceVolume(&v, 0.8f);
        WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800, false, true);
        AppendWaveBuffer(&v, &b);
        SetVoicePlayState(&v, PlayState_Start);
        f.update();
        for (int k = 0; k < 3; k++) f.frame();
        CHECK(f.at(239, 0) == 4000 && f.renderer().take_stats().cut == 0, "end %d: playing: %d", how, f.at(239, 0));
        if (how == kStop) SetVoicePlayState(&v, PlayState_Stop);
        if (how == kPause) SetVoicePlayState(&v, PlayState_Pause);
        if (how == kRelease || how == kRestart) ReleaseVoiceSlot(&f.config, &v);
        if (how == kElsewhere) SetVoiceDestination(&f.config, &v, &sub);
        if (how == kRestart) {  // the slot is another voice's before the renderer has seen it free
            AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
            SetVoiceDestination(&f.config, &v, &f.final_mix);
        }
        f.update();
        f.frame();
        int step = 4000 - f.at(0, 0);
        bool falling = true;
        for (int k = 1; k < 240; k++) {
            step = std::max(step, f.at(k - 1, 0) - f.at(k, 0));
            falling = falling && f.at(k, 0) <= f.at(k - 1, 0);
        }
        CHECK(step > 0 && step < 200 && falling && f.at(239, 0) <= 1, "end %d: the largest step %d, last %d", how, step,
              f.at(239, 0));
        const Renderer::Stats stats = f.renderer().take_stats();
        CHECK(stats.cut == 1 && near(stats.cut_most, 4000, 1), "end %d: %d cut, %.0f", how, int(stats.cut), stats.cut_most);
        f.frame();
        f.frame();
        CHECK(f.at(0, 0) == 0 && f.at(239, 0) == 0 && f.renderer().take_stats().cut == 0, "end %d: silent after", how);
    }
}

void test_mix_levels() {
    Fixture f;
    auto pcm = constant_pcm(4800, {10000});
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "voice");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceVolume(&v, 0.5f);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    SetVoiceMixVolume(&v, &f.final_mix, 0.25f, 0, 1);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.frame();
    // The first frame ramps in from silence.
    CHECK(f.at(0, 0) == 0 && f.at(120, 0) > 0 && f.at(120, 0) < 5000, "ramp in: %d %d", f.at(0, 0), f.at(120, 0));
    f.frame();
    CHECK(f.at(0, 0) == 5000 && f.at(239, 0) == 5000 && f.at(0, 1) == 1250 && f.at(239, 1) == 1250, "levels: %d %d",
          f.at(0, 0), f.at(0, 1));
    // A volume change ramps over one frame to the new level.
    SetVoiceVolume(&v, 1.0f);
    f.update();
    f.frame();
    CHECK(f.at(0, 0) == 5000 && f.at(120, 0) > 5000 && f.at(120, 0) < 10000, "ramp: %d", f.at(120, 0));
    f.frame();
    CHECK(f.at(0, 0) == 10000 && f.at(0, 1) == 2500, "new level: %d %d", f.at(0, 0), f.at(0, 1));
    // The final mix's volume and the device's.
    f.renderer().set_device_volume(0.5f);
    f.frame();
    f.frame();
    CHECK(f.at(0, 0) == 5000, "device volume: %d", f.at(0, 0));
    f.renderer().set_device_volume(1.0f);
    // Two voices add.
    VoiceType w{};
    AcquireVoiceSlot(&f.config, &w, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
    SetVoiceDestination(&f.config, &w, &f.final_mix);
    SetVoiceMixVolume(&w, &f.final_mix, 1.0f, 0, 0);
    WaveBuffer b2 = wave(pcm.data(), pcm.size() * 2, 4800);
    AppendWaveBuffer(&w, &b2);
    SetVoicePlayState(&w, PlayState_Start);
    f.update();
    f.frame();
    f.frame();
    f.frame();
    CHECK(f.at(0, 0) == 20000, "sum: %d", f.at(0, 0));
    // Clipped at the sink.
    SetVoiceVolume(&w, 3.0f);
    f.update();
    f.frame();
    f.frame();
    CHECK(f.at(0, 0) == 32767, "clip: %d", f.at(0, 0));
    // At pitch 2 a voice consumes 480 samples a frame (two frames at pitch 1 were played before this update).
    const auto played = GetVoicePlayedSampleCount(&w);
    SetVoicePitch(&w, 2.0f);
    f.update();
    f.frame();
    f.update();
    (void)played;
    CHECK(GetVoicePlayedSampleCount(&w) - played == 240 * 2 + 240 * 2, "pitch 2: %lld",
          (long long)(GetVoicePlayedSampleCount(&w) - played));
}

void test_submix() {
    Fixture f;
    auto pcm = constant_pcm(9600, {8000});
    SubMixType inner{}, outer{};
    CHECK(AcquireSubMix(&f.config, &outer, 48000, 2), "outer");
    CHECK(AcquireSubMix(&f.config, &inner, 48000, 1), "inner");
    SetSubMixDestination(&f.config, &outer, &f.final_mix);
    SetSubMixDestination(&f.config, &inner, &outer);
    SetSubMixMixVolume(&inner, &outer, 1.0f, 0, 0);
    SetSubMixMixVolume(&inner, &outer, 0.5f, 0, 1);
    SetSubMixVolume(&outer, 0.5f);
    SetSubMixMixVolume(&outer, &f.final_mix, 1.0f, 0, 0);
    SetSubMixMixVolume(&outer, &f.final_mix, 1.0f, 1, 1);
    CHECK(GetSubMixNodeId(&inner) != GetSubMixNodeId(&outer), "node ids");
    VoiceType v{};
    AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
    SetVoiceDestination(&f.config, &v, &inner);
    SetVoiceMixVolume(&v, &inner, 1.0f, 0, 0);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 9600);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.frame();
    f.frame();
    // voice 8000 -> inner -> outer (L 8000, R 4000) * 0.5 -> final.
    CHECK(f.at(0, 0) == 4000 && f.at(239, 1) == 2000, "chain: %d %d", f.at(0, 0), f.at(239, 1));
    // Mix buffers are counted: 2 (final) + 2 + 1 of 24; a sub-mix of 24 more does not fit.
    SubMixType big{};
    CHECK(!AcquireSubMix(&f.config, &big, 48000, 24), "mix buffers exhausted");
    ReleaseSubMix(&f.config, &inner);
    f.update();
    f.frame();
    f.frame();
    CHECK(f.at(0, 0) == 0, "released sub-mix is silent");
}

void test_downmix() {
    Fixture f(6, 2);
    auto pcm = constant_pcm(4800, {1000, 2000, 3000, 4000, 5000, 6000});
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 6, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "6ch voice");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    for (int c = 0; c < 6; c++) SetVoiceMixVolume(&v, &f.final_mix, 1.0f, c, c);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.frame(6);
    f.frame(6);
    for (int c = 0; c < 6; c++) CHECK(f.at(10, c) == 1000 * (c + 1), "5.1 channel %d: %d", c, f.at(10, c));
    f.frame(2);
    // Default: front 1, centre 0.707, LFE 0.251, rear 0.707.
    CHECK(near(f.at(10, 0), 1000 + 3000 * 0.707 + 4000 * 0.251 + 5000 * 0.707, 1), "L %d", f.at(10, 0));
    CHECK(near(f.at(10, 1), 2000 + 3000 * 0.707 + 4000 * 0.251 + 6000 * 0.707, 1), "R %d", f.at(10, 1));
    DownMixParameter dm{{0.5f, 0.5f, 0.0f, 0.5f}};
    SetDownMixParameter(&f.sink, &dm);
    SetDownMixParameterEnabled(&f.sink, true);
    f.update();
    f.frame(2);
    CHECK(f.at(10, 0) == 4500 && f.at(10, 1) == 5500, "game's coefficients: %d %d", f.at(10, 0), f.at(10, 1));
    f.frame(1);
    CHECK(f.at(10, 0) == 5000, "mono: %d", f.at(10, 0));
}

void test_device_output() {
    Fixture f(1, 1);
    const auto pcm = constant_pcm(480, {-13000});
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "voice");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    const WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 480, false, true);
    CHECK(AppendWaveBuffer(&v, &b), "enqueue looping voice");
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.frame(6);  // The voice ramps in on its first frame.
    (void)f.renderer().take_stats();

    const size_t samples = size_t(f.param.sample_count) * 6;
    std::vector<int16_t> out(samples + 1, 1234);
    f.renderer().render(out, 6);
    bool routed = true;
    for (size_t k = 0; k < samples; ++k) routed &= out[k] == (k % 6 < 2 ? -13000 : 0);
    CHECK(routed && out.back() == 1234, "mono routes to both fronts, clears the other outputs, and preserves the padding");
    CHECK(f.renderer().take_stats().peak == 13000, "peak is measured from the directly routed sample");

    f.renderer().set_device_volume(0.5f);
    f.frame(6);
    CHECK(f.at(0, 0) == -13000 && f.at(120, 1) == -9750 && f.at(120, 2) == 0, "gain ramps on the routed channels");
    f.frame(6);
    CHECK(f.at(0, 0) == -6500 && f.renderer().take_stats().peak == 13000, "settled device gain and recorded peak");
}

void test_biquad() {
    // Impulse response of y = x/4 + 3/4 y1: 0.25, 0.1875, 0.140625.
    wire::BiquadIn q{};
    q.enable = 1;
    q.numerator[0] = 4096;
    q.denominator[0] = 12288;
    dsp::BiquadState z;
    float x[4] = {1, 0, 0, 0};
    dsp::biquad(q, z, x);
    CHECK(x[0] == 0.25f && x[1] == 0.1875f && x[2] == 0.140625f, "impulse: %g %g %g", x[0], x[1], x[2]);

    Fixture f;
    auto pcm = constant_pcm(4800, {10000});
    VoiceType v{};
    AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    BiquadFilterParameter half{true, 0, {8192, 0, 0}, {0, 0}};
    SetVoiceBiquadFilterParameter(&v, 1, half);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.frame();
    f.frame();
    CHECK(f.at(5, 0) == 5000, "filter halves: %d", f.at(5, 0));
}

void test_aux_rings() {
    Fixture f;
    auto pcm = constant_pcm(9600, {4000});
    VoiceType v{};
    AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    SetVoiceMixVolume(&v, &f.final_mix, 0.5f, 0, 1);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 9600);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);

    const size_t size = GetRequiredBufferSizeForAuxSendReturnBuffer(&f.param, 4, 2);
    alignas(64) static uint8_t send[0x4000], ret[0x4000];
    CHECK(size <= sizeof send, "aux size %zu", size);
    AuxType aux{};
    CHECK(AddAux(&f.config, &aux, &f.final_mix, send, send, size) == kResultInvalidArgument, "aux rings cannot overlap");
    CHECK(AddAux(&f.config, &aux, &f.final_mix, send + 1, ret, size) == kResultInvalidArgument, "aux ring alignment");
    CHECK(AddAux(&f.config, &aux, &f.final_mix, send, ret, size) == 0, "add aux");
    const int8_t io[2] = {0, 1};
    SetAuxInputOutput(&aux, io, io, 2);
    SetAuxInputOutput(&aux, nullptr, io, 2);
    // A frame's samples on the bus, every channel (what the game sizes its reads by), not the ring's whole capacity.
    CHECK(GetAuxSampleRate(&aux) == 48000 && GetAuxSampleCount(&aux) == 480, "aux sizes %d", GetAuxSampleCount(&aux));
    SetAuxEnabled(&aux, true);
    f.update();
    CHECK(!IsAuxRemovable(&aux), "enabled aux is in use");
    f.frame();
    f.frame();
    // The game's side: both frames out (L then R, per frame), nothing returned yet so the output is silent.
    std::vector<int32_t> got(2000);
    const int n = ReadAuxSendBuffer(&aux, got.data(), 2000);
    CHECK(n == 960, "sent %d", n);
    CHECK(got[480 + 0] == 4000 && got[480 + 239] == 4000 && got[480 + 240] == 2000, "send data %d %d %d", got[480],
          got[480 + 239], got[480 + 240]);
    CHECK(f.at(0, 0) == 0, "no return yet: %d", f.at(0, 0));
    CHECK(f.renderer().take_stats().aux_underruns == 2, "underruns");
    // The game returns the second frame doubled; it comes out next frame.
    for (int k = 480; k < 960; k++) got[size_t(k)] *= 2;
    CHECK(WriteAuxReturnBuffer(&aux, got.data() + 480, 480) == 480, "returned");
    f.frame();
    CHECK(f.at(7, 0) == 8000 && f.at(7, 1) == 4000, "return: %d %d", f.at(7, 0), f.at(7, 1));
    f.frame();
    // A frame that comes too late: faded out from where the last stopped, silent after, and faded in again.
    CHECK(f.at(0, 0) > 7800 && f.at(47, 0) > 3900 && f.at(47, 0) < 4100 && f.at(47, 1) < 2100 && f.at(96, 0) == 0 &&
              f.at(239, 0) == 0, "underrun fades out: %d %d %d", f.at(0, 0), f.at(47, 0), f.at(96, 0));
    f.frame();
    CHECK(f.at(0, 0) == 0, "and stays silent: %d", f.at(0, 0));
    CHECK(WriteAuxReturnBuffer(&aux, got.data() + 480, 480) == 480, "returned again");
    f.frame();
    CHECK(f.at(0, 0) < 200 && f.at(47, 0) == 4000 && f.at(96, 0) == 8000, "and in again: %d %d %d", f.at(0, 0),
          f.at(47, 0), f.at(96, 0));
    // The ring keeps only what fits: a game that never reads loses the oldest.
    for (int i = 0; i < 8; i++) f.frame();
    CHECK(ReadAuxSendBuffer(&aux, got.data(), 2000) <= int((size - 0x80) / 4), "bounded");
    // Disabled: the mix passes straight through and the aux can be removed after the next update.
    SetAuxEnabled(&aux, false);
    f.update();
    f.frame();
    CHECK(f.at(7, 0) == 4000, "bypass: %d", f.at(7, 0));
    const int8_t swapped[2] = {1, 0};
    SetAuxInputOutput(&aux, io, swapped, 2);
    f.update();
    f.frame();
    CHECK(f.at(7, 0) == 2000 && f.at(7, 1) == 4000 && f.at(239, 0) == 2000 && f.at(239, 1) == 4000,
          "bypass swaps both original input channels: %d %d", f.at(7, 0), f.at(7, 1));
    CHECK(IsAuxRemovable(&aux), "removable");
    RemoveAux(&f.config, &aux, &f.final_mix);
    f.update();
    f.frame();
    CHECK(f.at(7, 0) == 4000, "removed");
}

void test_circular_sink() {
    Fixture f;
    auto pcm = constant_pcm(4800, {3000});
    VoiceType v{};
    AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    SetVoiceMixVolume(&v, &f.final_mix, -1.0f, 0, 1);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);
    const size_t size = GetRequiredBufferSizeForCircularBufferSink(&f.param, 4, 2, int(wire::SampleFormat::PcmInt16));
    std::vector<uint8_t> ring(size);
    CircularBufferSinkType cs{};
    const int8_t in[2] = {0, 1};
    CHECK(AddCircularBufferSink(&f.config, &cs, &f.final_mix, in, 2, ring.data(), ring.size(),
                                int(wire::SampleFormat::PcmInt16)) == 0,
          "add circular");
    CHECK(GetSinkNodeId(&cs) != GetSinkNodeId(&f.sink), "sink ids");
    f.update();
    f.frame();
    f.frame();
    f.update();
    std::vector<int16_t> got(2000);
    const size_t n = ReadCircularBufferSink(&cs, got.data(), got.size() * 2);
    CHECK(n == 2 * 2 * 240 * 2, "read %zu bytes", n);
    // Second frame: 240 left samples, then 240 right ones.
    CHECK(got[480] == 3000 && got[480 + 239] == 3000 && got[480 + 240] == -3000, "data %d %d %d", got[480], got[719],
          got[720]);
    CHECK(ReadCircularBufferSink(&cs, got.data(), got.size() * 2) == 0, "nothing new");
    const uint32_t old_node = GetSinkNodeId(&cs);
    RemoveCircularBufferSink(&f.config, &cs, &f.final_mix);
    // Reuse exactly the same ring and slot before sending the next update.
    std::fill(ring.begin(), ring.end(), uint8_t{0x7f});
    CHECK(AddCircularBufferSink(&f.config, &cs, &f.final_mix, in, 2, ring.data(), ring.size(),
                                int(wire::SampleFormat::PcmInt16)) == 0, "reattach the same ring");
    CHECK(GetSinkNodeId(&cs) != old_node, "a new circular sink has its own node identity");
    f.update();
    CHECK(ReadCircularBufferSink(&cs, got.data(), 1) == 0, "reattaching does not make the old write position readable");
    f.frame();
    f.update();
    const size_t fresh = ReadCircularBufferSink(&cs, got.data(), got.size() * 2);
    CHECK(fresh == 2 * 240 * 2 && got[0] == 3000 && got[240] == -3000, "the new sink starts at the beginning with one fresh frame");
    RemoveCircularBufferSink(&f.config, &cs, &f.final_mix);
    f.update();
    // The odd final byte is unused. The second write crosses the end in the
    // middle of a channel and then writes the other channel after the wrap.
    ring.assign(1101, uint8_t{0x7f});
    CHECK(AddCircularBufferSink(&f.config, &cs, &f.final_mix, in, 2, ring.data(), ring.size(),
                                int(wire::SampleFormat::PcmInt16)) == 0, "attach a wrapping ring");
    f.update();
    for (int frame = 0; frame < 2; ++frame) {
        f.frame();
        f.update();
        CHECK(ReadCircularBufferSink(&cs, got.data(), got.size() * 2) == 960, "one complete frame across the wrap");
        CHECK(std::all_of(got.begin(), got.begin() + 240, [](int16_t sample) { return sample == 3000; }) &&
              std::all_of(got.begin() + 240, got.begin() + 480, [](int16_t sample) { return sample == -3000; }),
              "circular samples retain their channel order across the wrap");
    }
    CHECK(ring.back() == 0x7f, "the spare byte in an odd-sized ring is untouched");
    RemoveCircularBufferSink(&f.config, &cs, &f.final_mix);
    f.update();
}

void test_memory_pools() {
    Fixture f;
    static uint8_t data[0x1000];
    MemoryPoolType pool{};
    CHECK(AcquireMemoryPool(&f.config, &pool, data, sizeof data), "acquire");
    CHECK(GetMemoryPoolState(&pool) == MemoryPoolState_Detached && !IsMemoryPoolAttached(&pool), "new");
    CHECK(RequestAttachMemoryPool(&pool) && GetMemoryPoolState(&pool) == MemoryPoolState_RequestAttach, "request attach");
    f.update();
    CHECK(IsMemoryPoolAttached(&pool) && GetMemoryPoolState(&pool) == MemoryPoolState_Attached, "attached");
    CHECK(!RequestAttachMemoryPool(&pool), "already attached");
    CHECK(RequestDetachMemoryPool(&pool) && GetMemoryPoolState(&pool) == MemoryPoolState_RequestDetach, "request detach");
    f.update();
    CHECK(GetMemoryPoolState(&pool) == MemoryPoolState_Detached && !IsMemoryPoolAttached(&pool), "detached");
    ReleaseMemoryPool(&f.config, &pool);
    CHECK(pool.record == nullptr, "released");
}

void test_performance() {
    Fixture f;
    std::vector<uint8_t> buffer(GetRequiredBufferSizeForPerformanceFrames(f.param));
    CHECK(buffer.size() >= sizeof(wire::PerformanceFrameHeader), "size %zu", buffer.size());
    CHECK(SetPerformanceFrameBuffer(&f.config, buffer.data(), buffer.size()) == 0, "set");
    PerformanceInfo info;
    PerformanceInfo_Construct(&info);
    CHECK(!PerformanceInfo_SetBuffer(&info, buffer.data(), buffer.size()), "no frame before an update");
    f.update();
    CHECK(PerformanceInfo_SetBuffer(&info, buffer.data(), buffer.size()), "frame after an update");
    int count = -1;
    PerformanceInfo_GetEntries(&info, &count);
    CHECK(count == 0 && PerformanceInfo_GetTotalProcessingTime(&info) == 0, "empty frame");
    CHECK(!PerformanceInfo_MoveToNextFrame(&info), "one frame");
    PerformanceInfo_Destruct(&info);

    wire::PerformanceFrameHeader first{};
    first.magic = wire::kPerformanceMagic;
    first.entry_count = 1;
    first.next_offset = sizeof first;
    std::array<uint8_t, 2 * sizeof first + wire::kPerformanceEntrySize> sequential{};
    std::memcpy(sequential.data(), &first, sizeof first);
    CHECK(!PerformanceInfo_SetBuffer(&info, sequential.data(), sequential.size()), "a next frame cannot overlap the entries");
    first.next_offset = sizeof first + wire::kPerformanceEntrySize;
    std::memcpy(sequential.data(), &first, sizeof first);
    CHECK(!PerformanceInfo_SetBuffer(&info, sequential.data(), sizeof first), "truncated performance payload");
    CHECK(PerformanceInfo_SetBuffer(&info, sequential.data(), sequential.size()) &&
              PerformanceInfo_GetEntries(&info, &count) == sequential.data() + sizeof first && count == 1,
          "a complete performance entry is readable");
    CHECK(!PerformanceInfo_MoveToNextFrame(&info) && PerformanceInfo_GetEntries(&info, &count) && count == 1,
          "a damaged next frame leaves the current cursor readable");
    wire::PerformanceFrameHeader second{};
    second.magic = wire::kPerformanceMagic;
    second.total_processing_time = 7;
    std::memcpy(sequential.data() + first.next_offset, &second, sizeof second);
    CHECK(PerformanceInfo_MoveToNextFrame(&info) && PerformanceInfo_GetTotalProcessingTime(&info) == 7 &&
              !PerformanceInfo_GetEntries(&info, nullptr),
          "next frame is loaded with its own entries and processing time");
}

// A clock for the pump that moves only when the test moves it or a wait ends: timings exact under any load.
struct TestClock : FramePump::Clock {
    std::chrono::steady_clock::time_point t{std::chrono::seconds(1000)};
    std::chrono::steady_clock::time_point now() override { return t; }
    void sleep_until(std::chrono::steady_clock::time_point until) override { t = std::max(t, until); }
};

void test_pump() {
    size_t frames_out = 0;
    int peak = 0, done = 0, calls = 0;
    unsigned expected_rate = 48000;
    std::atomic<int> frames_done{0};  // done, for reading while the pump's thread runs
    FramePump pump(
        [&](const int16_t* pcm, size_t frames, int channels, unsigned rate) {
            calls++;
            frames_out += frames;
            for (size_t k = 0; k < frames * size_t(channels); k++) peak = std::max(peak, int(pcm[k]));
            CHECK(rate == expected_rate && channels == 2, "format %u %d", rate, channels);
        },
        [&](Renderer&) { done++, frames_done++; });
    pump.attach();
    {
        Fixture f;
        auto pcm = constant_pcm(4800, {1234});
        VoiceType v{};
        AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
        SetVoiceDestination(&f.config, &v, &f.final_mix);
        SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
        WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800);
        AppendWaveBuffer(&v, &b);
        SetVoicePlayState(&v, PlayState_Start);
        f.update();
        CHECK(pump.tick(false) == 1 && pump.tick(false) == 1, "two frames");
        CHECK(frames_out == 480 && done == 2 && peak == 1234, "out %zu done %d peak %d", frames_out, done, peak);
        // Paced: 20 frames take about 100 ms of the pump's time. Timed on the test's clock (started at the steady
        // clock's now, so the pump's next frame stays near now when the steady clock is back): on the steady clock a
        // stall of this thread (a computer busy with builds) pushed it past the bound.
        TestClock paced;
        paced.t = std::chrono::steady_clock::now();
        pump.set_clock(&paced);
        const auto t0 = paced.now();
        for (int i = 0; i < 20; i++) pump.tick(true);
        const double ms = std::chrono::duration<double, std::milli>(paced.now() - t0).count();
        pump.set_clock(nullptr);
        CHECK(ms > 80 && ms < 400, "20 frames in %.1f ms", ms);
        StopAudioRenderer(f.handle);
        CHECK(pump.tick(false) == 0, "a stopped renderer is not rendered");
        // Its own thread.
        StartAudioRenderer(f.handle);
        const int before = done;
        const int before_seen = frames_done.load();
        pump.start();
        // At least 60 ms, then until it has rendered five frames (about 27 ms' worth) or 30 s have passed: a fixed
        // 60 ms failed when other builds kept the pump's thread from a core.
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
             frames_done.load() - before_seen < 5 && std::chrono::steady_clock::now() < until;)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        pump.stop();
        CHECK(done - before >= 5, "thread rendered %d frames", done - before);
    }
    CHECK(pump.tick(false) == 0, "closed renderers are gone");
    // Manual execution: frames on the caller's thread, straight to the output.
    {
        AudioRendererParameter p;
        InitializeAudioRendererParameter(&p);
        p.execution_mode = 1;
        p.sample_rate = 32000;
        p.sample_count = 160;
        AudioRendererHandle h{};
        CHECK(OpenAudioRenderer(&h, p, nullptr, 0) == 0, "open manual");
        StartAudioRenderer(h);
        const int before = calls;
        CHECK(pump.tick(false) == 0, "manual renderers are not pumped");
        expected_rate = 32000;
        CHECK(ExecuteAudioRendererRendering(h) == 0 && calls == before + 1, "executed");
        {
            expected_rate = 48000;
            Fixture automatic;
            CHECK(pump.tick(false) == 1 && calls == before + 2,
                  "a manual renderer cannot set the frame format for automatic renderers");
        }
        CloseAudioRenderer(h);
    }
    // Both supported rates use the same five millisecond frame duration.
    {
        auto quiet = constant_pcm(640, {700});
        auto loud = constant_pcm(960, {1100});
        Fixture slower(2, 8, 32000);
        Fixture faster;
        const auto play = [](Fixture& f, const std::vector<int16_t>& pcm) {
            VoiceType v{};
            AcquireVoiceSlot(&f.config, &v, f.param.sample_rate, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
            SetVoiceDestination(&f.config, &v, &f.final_mix);
            SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
            const WaveBuffer b = wave(pcm.data(), pcm.size() * 2, int(pcm.size()));
            AppendWaveBuffer(&v, &b);
            SetVoicePlayState(&v, PlayState_Start);
            f.update();
        };
        play(slower, quiet);
        play(faster, loud);
        {
            FramePump second(nullptr, nullptr);
            second.attach();
            CHECK(second.tick(false) == 0, "another pump cannot take over the active listener");
        }
        expected_rate = 48000;
        const size_t before_frames = frames_out;
        const int before_done = done;
        peak = 0;
        const int rendered = pump.tick(false);
        CHECK(rendered == 2 && done == before_done + 2 && frames_out == before_frames + 240 && peak > 1700 && peak <= 1800,
              "32 and 48 kHz renderers mixed: %d rendered, %d events, %zu samples, peak %d",
              rendered, done - before_done, frames_out - before_frames, peak);
        peak = 0;
        CHECK(pump.tick(false) == 2 && peak == 1800, "both rates retain their amplitudes after the initial gain ramp");
        StopAudioRenderer(faster.handle);
        expected_rate = 32000;
        peak = 0;
        CHECK(pump.tick(false) == 1 && done == before_done + 5 && frames_out == before_frames + 640 && peak == 700,
              "when the 48 kHz renderer stops, the 32 kHz renderer keeps playing at its own rate");
    }
}

// Held up past kResync, the pump gives the missed frames up, renders the lead at once (the output has run dry), then
// goes on at the frame rate; a shorter hold-up is made up in full. A priority scope is harmless where refused.
void test_pump_resync() {
    int calls = 0;
    TestClock clock;
    FramePump pump([&](const int16_t*, size_t, int, unsigned) { calls++; }, nullptr);
    pump.set_clock(&clock);
    pump.attach();
    Fixture f;
    f.update();
    // How many frames come at once (without waiting for their time) after the pump was held for `ms`.
    auto burst_after = [&](int ms) {
        pump.tick(true);
        clock.t += std::chrono::milliseconds(ms);
        int quick = 0;
        for (int i = 0; i < 60; i++) {
            const auto t0 = clock.t;
            pump.tick(true);
            if (clock.t != t0) break;
            quick++;
        }
        return quick;
    };
    // 60 ms: the twelve frames due by then, at once.
    const int short_hold = burst_after(60);
    CHECK(short_hold == 12, "a 60 ms hold-up made up: %d frames at once", short_hold);
    pump.take_stats();
    // 250 ms, past kResync: the frames from 40 ms back (the lead) to now, nine.
    const int long_hold = burst_after(250);
    CHECK(long_hold == 9, "past kResync: the 40 ms lead at once, %d frames", long_hold);
    const FramePump::Stats st = pump.take_stats();
    CHECK(st.resyncs == 1 && st.late_us_max >= 200000.0, "resyncs %llu, late by %.0f us",
          static_cast<unsigned long long>(st.resyncs), st.late_us_max);
    pump.set_lead(std::chrono::milliseconds(0));
    const int no_lead = burst_after(250);
    CHECK(no_lead == 1, "no lead: %d frames at once", no_lead);
    CHECK(calls > 0, "rendered");

    // The game half a percent fast with its display: ten minutes hold that many more frames, and as ever once it is over.
    pump.tick(true);
    const auto frames_in_ten_minutes = [&] {
        const auto end = clock.t + std::chrono::minutes(10);
        const int before = calls;
        while (clock.t < end) pump.tick(true);
        return calls - before;
    };
    pump.set_speed(1.005);
    const int fast = frames_in_ten_minutes();
    CHECK(std::abs(fast - 120600) <= 1, "0.5 %% fast: %d frames in ten minutes", fast);
    pump.set_speed(1.0);
    const int own = frames_in_ten_minutes();
    CHECK(std::abs(own - 120000) <= 1, "at its own speed: %d frames in ten minutes", own);

    pump.take_stats();
    pump.set_lead(std::chrono::milliseconds(40));
    pump.set_paused(true);
    const int before_pause = calls;
    clock.t += std::chrono::seconds(1);
    CHECK(pump.tick(false) == 0 && calls == before_pause, "no automatic audio frames are rendered while paused");
    pump.start();
    pump.stop();
    CHECK(calls == before_pause, "a paused audio worker stops without rendering");
    pump.set_paused(false);
    const auto resumed_at = clock.t;
    CHECK(pump.tick(true) == 1 && calls == before_pause + 1 && clock.t == resumed_at, "audio restarts immediately");
    CHECK(pump.tick(true) == 1 && clock.t == resumed_at + std::chrono::milliseconds(5),
          "audio resumes on its normal cadence without rendering the pause");
    CHECK(pump.take_stats().resyncs == 0, "the mixer does not treat a pause as an underrun");
    {
        const AudioPriorityScope boost;  // raised (or refused) and put back without harm
    }
}

// A voice whose queue runs dry mid-stream counts as starved; one that reaches its end of stream does not.
void test_starved() {
    Fixture f;
    auto pcm = constant_pcm(300, {1000});
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "voice");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 300);
    AppendWaveBuffer(&v, &b);
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.renderer().take_stats();
    f.frame();  // 240 of 300
    CHECK(f.renderer().take_stats().starved == 0, "a full frame");
    f.frame();  // 60, then nothing queued
    CHECK(f.renderer().take_stats().starved == 1, "ran dry");
    // The end of a stream is no gap.
    f.update();
    while (GetReleasedWaveBuffer(&v)) {}
    WaveBuffer e = wave(pcm.data(), pcm.size() * 2, 100, true);
    AppendWaveBuffer(&v, &e);
    f.update();
    f.frame();
    CHECK(f.renderer().take_stats().starved == 0, "end of stream");
}

// The largest step from one sample to the next on the left channel over `frames` frames, from `last` on.
int largest_step(Fixture& f, int frames, int& last) {
    int step = 0;
    for (int n = 0; n < frames; n++) {
        f.frame();
        for (int k = 0; k < 240; k++) step = std::max(step, std::abs(f.at(k, 0) - last)), last = f.at(k, 0);
    }
    return step;
}

// What the game does to a voice in the middle of its wave is heard as that, not as a click: a pause and its end, a
// queue run dry and filled again, a filter switched on and off.
void test_joins() {
    for (const int rate : {48000, 32000}) {
        auto pcm = constant_pcm(4800, {10000});
        const auto start = [&](Fixture& f, VoiceType& v, WaveBuffer& b) {
            AcquireVoiceSlot(&f.config, &v, rate, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
            SetVoiceDestination(&f.config, &v, &f.final_mix);
            SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
            AppendWaveBuffer(&v, &b);
            SetVoicePlayState(&v, PlayState_Start);
            f.update();
            for (int k = 0; k < 3; k++) f.frame();
        };
        {
            Fixture f;
            VoiceType v{};
            WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800, false, true);
            start(f, v, b);
            int last = f.at(239, 0);
            CHECK(last == 10000, "playing: %d", last);
            SetVoicePlayState(&v, PlayState_Pause);
            f.update();
            const int out = largest_step(f, 3, last);
            CHECK(last == 0, "paused: %d", last);
            SetVoicePlayState(&v, PlayState_Start);
            f.update();
            const int in = largest_step(f, 3, last);
            CHECK(out < 600 && in < 600 && last == 10000, "pause and resume: steps %d and %d, then %d", out, in, last);
        }
        {
            Fixture f;
            VoiceType v{};
            WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 1000), late = wave(pcm.data(), pcm.size() * 2, 4800, false, true);
            start(f, v, b);
            int last = f.at(239, 0);
            f.renderer().take_stats();
            const int out = largest_step(f, 6, last);
            CHECK(last == 0 && f.renderer().take_stats().starved >= 1, "the queue ran dry: %d", last);
            AppendWaveBuffer(&v, &late);
            f.update();
            const int in = largest_step(f, 4, last);
            CHECK(out < 1200 && in < 1200 && last == 10000, "a gap at %d Hz: steps %d and %d, then %d", rate, out, in, last);
        }
        {
            Fixture f;
            VoiceType v{};
            WaveBuffer b = wave(pcm.data(), pcm.size() * 2, 4800, false, true);
            start(f, v, b);
            int last = f.at(239, 0);
            // y = x/64 + 63/64 y1: a level of 1, from rest a hundred samples to get there.
            BiquadFilterParameter low{true, 0, {256, 0, 0}, {16128, 0}};
            SetVoiceBiquadFilterParameter(&v, 0, low);
            f.update();
            const int on = largest_step(f, 8, last);
            CHECK(near(last, 10000, 3), "filtered: %d", last);
            low.enable = false;
            SetVoiceBiquadFilterParameter(&v, 0, low);
            f.update();
            const int off = largest_step(f, 3, last);
            CHECK(on < 300 && off < 300 && last == 10000, "a filter on and off: steps %d and %d, then %d", on, off, last);
        }
    }
}

// A stream marked block by block (every buffer an end of stream, as the game's streams are) plays without a gap: the
// next buffer starts in the same frame, the played count starts again at each, and only the last one ends the sound.
void test_stream_blocks() {
    Fixture f;
    auto pcm = constant_pcm(300, {1000});
    VoiceType v{};
    CHECK(AcquireVoiceSlot(&f.config, &v, 48000, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0), "voice");
    SetVoiceDestination(&f.config, &v, &f.final_mix);
    SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
    WaveBuffer b1 = wave(pcm.data(), pcm.size() * 2, 300, true), b2 = wave(pcm.data(), pcm.size() * 2, 300, true);
    AppendWaveBuffer(&v, &b1);
    AppendWaveBuffer(&v, &b2);
    SetVoicePlayState(&v, PlayState_Start);
    f.update();
    f.frame();  // ramps in; samples 0..239 of the first block
    f.frame();  // 60 of the first, 180 of the second
    int low = 32767;
    for (int k = 0; k < 240; k++) low = std::min(low, int(f.at(k, 0)));
    CHECK(low == 1000, "no gap between the blocks: lowest %d", low);
    CHECK(f.renderer().take_stats().starved == 0, "not starved");
    f.update();
    CHECK(GetReleasedWaveBuffer(&v) == &b1 && GetVoicePlayedSampleCount(&v) == 180, "first block back, count %lld",
          static_cast<long long>(GetVoicePlayedSampleCount(&v)));
    f.frame();  // the last 120 samples, then silence
    CHECK(f.at(100, 0) == 1000 && f.at(239, 0) == 0, "the last block ends the sound: %d %d", f.at(100, 0), f.at(239, 0));
}

// TOAD_AUDIO_CAPTURE's writer: the header and the samples, little-endian.
void test_wav() {
    const auto name = std::filesystem::path(u8"toad_audio_日本_");
    auto path = std::filesystem::temp_directory_path() / name;
    path += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav";
    {
        WavWriter w;
        const bool opened = w.open(path, 48000, 2);
        CHECK(opened, "open native WAV output");
        if (!opened) return;
        const int16_t pcm[] = {1, -2, 300, -32768, 32767, 0};
        CHECK(w.write(pcm, 2), "write two complete frames");
        CHECK(!w.open(path, 0, 2) && w.is_open() && w.rate() == 48000, "invalid format preserves an active recording");
        CHECK(!w.open(path / "nested.wav", 44100, 1) && w.is_open() && w.channels() == 2,
              "a failed open of another file keeps the active recording");
        CHECK(!w.open(path.parent_path(), 44100, 1) && w.is_open(), "a directory is refused before changing recordings");
        CHECK(!w.write(nullptr, 1) && w.is_open(), "invalid samples preserve the recording");
        CHECK(w.write(pcm + 4, 1), "write the last frame");
        CHECK(w.frames() == 3, "frames %llu", static_cast<unsigned long long>(w.frames()));
        CHECK(w.close() && w.close() && !w.write(pcm, 1), "close flushes the WAV and can be repeated");
    }
    WavWriter invalid;
    CHECK(!invalid.open(path, 48000, 32768), "block width fits its 16-bit field");
    CHECK(!invalid.open(path, UINT32_MAX, 2), "byte rate fits its 32-bit field");
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    std::filesystem::remove(path);
    auto u32 = [&](size_t at) { return uint32_t(b[at]) | uint32_t(b[at + 1]) << 8 | uint32_t(b[at + 2]) << 16 | uint32_t(b[at + 3]) << 24; };
    auto u16 = [&](size_t at) { return uint16_t(b[at] | b[at + 1] << 8); };
    CHECK(b.size() == 44 + 12, "size %zu", b.size());
    if (b.size() != 44 + 12) return;
    CHECK(std::memcmp(b.data(), "RIFF", 4) == 0 && std::memcmp(b.data() + 8, "WAVEfmt ", 8) == 0, "magic");
    CHECK(u32(4) == 36 + 12 && u32(16) == 16 && u16(20) == 1 && u16(22) == 2, "riff/fmt");
    CHECK(u32(24) == 48000 && u32(28) == 48000 * 4 && u16(32) == 4 && u16(34) == 16, "rate/block");
    CHECK(std::memcmp(b.data() + 36, "data", 4) == 0 && u32(40) == 12, "data size %u", u32(40));
    CHECK(int16_t(u16(44)) == 1 && int16_t(u16(46)) == -2 && int16_t(u16(50)) == -32768 && int16_t(u16(52)) == 32767,
          "samples");
    {
        WavWriter w;
        const int16_t pcm[] = {1, 2};
        CHECK(w.open(path, 48000, 1), "open the first recording");
        w.write(pcm, 2);
        CHECK(w.open(path, 44100, 1) && w.frames() == 0, "reopening the same WAV starts a new recording");
        w.write(pcm, 1);
    }
    CHECK(std::filesystem::file_size(path) == 46, "the replacement header and samples use the new recording's length");
    std::filesystem::remove(path);
}

// The capture's own thread: a disk that stands still holds up only that thread; what the queue can't take is silence of
// the same length in the file and told; and a replay's frames, which wait, are all there.
std::vector<std::string> g_said;
std::mutex g_said_lock;
std::atomic<bool> g_disk_stuck{false};
void test_wav_recorder() {
    auto path = std::filesystem::temp_directory_path() /
                ("toad_audio_recorder_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    const WavRecorder::Say say = [](const char* line) {
        std::lock_guard lk(g_said_lock);
        g_said.emplace_back(line);
    };
    const auto stuck = [] {
        while (g_disk_stuck.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    const auto samples = [&] {
        std::ifstream f(path, std::ios::binary);
        std::vector<char> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::vector<int16_t> s(b.size() > 44 ? (b.size() - 44) / 2 : 0);
        if (!s.empty()) std::memcpy(s.data(), b.data() + 44, s.size() * 2);
        return s;
    };
    std::vector<int16_t> frame(240 * 2);
    int16_t next = 0;
    const auto fill = [&] {
        for (int k = 0; k < 240; k++) frame[size_t(2 * k)] = frame[size_t(2 * k + 1)] = next = int16_t(next % 30000 + 1);
    };
    {   // A tenth of a second of queue, the disk stuck for a second of sound.
        WavRecorder r(say);
        r.set_write_hook(stuck);
        g_disk_stuck = true;
        CHECK(r.start(path, 48000, 2, 0.1) && !r.start(path, 48000, 2), "one recording at a time");
        const auto before = std::chrono::steady_clock::now();
        for (int n = 0; n < 200; n++) fill(), r.push(frame.data(), 240);
        const auto took = std::chrono::steady_clock::now() - before;
        CHECK(took < std::chrono::seconds(10), "pushing doesn't wait for the disk");
        CHECK(r.left_out() > 30000 && r.left_out() < 48000, "left out: %llu", static_cast<unsigned long long>(r.left_out()));
        g_disk_stuck = false;
        while (r.running() && samples().empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(!r.finish() && !r.running() && !r.finish(), "an incomplete recording says so");
        const auto s = samples();
        CHECK(s.size() == 48000 * 2, "the file has the sound's length: %zu", s.size() / 2);
        size_t wrong = 0, silent = 0;
        for (size_t k = 0; k < s.size() / 2; k++) {
            if (s[2 * k] == 0) silent++;
            else if (s[2 * k] != int16_t(k % 30000 + 1)) wrong++;
        }
        CHECK(!wrong && silent == r.left_out(), "every sample at its time: %zu wrong, %zu silent", wrong, silent);
        std::lock_guard lk(g_said_lock);
        CHECK(std::ranges::any_of(g_said, [](const std::string& l) { return l.find("left out") != std::string::npos; }), "told");
    }
    {   // The same with waiting: all of it, in order.
        WavRecorder r(say);
        CHECK(r.start(path, 48000, 2, 0.02), "start");
        next = 0;
        for (int n = 0; n < 200; n++) fill(), r.push(frame.data(), 240, true);
        CHECK(r.finish() && r.left_out() == 0, "complete");
        const auto s = samples();
        bool right = s.size() == 48000 * 2;
        for (size_t k = 0; right && k < s.size() / 2; k++) right = s[2 * k] == int16_t(k % 30000 + 1);
        CHECK(right, "every sample there: %zu frames", s.size() / 2);
    }
    {   // Switching to waiting while the writer still has a gap to record.
        static std::atomic<unsigned> writes_taken{0}, writes_allowed{0};
        writes_taken = 0;
        writes_allowed = 0;
        WavRecorder r(say);
        r.set_write_hook([] {
            const unsigned batch = ++writes_taken;
            while (writes_allowed < batch) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });
        const auto wait_for_write = [](unsigned batch) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (writes_taken < batch && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return writes_taken >= batch;
        };
        const int16_t first[] = {1, 2, 3, 4}, queued[] = {5, 6, 7, 8, 9, 10, 11, 12};
        const int16_t gap[] = {13, 14}, remaining[] = {15, 16};
        CHECK(r.start(path, 8, 1, 1.0), "start a recorder with a queue of eight samples");
        r.push(first, 4);
        CHECK(wait_for_write(1), "pause the first write with an empty queue");
        r.push(queued, 8);
        r.push(gap, 2);
        CHECK(r.left_out() == 2, "a full queue drops the two nonblocking samples");
        writes_allowed = 1;
        CHECK(wait_for_write(2), "the next write leaves room in the queue before the gap");

        std::promise<void> started;
        auto started_future = started.get_future();
        auto push = std::async(std::launch::async, [&] { started.set_value(); r.push(remaining, 2, true); });
        started_future.wait();
        CHECK(push.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout,
              "a blocking write waits for the earlier gap even when there is room in the queue");
        writes_allowed = std::numeric_limits<unsigned>::max();
        const bool resumed = push.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
        CHECK(resumed, "the blocking producer resumes after the gap clears");
        if (!resumed) r.finish();
        push.get();
        CHECK(!r.finish() && r.left_out() == 2, "only the original nonblocking samples are lost");
        CHECK(samples() == std::vector<int16_t>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0, 0, 15, 16}),
              "the blocking samples are written after silence for the original gap");
    }
    {   // No such folder: said, and a waiting push isn't left hanging.
        WavRecorder r(say);
        CHECK(r.start(path / "missing" / "x.wav", 48000, 2, 0.02), "start");
        for (int n = 0; n < 50; n++) r.push(frame.data(), 240, true);
        CHECK(!r.finish(), "nothing written");
    }
    {   // Invalid capture formats never replace the result of a recording.
        WavRecorder r(say);
        const std::vector<int16_t> previous{11, -12};
        CHECK(r.start(path, 48000, 1, 0.01), "start a valid recording before an invalid request");
        r.push(previous.data(), previous.size(), true);
        CHECK(r.finish() && samples() == previous, "the first recording is complete");

        const auto reject = [&](unsigned rate, int channels, const char* reason) {
            CHECK(!r.start(path, rate, channels, 1e-9), "%s", reason);
            CHECK(r.finish() && !r.running() && r.left_out() == 0 && samples() == previous,
                  "the rejected format preserves the previous recording and its status");
        };
        reject(48000, 32768, "the recorder rejects a block size that cannot fit the WAV header");
        reject(UINT32_MAX, 2, "the recorder rejects a byte rate that cannot fit the WAV header");

        const std::vector<int16_t> replacement{25, -25};
        CHECK(r.start(path, 44100, 2, 0.01), "the recorder can start again with a valid format");
        r.push(replacement.data(), 1, true);
        CHECK(r.finish() && samples() == replacement, "the next valid recording replaces the earlier one");
    }
    std::filesystem::remove(path);
}

// A paced pump (a replay): frames up to the guest's time only, each after the client's update of the one before,
// and the host's clock while the guest's time stands still.
void test_paced_pump() {
    {
        TestClock clock;
        FramePump idle(nullptr, nullptr);
        idle.set_clock(&clock);
        idle.set_pace([] { return 1.0; });
        CHECK(idle.tick(true) == 0 && idle.take_stats().paced == 0, "idle audio does not use guest-paced samples");
    }
    {
        TestClock clock;
        double elapsed = 0.005;
        FramePump switching(nullptr, nullptr);
        switching.set_clock(&clock);
        switching.set_pace([&] { return elapsed; });
        switching.attach();
        {
            Fixture at_48k;
            CHECK(switching.tick(true) == 1, "a 48 kHz frame uses five milliseconds of guest time");
        }
        elapsed += 0.005;
        {
            Fixture at_32k(2, 8, 32000);
            CHECK(switching.tick(true) == 1, "a 32 kHz frame uses the next five milliseconds of guest time");
        }
        const auto stats = switching.take_stats();
        CHECK(stats.paced == 2 && stats.stalled == 0, "guest audio stays paced when the sample rate changes");
    }
    int done = 0;
    FramePump pump([](const int16_t*, size_t, int, unsigned) {}, [&](Renderer&) { done++; });
    pump.attach();
    Fixture f;
    std::atomic<double> guest{0.0};
    // A long stall limit first: the host's timers can be coarse, and the guest must be waited for here.
    pump.set_pace([&] { return guest.load(); }, std::chrono::milliseconds(2000));
    f.update();
    // 1/60 s of guest time is 800 samples: three whole 240-sample frames.
    guest = 1.0 / 60.0;
    for (int i = 0; i < 3; i++) {
        CHECK(pump.tick(true) == 1, "paced frame %d", i);
        f.update();  // the client answers each frame
    }
    FramePump::Stats s = pump.take_stats();
    CHECK(s.paced == 3 && s.stalled == 0 && s.late_updates == 0 && s.frames == 3, "paced %llu stalled %llu late %llu",
          static_cast<unsigned long long>(s.paced), static_cast<unsigned long long>(s.stalled),
          static_cast<unsigned long long>(s.late_updates));
    // The fourth needs more guest time: it waits for it; the guest moves on from another thread.
    std::thread mover([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        guest = 2.0 / 60.0;
    });
    CHECK(pump.tick(true) == 1, "frame after the guest moved");
    mover.join();
    s = pump.take_stats();
    CHECK(s.paced == 1 && s.stalled == 0 && s.late_updates == 0, "waited for the guest");
    // No update since: the next frame waits kUpdateWait and goes on (late).
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(pump.tick(true) == 1, "late frame");
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    s = pump.take_stats();
    CHECK(s.late_updates == 1 && ms >= 15, "late %llu after %.1f ms", static_cast<unsigned long long>(s.late_updates), ms);
    // The guest's time stands still: past the stall limit, the host's clock paces the frames (not guest time).
    pump.set_pace([&] { return guest.load(); }, FramePump::kPaceStall);
    f.update();
    const int before = done;
    for (int i = 0; i < 6; i++) {
        pump.tick(true);
        f.update();
    }
    s = pump.take_stats();
    CHECK(done - before == 6 && s.stalled + s.paced == 6 && s.stalled >= 4, "stalled %llu paced %llu",
          static_cast<unsigned long long>(s.stalled), static_cast<unsigned long long>(s.paced));
    CHECK(s.render_us >= 0 && s.render_us_max >= 0 && s.frames == 6, "render time");
    pump.set_pace(nullptr);
}

// Hurried (a game thread waits for its sound thread): frames come as soon as the client has answered the one before,
// up to kHurryAhead ahead of their time or of the guest's; unanswered, a frame keeps its time; the clock keeps its count.
void test_pump_lifecycle() {
    using namespace std::chrono;
    {
        TestClock clock;
        clock.t = steady_clock::time_point{};
        FramePump pump(nullptr, nullptr);
        pump.set_clock(&clock);
        pump.set_pace([&] {
            return clock.t.time_since_epoch() < milliseconds(100) ? std::numeric_limits<double>::quiet_NaN() : 1.0;
        }, milliseconds(5));
        pump.attach();
        Fixture f;
        f.update();
        CHECK(pump.tick(true) == 1 && pump.take_stats().stalled == 1 && clock.t.time_since_epoch() < milliseconds(20),
              "invalid guest time falls back to the host clock instead of postponing playback indefinitely");
    }

    FramePump pump(nullptr, nullptr);
    const auto restart = [&] {
        for (int i = 0; i < 20; ++i) {
            pump.start();
            std::this_thread::yield();
            pump.stop();
        }
    };
    std::thread first(restart), second(restart);
    first.join();
    second.join();
    pump.start();
    pump.stop();

    struct BlockingListener : RendererListener {
        std::promise<void> in_callback;
        std::promise<void> release;
        void opened(Renderer&, bool) override {
            in_callback.set_value();
            release.get_future().wait();
        }
        void closing(Renderer&) override {}
        void rendered(Renderer&, const int16_t*, size_t, int) override {}
    } listener;
    set_renderer_listener(&listener);
    AudioRendererParameter p;
    InitializeAudioRendererParameter(&p);
    p.mix_buffer_count = 2;
    p.voice_count = p.sink_count = 1;
    AudioRendererHandle handle{};
    auto open = std::async(std::launch::async, [&] { return OpenAudioRenderer(&handle, p, nullptr, 0); });
    auto inside = listener.in_callback.get_future();
    const bool opened = inside.wait_for(seconds(3)) == std::future_status::ready;
    CHECK(opened, "renderer entered the opening callback");
    if (opened) {
        std::promise<void> removing;
        auto remove = std::async(std::launch::async, [&] {
            removing.set_value();
            return replace_renderer_listener(&listener, nullptr);
        });
        removing.get_future().wait();
        CHECK(remove.wait_for(milliseconds(20)) == std::future_status::timeout, "listener removal waits for callbacks");
        listener.release.set_value();
        CHECK(remove.get(), "remove the listener when its callback exits");
    } else {
        listener.release.set_value();
        set_renderer_listener(nullptr);
    }
    CHECK(open.get() == 0, "renderer opens while its listener is removed");
    CloseAudioRenderer(handle);
    CloseAudioRenderer(handle);
}

void test_pump_hurry() {
    using ms = std::chrono::milliseconds;
    using us = std::chrono::microseconds;
    static_assert(FramePump::nap_length(us(100), true) == us(0) && FramePump::nap_length(us(100), false) == us(250), "only coarse timers yield");
    static_assert(FramePump::nap_length(ms(2), true) == ms(1) && FramePump::nap_length(ms(2), false) == ms(1), "a longer wait sleeps everywhere");
    TestClock clock;
    FramePump pump([](const int16_t*, size_t, int, unsigned) {}, nullptr);
    pump.set_clock(&clock);
    pump.attach();
    Fixture f;
    f.update();
    const auto start = clock.t;
    auto at = [&] { return std::chrono::duration_cast<ms>(clock.t - start).count(); };
    // A frame, the client answering it when `answer`; returns the time it came (ms from the start).
    auto frame = [&](bool answer) {
        pump.tick(true);
        if (answer) f.update();
        return at();
    };
    frame(true);  // the clock starts: frame k (from 1) is due k * 5 ms on
    pump.take_stats();
    pump.hurry_begin();
    // Due within kHurryAhead (20 ms): the next four at once.
    for (int k = 1; k <= 4; k++) CHECK(frame(true) == 0, "hurried frame %d at %lld ms", k, static_cast<long long>(at()));
    FramePump::Stats s = pump.take_stats();
    CHECK(s.hurried == 4, "hurried %llu", static_cast<unsigned long long>(s.hurried));
    // Due at 25 ms: no more than kHurryAhead early, at 5. Not answered, so the next keeps its time: 30.
    CHECK(frame(false) == 5, "the fifth at %lld ms", static_cast<long long>(at()));
    CHECK(frame(true) == 30, "an unanswered frame keeps its time: %lld ms", static_cast<long long>(at()));
    pump.hurry_end();
    // Back at the rate: 35, 40.
    CHECK(frame(true) == 35 && frame(true) == 40, "after the hurry, at %lld ms", static_cast<long long>(at()));
    // A pulse hurries the next frame (due at 45), and lasts kHurryPulse.
    pump.hurry_pulse();
    CHECK(frame(true) == 40, "a pulse: at %lld ms", static_cast<long long>(at()));

    // Paced (a replay): up to kHurryAhead past the guest's time, then the guest's time again.
    pump.set_pace([] { return 1.0 / 60.0; }, std::chrono::milliseconds(2000));  // 800 samples: three frames
    f.update();
    pump.take_stats();
    pump.hurry_begin();
    const auto before = clock.t;
    for (int k = 0; k < 7; k++) frame(true);  // three by the guest's time, four (960 samples) hurried
    s = pump.take_stats();
    CHECK(clock.t == before && s.hurried == 4 && s.paced == 7, "paced and hurried: hurried %llu paced %llu",
          static_cast<unsigned long long>(s.hurried), static_cast<unsigned long long>(s.paced));
    pump.hurry_end();
    pump.set_pace(nullptr);
}

// A slow tone (each buffer one swell from nothing and back) through anything a game may do to its voice, its mixes and the
// device's volume, in random order and several at once: every sample stays near the one before it.
void test_random_changes() {
    std::mt19937 random(20261225);
    const auto below = [&](unsigned n) { return unsigned(random() % n); };
    const auto level = [&] { return float(below(11)) / 10.0f; };
    int most = 0;
    std::string worst;
    for (int run = 0; run < 24; run++) {
        const int rate = run % 3 ? 48000 : 32000;
        std::vector<int16_t> swells[4];
        for (int n = 0; n < 4; n++)
            for (int k = 0, length = 1000 + 1200 * n; k < length; k++)
                swells[n].push_back(int16_t(4000 - 4000 * std::cos(6.283185 * k / length)));
        Fixture f;
        SubMixType mixes[2]{};
        for (SubMixType& m : mixes) {
            AcquireSubMix(&f.config, &m, 48000, 1);
            SetSubMixDestination(&f.config, &m, &f.final_mix);
            SetSubMixMixVolume(&m, &f.final_mix, 1.0f, 0, 0);
        }
        VoiceType v{};
        std::vector<WaveBuffer> buffers(4096);  // (the renderer keeps their addresses)
        size_t used = 0;
        bool held = false, on = false;
        const auto acquire = [&] {
            v = {};
            held = AcquireVoiceSlot(&f.config, &v, rate, 1, int(wire::SampleFormat::PcmInt16), 0, nullptr, 0);
            SetVoiceDestination(&f.config, &v, &f.final_mix);
            SetVoiceMixVolume(&v, &f.final_mix, 1.0f, 0, 0);
            for (SubMixType& m : mixes) SetVoiceMixVolume(&v, &m, 1.0f, 0, 0);
            on = false;
        };
        acquire();
        int last = 0;
        std::string did;
        for (int step = 0; step < 400; step++) {
            for (unsigned n = below(3); n; n--) {
                const unsigned what = below(11);
                did += char('a' + what);
                if (!held && what != 0) continue;
                switch (what) {
                case 0: if (held) ReleaseVoiceSlot(&f.config, &v), held = false; else acquire(); break;
                case 1: SetVoicePlayState(&v, PlayState_Start); break;
                case 2: SetVoicePlayState(&v, below(2) ? PlayState_Pause : PlayState_Stop); break;
                case 3: case 4: {
                    if (used == buffers.size()) break;
                    WaveBuffer& b = buffers[used++];
                    const auto& pcm = swells[below(4)];
                    b = wave(pcm.data(), pcm.size() * 2, int(pcm.size()), below(4) == 0);
                    AppendWaveBuffer(&v, &b);
                    break;
                }
                case 5: SetVoicePitch(&v, 0.5f + 2 * level()); break;
                case 6: SetVoiceVolume(&v, level()); break;
                case 7: {
                    on = !on;
                    SetVoiceBiquadFilterParameter(&v, 0, BiquadFilterParameter{on, 0, {256, 0, 0}, {16128, 0}});
                    break;
                }
                case 8: below(3) ? SetVoiceDestination(&f.config, &v, &mixes[below(2)]) : SetVoiceDestination(&f.config, &v, &f.final_mix); break;
                case 9: SetSubMixVolume(&mixes[below(2)], level()); break;
                case 10: f.renderer().set_device_volume(level()); break;
                }
            }
            did += '|';
            f.update();
            const int was = last, now = largest_step(f, 1, last);
            if (now > most) most = now, worst = did.substr(did.size() - std::min<size_t>(did.size(), 60)) + " from " + std::to_string(was);
        }
    }
    printf("the largest step of a tone of 8000 through random changes: %d (after %s)\n", most, worst.c_str());
    CHECK(most < 500, "a click of %d after %s", most, worst.c_str());
}

struct Test {
    const char* name;
    void (*fn)();
};
const Test kTests[] = {
    {"adpcm", test_adpcm},
    {"pcm_formats", test_pcm_formats},
    {"resample", test_resample},
    {"wire_layout", test_wire_layout},
    {"update_roundtrip", test_update_roundtrip},
    {"random_queues", test_random_queues},
    {"voice_lifecycle", test_voice_lifecycle},
    {"ends", test_ends},
    {"mix_levels", test_mix_levels},
    {"submix", test_submix},
    {"downmix", test_downmix},
    {"device_output", test_device_output},
    {"biquad", test_biquad},
    {"aux_rings", test_aux_rings},
    {"circular_sink", test_circular_sink},
    {"memory_pools", test_memory_pools},
    {"performance", test_performance},
    {"pump", test_pump},
    {"pump_resync", test_pump_resync},
    {"starved", test_starved},
    {"stream_blocks", test_stream_blocks},
    {"wav", test_wav},
    {"wav_recorder", test_wav_recorder},
    {"joins", test_joins},
    {"random_changes", test_random_changes},
    {"paced_pump", test_paced_pump},
    {"pump_lifecycle", test_pump_lifecycle},
    {"pump_hurry", test_pump_hurry},
};

}  // namespace

int main(int argc, char** argv) {
    int ran = 0;
    for (const Test& t : kTests) {
        if (argc > 1 && std::string(argv[1]) != t.name) continue;
        const int before = g_failures;
        t.fn();
        std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
        ran++;
    }
    if (!ran) {
        std::printf("no test named %s\n", argc > 1 ? argv[1] : "");
        return 2;
    }
    return g_failures ? 1 : 0;
}
