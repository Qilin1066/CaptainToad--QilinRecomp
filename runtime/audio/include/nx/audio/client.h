// nn::audio, the client library the game imports (80 functions, docs/switch-analysis.md), on host pointers.
//
// Each function here is one import: the same name, the same arguments in the same order, guest pointers as host
// pointers (guest address = host address). The core's HLE thunks (hle/hle_audio.cpp) only move registers.
//
// The game's objects (AudioRendererConfig, VoiceType, SubMixType, ...) are its own memory; the SDK keeps a pointer
// to its internal record in their first 8 bytes, and so do we: a pointer to a host record owned by the config. The
// client builds the RequestUpdate block from those records and reads the renderer's answer back, as the SDK does.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "nx/audio/wire.h"

namespace nx::audio {
class Renderer;
}

namespace nx::audio::api {

using Result = uint32_t;

// ---- the game's structs (SDK 8.2 layouts, checked against the SDK's own code) -------------------------------------
struct AudioRendererParameter {
    int32_t sample_rate, sample_count, mix_buffer_count, sub_mix_count, voice_count, sink_count, effect_count,
        performance_frame_count;
    bool is_voice_drop_enabled;
    uint8_t reserved0[3];
    int32_t splitter_count, splitter_send_channel_count, rendering_device, execution_mode;
    uint32_t reserved1;
    uint32_t magic;  // "REVn"
};
static_assert(sizeof(AudioRendererParameter) == 0x3C);

struct WaveBuffer {
    uint64_t buffer, size;
    int32_t start_sample_offset, end_sample_offset;
    bool loop, is_end_of_stream;
    uint8_t reserved[6];
    uint64_t context, context_size;
};
static_assert(sizeof(WaveBuffer) == 0x30);

struct BiquadFilterParameter {
    bool enable;
    uint8_t reserved;
    int16_t numerator[3], denominator[2];
};
static_assert(sizeof(BiquadFilterParameter) == 0xC);

struct DownMixParameter {
    float coefficient[4];  // front, centre, LFE, rear
};

struct AudioDeviceName {
    char name[256];
};

// The ADPCM parameter AcquireVoiceSlot takes for SampleFormat_Adpcm: coefficients, then the initial context.
struct AdpcmParameter {
    int16_t coefficients[16];
    uint16_t predictor_scale;
    int16_t history[2];
};
static_assert(sizeof(AdpcmParameter) == 0x26);

// nn::audio::PerformanceInfo (0x28 bytes of the game's): read cursor over a performance frame buffer.
struct PerformanceInfo {
    uint64_t buffer, size, header, entries, details;
};
static_assert(sizeof(PerformanceInfo) == 0x28);

// The opaque objects: one pointer each, distinct types as in the SDK (the overloads depend on it).
struct Handle {
    void* record;
};
struct AudioRendererConfig : Handle {};  // 0x80 bytes in the SDK; only the first 8 are used here
struct VoiceType : Handle {};
struct SubMixType : Handle {};
struct FinalMixType : Handle {};
struct AuxType : Handle {};
struct DeviceSinkType : Handle {};
struct CircularBufferSinkType : Handle {};
struct MemoryPoolType : Handle {};
struct AudioRendererHandle : Handle {};

enum PlayState : int32_t { PlayState_Start = 0, PlayState_Stop = 1, PlayState_Pause = 2 };
enum MemoryPoolState : int32_t {
    MemoryPoolState_RequestAttach = 0,
    MemoryPoolState_Attached = 1,
    MemoryPoolState_RequestDetach = 2,
    MemoryPoolState_Detached = 3,
};

// ---- the host side -----------------------------------------------------------------------------------------------
// What the output side needs from an open renderer: one frame of its device sink at a time.
struct OpenRenderer {
    Renderer* renderer;
    bool manual;  // execution mode 1: frames are rendered by ExecuteAudioRendererRendering, not by the pump
};
// Called after a renderer opened (from OpenAudioRenderer) and before it is destroyed (CloseAudioRenderer); the
// frame pump (pump.h) registers itself here.
struct RendererListener {
    virtual ~RendererListener() = default;
    virtual void opened(Renderer&, bool manual) = 0;
    virtual void closing(Renderer&) = 0;
    // A frame rendered on the game's thread by ExecuteAudioRendererRendering.
    virtual void rendered(Renderer&, const int16_t* interleaved, size_t frames, int channels) = 0;
};
void set_renderer_listener(RendererListener*);
// Register or clear a listener only if the current listener matches. Both
// operations wait for running callbacks. Change registration outside callbacks.
bool replace_renderer_listener(RendererListener* expected, RendererListener* replacement);
// The output's channel count (2 or 6) for GetActiveAudioDeviceChannelCountForOutput and the device sink.
void set_output_channels(int channels);
int output_channels();
// The device volume the game last set for its active output (SetAudioDeviceOutputVolume).
float device_volume();

// ---- nn::audio ---------------------------------------------------------------------------------------------------
// Renderer
void InitializeAudioRendererParameter(AudioRendererParameter* parameter);
bool IsValidAudioRendererParameter(const AudioRendererParameter& parameter);
size_t GetAudioRendererWorkBufferSize(const AudioRendererParameter& parameter);
size_t GetAudioRendererConfigWorkBufferSize(const AudioRendererParameter& parameter);
size_t GetRequiredBufferSizeForPerformanceFrames(const AudioRendererParameter& parameter);
// The SystemEvent argument of the import is the thunk's business (the event is signalled once per frame).
Result OpenAudioRenderer(AudioRendererHandle* handle, const AudioRendererParameter& parameter, void* work,
                         size_t work_size);
void CloseAudioRenderer(AudioRendererHandle handle);
Result StartAudioRenderer(AudioRendererHandle handle);
void StopAudioRenderer(AudioRendererHandle handle);
Result ExecuteAudioRendererRendering(AudioRendererHandle handle);
Result SetAudioRendererRenderingTimeLimit(AudioRendererHandle handle, int percent);
int GetAudioRendererRenderingTimeLimit(AudioRendererHandle handle);
Result InitializeAudioRendererConfig(AudioRendererConfig* config, const AudioRendererParameter& parameter,
                                     void* buffer, size_t size);
Result RequestUpdateAudioRenderer(AudioRendererHandle handle, const AudioRendererConfig* config);
Result SetPerformanceFrameBuffer(AudioRendererConfig* config, void* buffer, size_t size);

// Memory pools
bool AcquireMemoryPool(AudioRendererConfig* config, MemoryPoolType* pool, void* address, size_t size);
void ReleaseMemoryPool(AudioRendererConfig* config, MemoryPoolType* pool);
bool RequestAttachMemoryPool(MemoryPoolType* pool);
bool RequestDetachMemoryPool(MemoryPoolType* pool);
bool IsMemoryPoolAttached(const MemoryPoolType* pool);
MemoryPoolState GetMemoryPoolState(const MemoryPoolType* pool);

// Mixes
bool AcquireFinalMix(AudioRendererConfig* config, FinalMixType* mix, int buffer_count);
void ReleaseFinalMix(AudioRendererConfig* config, FinalMixType* mix);
bool AcquireSubMix(AudioRendererConfig* config, SubMixType* mix, int sample_rate, int buffer_count);
void ReleaseSubMix(AudioRendererConfig* config, SubMixType* mix);
void SetSubMixDestination(AudioRendererConfig* config, SubMixType* mix, FinalMixType* destination);
void SetSubMixDestination(AudioRendererConfig* config, SubMixType* mix, SubMixType* destination);
void SetSubMixMixVolume(SubMixType* mix, FinalMixType* destination, float volume, int source, int dest);
void SetSubMixMixVolume(SubMixType* mix, SubMixType* destination, float volume, int source, int dest);
void SetSubMixVolume(SubMixType* mix, float volume);
uint32_t GetSubMixNodeId(const SubMixType* mix);

// Voices
bool AcquireVoiceSlot(AudioRendererConfig* config, VoiceType* voice, int sample_rate, int channel_count,
                      int sample_format, int priority, const void* parameter, size_t parameter_size);
void ReleaseVoiceSlot(AudioRendererConfig* config, VoiceType* voice);
bool IsVoiceValid(const VoiceType* voice);
bool AppendWaveBuffer(VoiceType* voice, const WaveBuffer* buffer);
const WaveBuffer* GetReleasedWaveBuffer(VoiceType* voice);
void SetVoiceDestination(AudioRendererConfig* config, VoiceType* voice, FinalMixType* mix);
void SetVoiceDestination(AudioRendererConfig* config, VoiceType* voice, SubMixType* mix);
void SetVoiceMixVolume(VoiceType* voice, FinalMixType* mix, float volume, int source, int dest);
void SetVoiceMixVolume(VoiceType* voice, SubMixType* mix, float volume, int source, int dest);
void SetVoiceVolume(VoiceType* voice, float volume);
void SetVoicePitch(VoiceType* voice, float pitch);
void SetVoicePriority(VoiceType* voice, int priority);
void SetVoicePlayState(VoiceType* voice, PlayState state);
PlayState GetVoicePlayState(const VoiceType* voice);
void SetVoiceBiquadFilterParameter(VoiceType* voice, int index, const BiquadFilterParameter& parameter);
int64_t GetVoicePlayedSampleCount(const VoiceType* voice);
bool IsVoiceDroppedFlagOn(const VoiceType* voice);
uint32_t GetVoiceNodeId(const VoiceType* voice);

// Aux effects
size_t GetRequiredBufferSizeForAuxSendReturnBuffer(const AudioRendererParameter* parameter, int frame_count,
                                                   int channel_count);
Result AddAux(AudioRendererConfig* config, AuxType* aux, FinalMixType* mix, void* send_buffer, void* return_buffer,
              size_t buffer_size);
Result AddAux(AudioRendererConfig* config, AuxType* aux, SubMixType* mix, void* send_buffer, void* return_buffer,
              size_t buffer_size);
void RemoveAux(AudioRendererConfig* config, AuxType* aux, FinalMixType* mix);
void RemoveAux(AudioRendererConfig* config, AuxType* aux, SubMixType* mix);
bool IsAuxRemovable(const AuxType* aux);
void SetAuxEnabled(AuxType* aux, bool enabled);
void SetAuxInputOutput(AuxType* aux, const int8_t* input, const int8_t* output, int count);
int GetAuxSampleCount(const AuxType* aux);
int GetAuxSampleRate(const AuxType* aux);
int ReadAuxSendBuffer(AuxType* aux, int32_t* buffer, int count);
int WriteAuxReturnBuffer(AuxType* aux, const int32_t* buffer, int count);

// Sinks
Result AddDeviceSink(AudioRendererConfig* config, DeviceSinkType* sink, FinalMixType* mix, const int8_t* input,
                     int input_count, const char* name);
void SetDownMixParameter(DeviceSinkType* sink, const DownMixParameter* parameter);
void SetDownMixParameterEnabled(DeviceSinkType* sink, bool enabled);
uint32_t GetSinkNodeId(const DeviceSinkType* sink);
size_t GetRequiredBufferSizeForCircularBufferSink(const AudioRendererParameter* parameter, int frame_count,
                                                  int channel_count, int sample_format);
Result AddCircularBufferSink(AudioRendererConfig* config, CircularBufferSinkType* sink, FinalMixType* mix,
                             const int8_t* input, int input_count, void* buffer, size_t size, int sample_format);
void RemoveCircularBufferSink(AudioRendererConfig* config, CircularBufferSinkType* sink, FinalMixType* mix);
size_t ReadCircularBufferSink(CircularBufferSinkType* sink, void* buffer, size_t size);
uint32_t GetSinkNodeId(const CircularBufferSinkType* sink);

// The output device
int ListAudioDeviceName(AudioDeviceName* names, int count);
void SetAudioDeviceOutputVolume(const AudioDeviceName* name, float volume);
int GetActiveAudioDeviceChannelCountForOutput();

// nn::audio::PerformanceInfo (methods: `self` is `this`)
void PerformanceInfo_Construct(PerformanceInfo* self);
void PerformanceInfo_Destruct(PerformanceInfo* self);
bool PerformanceInfo_SetBuffer(PerformanceInfo* self, const void* buffer, size_t size);
bool PerformanceInfo_MoveToNextFrame(PerformanceInfo* self);
const void* PerformanceInfo_GetEntries(const PerformanceInfo* self, int* count);
int PerformanceInfo_GetTotalProcessingTime(const PerformanceInfo* self);

// Tests: the open renderer behind a handle.
Renderer* renderer_of(AudioRendererHandle handle);

}  // namespace nx::audio::api
