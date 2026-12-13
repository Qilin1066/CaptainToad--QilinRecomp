// A WAV file being written (PCM16, interleaved), for recording the final mix (TOAD_AUDIO_CAPTURE). The header's
// sizes are brought up to date every second of sound and at close(), so a run that ends with exit() still leaves a
// file that plays to within a second of its end.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>

namespace nx::audio {

class WavWriter {
public:
    WavWriter() = default;
    ~WavWriter() { close(); }
    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    // Creates (or empties) the file. False if it can't be.
    bool open(const std::filesystem::path& path, unsigned rate, int channels);
    bool is_open() const { return file_ != nullptr; }
    unsigned rate() const { return rate_; }
    int channels() const { return channels_; }
    uint64_t frames() const { return frames_; }

    // `frames` interleaved frames of channels() samples.
    void write(const int16_t* pcm, size_t frames);
    // The header's sizes written, the file closed. Safe to call twice.
    void close();

private:
    bool header();

    std::FILE* file_ = nullptr;
    unsigned rate_ = 0;
    int channels_ = 0;
    uint64_t frames_ = 0, since_header_ = 0;
};

}  // namespace nx::audio
