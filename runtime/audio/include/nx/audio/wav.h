// A WAV file being written (PCM16, interleaved), for recording the final mix (TOAD_AUDIO_CAPTURE). The header's
// sizes are brought up to date every second of sound and at close(), so an interrupted run keeps its last checkpoint.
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

}  // namespace nx::audio
