// The audio renderer's update format: what nn::audio's client hands audren:u in RequestUpdate, and what the
// renderer answers. Layouts follow the public description of the format (switchbrew's audren pages and libnx's
// audren.h) at revision 7, the one SDK 8 speaks. Every struct is checked against its size and the offsets the
// renderer relies on; all fields are little endian, as both the guest and every host are.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nx::audio::wire {

// "REV0" + n in the top byte: 'R' 'E' 'V' '0'+n read as a little-endian word.
constexpr uint32_t revision_magic(int n) { return 0x30564552u + (static_cast<uint32_t>(n) << 24); }
constexpr int revision_number(uint32_t magic) { return static_cast<int>(magic >> 24) - '0'; }
constexpr bool is_revision_magic(uint32_t magic) { return (magic & 0x00FFFFFFu) == 0x00564552u; }
constexpr int kRevision = 7;  // SDK 8.x

constexpr int kMaxChannels = 6;        // per voice and per sink
constexpr int kMaxMixBuffers = 24;     // per mix
constexpr int kWaveBuffers = 4;        // per voice
constexpr int32_t kFinalMixId = 0;
constexpr int32_t kUnusedMixId = 0x7FFFFFFF;
constexpr uint32_t kUnusedSplitterId = 0xFFFFFFFFu;

// The renderer's parameters as the service takes them (AudioRendererParameterInternal).
struct Parameter {
    int32_t sample_rate, sample_count, mix_buffer_count, submix_count, voice_count, sink_count, effect_count,
        performance_frame_count;
    uint8_t voice_drop_enabled, reserved, rendering_device, execution_mode;
    int32_t splitter_count, splitter_destination_count;
    uint32_t external_context_size, revision;
};
static_assert(sizeof(Parameter) == 0x34);

struct UpdateHeader {
    uint32_t revision, behavior, memory_pools, voices, voice_resources, effects, mixes, sinks, performance,
        splitters, render_info;
    uint32_t reserved[4];
    uint32_t total;
};
static_assert(sizeof(UpdateHeader) == 0x40);

struct BehaviorIn {
    uint32_t revision, reserved;
    uint64_t flags;
};
static_assert(sizeof(BehaviorIn) == 0x10);
constexpr uint32_t kBehaviorOutSize = 0xB0;  // error records: none written
constexpr uint32_t kRenderInfoOutSize = 0x10;  // u64 elapsed frames, then padding

enum class PoolState : uint32_t { Invalid, New, RequestDetach, Detached, RequestAttach, Attached, Released };
struct MemoryPoolIn {
    uint64_t address, size;
    PoolState state;
    uint32_t reserved[3];
};
static_assert(sizeof(MemoryPoolIn) == 0x20);
struct MemoryPoolOut {
    PoolState state;
    uint32_t reserved[3];
};
static_assert(sizeof(MemoryPoolOut) == 0x10);

// A voice channel's volumes into each buffer of its destination mix.
struct ChannelResourceIn {
    uint32_t id;
    float mix[kMaxMixBuffers];
    uint8_t in_use;
    uint8_t reserved[11];
};
static_assert(sizeof(ChannelResourceIn) == 0x70);

// Q14 coefficients: y = (b0 x + b1 x1 + b2 x2 + a1 y1 + a2 y2) / 2^14 (the denominators are stored negated).
struct BiquadIn {
    uint8_t enable, reserved;
    int16_t numerator[3], denominator[2];
};
static_assert(sizeof(BiquadIn) == 0xC);

struct WaveBufferIn {
    uint64_t address, size;
    int32_t start, end;  // in sample frames
    uint8_t loop, end_of_stream, sent, reserved;
    int32_t loop_count;  // REV8 and later; -1 forever (with loop set)
    uint64_t context_address, context_size;
    int32_t loop_start, loop_end;
};
static_assert(sizeof(WaveBufferIn) == 0x38);

enum class PlayState : uint8_t { Started, Stopped, Paused };
enum class SampleFormat : uint8_t { Invalid, PcmInt8, PcmInt16, PcmInt24, PcmInt32, PcmFloat, Adpcm };

struct VoiceIn {
    uint32_t id, node_id;
    uint8_t is_new, in_use;
    PlayState play_state;
    SampleFormat sample_format;
    uint32_t sample_rate;
    int32_t priority, sort_order;
    uint32_t channel_count;
    float pitch, volume;
    BiquadIn biquads[2];
    uint32_t wave_buffer_count;
    uint16_t wave_buffer_index, reserved0;
    uint32_t reserved1;
    uint64_t extra_address, extra_size;  // ADPCM: the 16 coefficients
    int32_t mix_id;
    uint32_t splitter_id;
    WaveBufferIn wave_buffers[kWaveBuffers];
    int32_t channel_ids[kMaxChannels];
    uint8_t clear_voice_drop, flush_wave_buffer_count, reserved2[2];
    uint8_t flags, reserved3, src_quality, reserved4[17];
};
static_assert(sizeof(VoiceIn) == 0x170);
static_assert(offsetof(VoiceIn, extra_address) == 0x48 && offsetof(VoiceIn, wave_buffers) == 0x60);
static_assert(offsetof(VoiceIn, channel_ids) == 0x140 && offsetof(VoiceIn, clear_voice_drop) == 0x158);

