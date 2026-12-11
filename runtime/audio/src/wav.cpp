#include "nx/audio/wav.h"

#include <algorithm>

namespace nx::audio {

namespace {

constexpr uint64_t kHeaderBytes = 44;
constexpr uint64_t kMaxData = 0xFFFFFFFFu - kHeaderBytes;

void put16(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

}  // namespace

bool WavWriter::open(const std::string& path, unsigned rate, int channels) {
    close();
    if (!rate || channels < 1) return false;
    file_ = std::fopen(path.c_str(), "wb");
    if (!file_) return false;
    rate_ = rate;
    channels_ = channels;
    frames_ = since_header_ = 0;
    header();
    return true;
}

void WavWriter::header() {
    const uint32_t block = uint32_t(channels_) * 2;
    const uint32_t data = uint32_t(std::min<uint64_t>(frames_ * block, kMaxData));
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
    const long end = std::ftell(file_);
    std::fseek(file_, 0, SEEK_SET);
    std::fwrite(h, 1, sizeof h, file_);
    if (end > long(kHeaderBytes)) std::fseek(file_, end, SEEK_SET);
    std::fflush(file_);
    since_header_ = 0;
}

void WavWriter::write(const int16_t* pcm, size_t frames) {
    if (!file_ || !frames) return;
    const size_t samples = frames * size_t(channels_);
    // Little-endian on disk, whatever the host.
    uint8_t buf[4096];
    for (size_t at = 0; at < samples;) {
        const size_t n = std::min(samples - at, sizeof buf / 2);
        for (size_t k = 0; k < n; k++) put16(buf + 2 * k, uint16_t(pcm[at + k]));
        std::fwrite(buf, 2, n, file_);
        at += n;
    }
    frames_ += frames;
    since_header_ += frames;
    if (since_header_ >= rate_) header();
}

void WavWriter::close() {
    if (!file_) return;
    header();
    std::fclose(file_);
    file_ = nullptr;
}

}  // namespace nx::audio
