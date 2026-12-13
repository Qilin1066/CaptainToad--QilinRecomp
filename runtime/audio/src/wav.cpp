#include "nx/audio/wav.h"

#include <algorithm>

#include "qilin/rt/file.hpp"

namespace nx::audio {

namespace {

constexpr uint64_t kHeaderBytes = 44;
constexpr uint64_t kMaxData = UINT32_MAX - (kHeaderBytes - 8);

void put16(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

}  // namespace

bool WavWriter::open(const std::filesystem::path& path, unsigned rate, int channels) {
    close();
    if (!rate || channels < 1 || channels > UINT16_MAX / 2) return false;
    const auto block = static_cast<uint32_t>(channels) * 2;
    if (rate > UINT32_MAX / block) return false;
    file_ = qilin::rt::open_file(path, "wb");
    if (!file_) return false;
    rate_ = rate;
    channels_ = channels;
    frames_ = since_header_ = 0;
    if (header()) return true;
    std::fclose(file_);
    file_ = nullptr;
    return false;
}

bool WavWriter::header() {
    const uint32_t block = uint32_t(channels_) * 2;
    const uint32_t data = static_cast<uint32_t>(frames_ * block);
    uint8_t h[kHeaderBytes] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
    put32(h + 4, uint32_t(kHeaderBytes - 8) + data);
    put32(h + 16, 16);  // the fmt chunk's size
    put16(h + 20, 1);   // PCM
    put16(h + 22, uint32_t(channels_));
    put32(h + 24, rate_);
    put32(h + 28, rate_ * block);
    put16(h + 32, block);
    put16(h + 34, 16);
    h[36] = 'd', h[37] = 'a', h[38] = 't', h[39] = 'a';
    put32(h + 40, data);
    if (!qilin::rt::seek_file(file_, 0, SEEK_SET) || std::fwrite(h, 1, sizeof h, file_) != sizeof h ||
        std::fflush(file_) != 0 || !qilin::rt::seek_file(file_, 0, SEEK_END)) return false;
    since_header_ = 0;
    return true;
}

void WavWriter::write(const int16_t* pcm, size_t frames) {
    if (!file_ || !frames) return;
    const size_t channels = static_cast<size_t>(channels_);
    const uint64_t remaining = kMaxData / (2 * channels) - frames_;
    const size_t samples = static_cast<size_t>(std::min<uint64_t>(frames, remaining)) * channels;
    // Little-endian on disk, whatever the host.
    uint8_t buf[4096];
    size_t at = 0;
    while (at < samples) {
        const size_t n = std::min(samples - at, sizeof buf / 2);
        for (size_t k = 0; k < n; k++) put16(buf + 2 * k, uint16_t(pcm[at + k]));
        const size_t written = std::fwrite(buf, 2, n, file_);
        at += written;
        if (written != n) break;
    }
    const size_t complete = at / channels;
    frames_ += complete;
    since_header_ += complete;
    if (at != samples || frames > remaining) {
        std::clearerr(file_);
        close();
    } else if (since_header_ >= rate_ && !header()) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

void WavWriter::close() {
    if (!file_) return;
    header();
    std::fclose(file_);
    file_ = nullptr;
}

}  // namespace nx::audio
