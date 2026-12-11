// The nn::audio imports' HLE registrations (hle/hle_audio.cpp, object library toad_audio_hle): what the core sets.
#pragma once

#include "nx/audio/pump.h"

namespace nx::audio::hle {

// Where the renderers' frames go: the family's audio output, e.g.
//   set_output([&out](const int16_t* pcm, size_t frames, int channels, unsigned rate) { out.push(pcm, frames, rate); });
// (qilin::host::AudioOut takes stereo; api::set_output_channels(2), the default, keeps the frames stereo.)
void set_output(FramePump::Output output);

// A replay's guest time in seconds (its frames shown / 60): the pump renders by it instead of the host's clock
// (FramePump::set_pace), so the sound follows the frames whatever the host's speed.
void set_pace(FramePump::Pace pace);

// TOAD_AUDIO_CAPTURE=<file.wav>: the final mix is also written to that file, PCM16 at the renderer's rate, every
// frame the pump renders (also headless). The log gets an "audio:" line a second: frames, the mixer's time, voices,
// peak, aux underruns, and under a pace how the frames were paced.

}  // namespace nx::audio::hle