struct VoiceOut {
    uint64_t played_samples;
    uint32_t wave_buffers_consumed, voice_drops;
};
static_assert(sizeof(VoiceOut) == 0x10);

struct MixIn {
    float volume;
    uint32_t sample_rate;
    int32_t buffer_count;
    uint8_t in_use, dirty, reserved0[2];
    int32_t mix_id;
    uint32_t effect_count, node_id, reserved1[2];
    float mix[kMaxMixBuffers][kMaxMixBuffers];  // [source buffer][destination buffer]
    int32_t dest_mix_id;
    uint32_t dest_splitter_id, reserved2;
};
static_assert(sizeof(MixIn) == 0x930);
static_assert(offsetof(MixIn, mix) == 0x24 && offsetof(MixIn, dest_mix_id) == 0x924);

enum class SinkType : uint8_t { Invalid, Device, CircularBuffer };
struct DeviceSinkIn {
    char name[0x100];
    uint32_t input_count;
    int8_t inputs[kMaxChannels];
    uint8_t reserved, downmix_enabled;
    float downmix[4];
    uint32_t reserved1;
};
static_assert(sizeof(DeviceSinkIn) == 0x120);
struct CircularSinkIn {
    uint64_t address;
    uint32_t size, input_count, sample_count, previous_offset;
    SampleFormat format;
    uint8_t reserved0[3];
    int8_t inputs[kMaxChannels];
    uint8_t reserved1[0x120 - 0x22];
};
static_assert(sizeof(CircularSinkIn) == 0x120);
struct SinkIn {
    SinkType type;
    uint8_t in_use, reserved0[2];
    uint32_t node_id;
    uint64_t reserved1[3];
    union {
        DeviceSinkIn device;
        CircularSinkIn circular;
    };
};
static_assert(sizeof(SinkIn) == 0x140 && offsetof(SinkIn, device) == 0x20);
struct SinkOut {
    uint32_t last_written_offset, reserved0;
    uint64_t reserved1[3];
};
static_assert(sizeof(SinkOut) == 0x20);

enum class EffectType : uint8_t { Invalid, BufferMix, Aux, Delay, Reverb, Reverb3d, BiquadFilter, Limiter };
enum class EffectStatus : uint8_t { Invalid, New, Initialized, Enabled = 3, Disabled = 4 };

// Aux: the mix's input buffers go out to the game through the send ring and come back through the return ring.
// Both rings are guest memory laid out as AuxRing below.
struct AuxParam {
    int8_t inputs[kMaxMixBuffers], outputs[kMaxMixBuffers];  // buffer indices within the mix
    uint32_t channel_count, sample_rate, capacity, reserved;  // capacity: int32 samples in each ring
    uint64_t send_address, return_address;  // the AuxRing headers
};
static_assert(sizeof(AuxParam) == 0x50);

struct EffectIn {
    EffectType type;
    uint8_t is_new, enabled, reserved0;
    int32_t mix_id;
    uint64_t buffer_address, buffer_size;
    int32_t order;
    uint32_t reserved1;
    union {
        AuxParam aux;
        uint8_t specific[0xA0];
    };
};
static_assert(sizeof(EffectIn) == 0xC0 && offsetof(EffectIn, specific) == 0x20);
struct EffectOut {
    EffectStatus status;
    uint8_t reserved[15];
};
static_assert(sizeof(EffectOut) == 0x10);

struct PerformanceIn {
    uint32_t history_size, reserved[3];
};
static_assert(sizeof(PerformanceIn) == 0x10);
struct PerformanceOut {
    uint32_t history_size, reserved[3];
};
static_assert(sizeof(PerformanceOut) == 0x10);

// An aux ring in guest memory: the game's side (cpu) and the renderer's side (dsp) each own one header, the samples
// (int32 in the PCM16 range, one frame's channels one after another) follow. Counts are totals since the ring was
// set up; the position in the ring is the count modulo the capacity.
struct AuxRingHeader {
    uint64_t read_count, write_count;
    uint8_t reserved[0x30];
};
static_assert(sizeof(AuxRingHeader) == 0x40);
struct AuxRing {
    AuxRingHeader cpu, dsp;
    // int32_t samples[capacity] follow
};
static_assert(sizeof(AuxRing) == 0x80);
constexpr uint64_t kAuxRingHeaderSize = sizeof(AuxRing);

// The performance frame buffer the client reads with nn::audio::PerformanceInfo: per frame a header, then its
// entries and details. The renderer writes one header per update with no entries.
struct PerformanceFrameHeader {
    uint32_t magic;  // "PERF"
    int32_t entry_count, detail_count, next_offset;
    uint32_t total_processing_time, voices_dropped;
    uint64_t start_time;
    uint32_t frame_index;
    uint8_t is_rendering_time_limit_exceeded, reserved[3];
    uint64_t reserved1;
};
static_assert(sizeof(PerformanceFrameHeader) == 0x30);
constexpr uint32_t kPerformanceMagic = 0x46524550u;  // "PERF"
constexpr uint32_t kPerformanceEntrySize = 0x18;
constexpr uint32_t kPerformanceDetailSize = 0x18;

}  // namespace nx::audio::wire
