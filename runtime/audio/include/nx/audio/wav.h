// A WAV file being written (PCM16, interleaved), for recording the final mix (TOAD_AUDIO_CAPTURE). The header's
// sizes are brought up to date every second of sound and at close(), so an interrupted run keeps its last checkpoint.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

namespace nx::audio {

class WavWriter {
public:
    WavWriter() = default;
    ~WavWriter() { close(); }
    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    // Creates (or empties) the file. A failed open of another file keeps the active recording.
    bool open(const std::filesystem::path& path, unsigned rate, int channels);
    bool is_open() const { return file_ != nullptr; }
    unsigned rate() const { return rate_; }
    int channels() const { return channels_; }
    uint64_t frames() const { return frames_; }

    // Writes interleaved frames. Returns false if the batch could not be written in full.
    bool write(const int16_t* pcm, size_t frames);
    // Updates the header and closes the file. Safe to call twice.
    bool close();

private:
    bool header();

    std::FILE* file_ = nullptr;
    std::filesystem::path path_;
    unsigned rate_ = 0;
    int channels_ = 0;
    uint64_t frames_ = 0, since_header_ = 0;
};

// A WavWriter on a thread of its own: push() only copies the frames into a bounded queue, so a slow disk holds the
// writer up and not the thread that makes the sound. Frames that find the queue full are left out: silence of the same
// length takes their place in the file (what follows keeps its time) and the count is told.
class WavRecorder {
public:
    // What there is to say, one line at a time, from the writer's thread or finish()'s. Must not call back.
    using Say = void (*)(const char* line);

    explicit WavRecorder(Say say);
    ~WavRecorder();
    WavRecorder(const WavRecorder&) = delete;
    WavRecorder& operator=(const WavRecorder&) = delete;

    // The file is created by the writer's thread. `queue_seconds`: the sound the queue holds. Invalid WAV formats and
    // queue sizes are rejected before starting a thread. Also false if there is no memory or thread, or one is running.
    bool start(std::filesystem::path path, unsigned rate, int channels, double queue_seconds = 20);
    bool running() const;
    // One thread at a time. With `wait` (a replay that runs faster than time) a full queue is waited for instead.
    void push(const int16_t* pcm, size_t frames, bool wait = false);
    // Everything queued written, the file closed. True: all of it is there. Again: the same answer.
    bool finish();
    uint64_t left_out() const;  // frames so far

    // Tests: called by the writer before each write, as a slow disk.
    void set_write_hook(void (*hook)());

private:
    struct State;
    std::unique_ptr<State> s_;
};

}  // namespace nx::audio
