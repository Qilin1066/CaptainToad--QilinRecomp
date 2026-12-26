// The nn::audio imports' HLE registrations (hle/hle_audio.cpp, object library toad_audio_hle): what the core sets.
#pragma once

#include <filesystem>

#include "nx/audio/pump.h"

namespace nx::audio::hle {

// Where the renderers' frames go: the family's audio output, e.g.
//   set_output([&out](const int16_t* pcm, size_t frames, int channels, unsigned rate) { out.push(pcm, frames, rate); });
// (qilin::host::AudioOut takes stereo; api::set_output_channels(2), the default, keeps the frames stereo.)
void set_output(FramePump::Output output);

// A replay's guest time in seconds (its frames shown / 60): the pump renders by it instead of the host's clock
// (FramePump::set_pace), so the sound follows the frames whatever the host's speed.
void set_pace(FramePump::Pace pace);

// The output's fill (its queue's target): after the pump fell too far behind to make the frames up, this much is
// rendered at once, so the sound starts again at once (FramePump::set_lead).
void set_lead(std::chrono::milliseconds lead);
void set_paused(bool paused);
// The game's speed against the console's (FramePump::set_speed).
void set_speed(double speed);

// A replay whose guest threads take turns (the core's scheduler): the pump renders a frame each time it has slept the
// frame's length (svcSleepThread) on the guest's clock, so its frames fall at the same points of the game every run.
// Before the pump starts.
void set_guest_timed(bool on);
// Overrides TOAD_AUDIO_CAPTURE. Set before starting the guest.
void set_capture_path(std::filesystem::path path);
// Finalize the WAV and prevent the running pump from opening it after shutdown.
void finish_capture();

// TOAD_AUDIO_CAPTURE=<file.wav>: the final mix is also written to that file, PCM16 at the renderer's rate, every
// frame the pump renders (also headless). The log gets an "audio:" line a second: frames, the mixer's time, voices,
// peak, aux underruns, under a pace how the frames were paced, and how late the pump's thread was held at most.
// The pump's thread runs at the host's priority for sound (thread_priority.h).

}  // namespace nx::audio::hle
