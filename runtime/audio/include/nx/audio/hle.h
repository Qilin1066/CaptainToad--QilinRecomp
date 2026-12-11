// The nn::audio imports' HLE registrations (hle/hle_audio.cpp, object library toad_audio_hle): what the core sets.
#pragma once

#include "nx/audio/pump.h"

namespace nx::audio::hle {

// Where the renderers' frames go: the family's audio output, e.g.
//   set_output([&out](const int16_t* pcm, size_t frames, int channels, unsigned rate) { out.push(pcm, frames, rate); });
// (qilin::host::AudioOut takes stereo; api::set_output_channels(2), the default, keeps the frames stereo.)
void set_output(FramePump::Output output);

}  // namespace nx::audio::hle
