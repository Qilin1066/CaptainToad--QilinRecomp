# runtime/audio: the nn::audio renderer

Target `toad_audio` (namespace `nx::audio`), the audio part of `docs/runtime-interfaces.md` (section 5). It takes
host pointers and plain structs, never `nx::CPU&`; guest addresses inside the game's structs (wave buffers, ADPCM
coefficients and contexts, aux and circular-sink buffers) are host addresses and are read as they are.

## Pieces

| File | What |
|---|---|
| `include/nx/audio/wire.h` | The RequestUpdate format (revision 7, SDK 8): parameter, update header, memory pools, voice channel resources, voices, effects, mixes, sinks, performance; aux ring and performance frame layouts. Sizes and offsets are `static_assert`ed. |
| `include/nx/audio/dsp.h` | DSP-ADPCM decode, PCM8/16/24/32/float decode, the 4-point cubic resampler (32.32 fixed-point position), the voice biquad (Q14), volume ramps. |
| `include/nx/audio/renderer.h`, `src/renderer.cpp` | `Renderer`: the server side. `request_update(in, out, performance)` parses the client's block and writes the answer; `render(out, channels)` makes one frame of the first device sink, interleaved, 1, 2 or 6 channels. |
| `include/nx/audio/client.h`, `src/client.cpp` | `nx::audio::api`: the 80 `nn::audio` functions `main` imports, one host function each, same names and argument order. The client keeps host records behind the game's opaque objects and talks to the renderer only through update blocks. |
| `include/nx/audio/pump.h`, `src/pump.cpp` | `FramePump`: renders every started renderer once per frame period (5 ms at 48 kHz), sums the device sinks, hands the PCM to an output callback and reports each frame (for the renderer's SystemEvent). On its own thread (`start()`) or driven by the caller (`tick()`). |
| `include/nx/audio/thread_priority.h`, `src/thread_priority.cpp` | The host's priority for sound: `raise_audio_thread()` for the pump's thread (Windows time critical, Linux SCHED_FIFO or nice -10 where allowed, macOS user-interactive), and `AudioPriorityScope`, which runs a thread at it while it holds a lock the pump needs (the renderer's in `request_update`, the pump's own), so the pump never waits behind a thread the host has put aside. |
| `include/nx/audio/wav.h`, `src/wav.cpp` | `WavWriter`: PCM16 WAV, header kept current, for `TOAD_AUDIO_CAPTURE`. |
| `hle/hle_audio.cpp`, `include/nx/audio/hle.h` | Object library `toad_audio_hle`: the 80 `NX_HLE` registrations (thunks from `nx::CPU` registers to `api`), the renderer and device events made with the guest's own `nn::os::CreateSystemEvent`, and the pump run on a guest thread of ours (`nn::os::CreateThread` on the HLE function `__toad_audio_pump`), which signals each renderer's event with `nn::os::SignalSystemEvent`. |
| `tests/audio_test.cpp` | `toad_audio_test <name>`: 20 ctest cases, below. |

## What the game uses

`main` imports only these renderer features, and nothing else is implemented:

- Voices: PCM16 and DSP-ADPCM (the other PCM formats decode too). No Opus: the game imports no `nn::codec`, its
  Opus streams (if any) would be decoded by the game into PCM before they reach a voice.
- Final mix and sub-mixes with per-channel mix volumes, sub-mix chains, mix volumes ramped over a frame.
- Effects: aux only (`AddAux`, `ReadAuxSendBuffer`, `WriteAuxReturnBuffer`). The game's reverb, delay and the like run
  in its own sound engine on the aux sends; the renderer only moves the samples. No splitters (none imported).
- Sinks: the device sink (with the 5.1 to stereo down-mix and the game's coefficients) and a circular buffer sink.
- Memory pools (state machine only: nothing is enforced), voice biquad filters, performance frames (empty frames),
  the output device's names, volume and channel count.

## Integration (runtime core)

1. `CMakeLists.txt` already picks up `runtime/audio` (`add_subdirectory`). Link `toad_audio_hle` (an object library,
   so its static registrations are kept) and `toad_audio` into `captaintoad`.
2. Connect the output once, before the game opens its renderer:
   ```cpp
   qilin::host::AudioOut out;  // the family's SDL3 output
   nx::audio::hle::set_output([&out](const int16_t* pcm, size_t frames, int channels, unsigned rate) {
       out.push(pcm, frames, rate);  // stereo: api::set_output_channels(2) is the default
   });
   ```
   `AudioOut` keeps its own queue and steers the playback speed by at most 0.5% against the pump's clock; the pump
   renders on the host clock (5 ms frames), makes up a hold-up of up to 100 ms, and past that gives the missed frames
   up and renders the output's fill at once (`hle::set_lead`, the queue's target), so the output plays again at once.
3. The pump runs on a guest thread created on the game's first `OpenAudioRenderer` (priority 16, 64 KiB stack from
   `nx::kernel_alloc`); it needs `nn::os::CreateThread`/`StartThread` to work for an entry point that is an HLE
   thunk address. Its events are local `SystemEvent`s (`interProcess = false`), so no kernel event is involved.
