#include "nx/audio/wav.h"

#include <algorithm>
#include <bit>
#include <utility>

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
    if (!rate || channels < 1 || channels > UINT16_MAX / 2) return false;
    const auto block = static_cast<uint32_t>(channels) * 2;
    if (rate > UINT32_MAX / block) return false;
    if (!qilin::rt::valid_file_path(path)) return false;
    std::error_code ec;
    auto destination = std::filesystem::absolute(path, ec);
    if (ec) return false;
    const auto status = std::filesystem::status(destination, ec);
    if (status.type() != std::filesystem::file_type::not_found &&
        (ec || !std::filesystem::is_regular_file(status))) return false;
    if (file_ && (path_ == destination || std::filesystem::equivalent(path_, destination, ec))) {
        close();  // finish the old header before truncating the same file
    }
    WavWriter replacement;
    replacement.file_ = qilin::rt::open_file(destination, "wb");
    if (!replacement.file_) return false;
    replacement.rate_ = rate;
    replacement.channels_ = channels;
    if (!replacement.header()) {
        std::fclose(std::exchange(replacement.file_, nullptr));
        return false;
    }
    close();
    file_ = std::exchange(replacement.file_, nullptr);
    path_ = std::move(destination);
    rate_ = rate;
    channels_ = channels;
    frames_ = since_header_ = 0;
    return true;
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

bool WavWriter::write(const int16_t* pcm, size_t frames) {
    if (!frames) return true;
    if (!file_ || !pcm) return false;
    const size_t channels = static_cast<size_t>(channels_);
    const uint64_t remaining = kMaxData / (2 * channels) - frames_;
    const size_t samples = static_cast<size_t>(std::min<uint64_t>(frames, remaining)) * channels;
    size_t at = 0;
    if constexpr (std::endian::native == std::endian::little) {
        if (samples) at = std::fwrite(pcm, sizeof(*pcm), samples, file_);
    } else {
        // WAV samples are little-endian even when the host is not.
        uint8_t buf[4096];
        while (at < samples) {
            const size_t n = std::min(samples - at, sizeof buf / 2);
            for (size_t k = 0; k < n; ++k) put16(buf + 2 * k, uint16_t(pcm[at + k]));
            const size_t written = std::fwrite(buf, 2, n, file_);
            at += written;
            if (written != n) break;
        }
    }
    const size_t complete = at / channels;
    frames_ += complete;
    since_header_ += complete;
    if (at != samples || frames > remaining) {
        std::clearerr(file_);
        close();
        return false;
    }
    if (since_header_ >= rate_ && !header()) {
        std::fclose(file_);
        file_ = nullptr;
        return false;
    }
    return true;
}

bool WavWriter::close() {
    if (!file_) return true;
    const bool finalized = header();
    return std::fclose(std::exchange(file_, nullptr)) == 0 && finalized;
}

}  // namespace nx::audio
