// Host thread priorities for sound. The console's audio DSP renders on its own clock whatever the CPU does; here the
// pump's thread does it, and under load (other programs busy on every core) an ordinary thread can wait 100 ms and
// more for a core, which is heard as a gap. So:
// - the pump's thread runs at the host's priority for sound (raise_audio_thread);
// - a thread of the game that holds a lock the pump needs (the renderer's, while it takes the game's update) runs at
//   that priority for as long as it holds it (AudioPriorityScope), so it is not left waiting behind a thread the
//   host has put aside (priority inversion: the host's locks don't pass priorities on).
// Where the host refuses (Linux without the right to raise priorities), both do nothing and the sound plays as before.
#pragma once

namespace nx::audio {

// Windows: THREAD_PRIORITY_TIME_CRITICAL. Linux: SCHED_FIFO if allowed, otherwise a lower nice value if allowed.
// macOS: the user-interactive quality of service. Returns what was done, for the log ("time critical", ...), or
// nullptr if the host refused.
const char* raise_audio_thread();

// The calling thread at the sound priority while it lives, then back to what it was.
class AudioPriorityScope {
public:
    AudioPriorityScope();
    ~AudioPriorityScope();
    AudioPriorityScope(const AudioPriorityScope&) = delete;
    AudioPriorityScope& operator=(const AudioPriorityScope&) = delete;

private:
    int was_ = 0;
    bool raised_ = false;
};

}  // namespace nx::audio