4. A 5.1 output: `nx::audio::api::set_output_channels(6)` before the game asks
   `GetActiveAudioDeviceChannelCountForOutput`; the callback then gets 6 channels (FL FR FC LFE RL RR).

### Guest memory

Every guest address the library reads is used as a host pointer (`reinterpret_cast<const uint8_t*>(address)`),
as section 2 of `docs/runtime-interfaces.md` defines. The places are: `Renderer::decode` (wave buffers, ADPCM
context), `Renderer::update_voice` (ADPCM coefficients), `Renderer::apply_aux` (aux rings),
`Renderer::write_circular` (circular sink), and the client functions that take the game's pointers.

## Tests

`ctest -R toad_audio`: `adpcm` (hand-worked vectors: predictor sums, linear prediction, clamping, the second
frame's header, and the renderer reproducing an ADPCM voice sample for sample), `pcm_formats`, `resample`
(exact at 1:1, linear signals kept at 0.5, 0.919 and 1.7), `wire_layout`, `update_roundtrip` (answer sizes, pool
states, refusal of short or mis-sized blocks and unknown revisions), `voice_lifecycle` (buffers held while stopped,
given back in order, end of stream, loops, pause, stop, four slots), `mix_levels` (voice and mix volumes, ramps,
device volume, sums, clipping, pitch), `submix` (a two-level chain, mix-buffer accounting), `downmix` (5.1 through,
default and game coefficients, mono), `biquad`, `aux_rings` (send data, return next frame, underrun silence, bounded
ring, bypass, removal), `circular_sink`, `memory_pools`, `performance`, `pump` (pacing, stopped and closed renderers,
its thread, manual execution), `pump_resync` (a short hold-up made up, a long one refilled by the lead), `starved` (a queue run dry mid-stream is counted, an end of stream is not), `stream_blocks` (buffers each marked end of stream play on without a gap), `wav` (the capture file's header and samples), `paced_pump` (frames up to the
guest's time, the wait for the client's update, the host's clock while the guest stands still, the stats).

## Capture, pacing and the log

- `TOAD_AUDIO_CAPTURE=<file.wav>`: the pump's summed final mix also goes to a WAV file, every frame, opened at the
  first frame and closed at exit (`hle_audio.cpp`).
- Under `TOAD_REPLAY` the core calls `hle::set_pace(frames shown / 60)`: the pump renders by the guest's time, not
  the host's clock, and each frame waits up to 20 ms for the client's update of the one before (on the console the
  sound thread always has the DSP's 5 ms). While the guest's time stands still for 20 ms the host's clock takes over.
- Each second of frames the log gets `audio: ... render avg/max (the pump's time for all renderers), voices/frame,
  peak dBFS, aux underruns, buffers, starved voices (a voice's queue ran dry mid-stream: a gap); paced/stalled/late
  updates; late by (how far behind its time the pump's thread began a frame at most) and resyncs` (written by a
  thread of its own: the pump's thread never waits for the log), and every 10 s a running total; the core adds an
  `audio out:` line every 10 s of sound (queue length, the device's period, speed, gaps, drops).
- `TOAD_AUDIO_TRACE=1`: the voices' slots, play states, pitch changes and every wave buffer appended and given back
  (address, size, sample range, loop, end of stream, ADPCM context), with the pump's frame count, up to 4000 lines.

Built alone: `cmake -S runtime/audio -B build-audio && cmake --build build-audio -j2 && ctest --test-dir build-audio`.
