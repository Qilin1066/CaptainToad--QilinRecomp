#include "nx/audio/wav.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::audio {

namespace {

constexpr uint64_t kHeaderBytes = 44;
constexpr uint64_t kMaxData = UINT32_MAX - (kHeaderBytes - 8);

bool valid_pcm16_format(unsigned rate, int channels) {
    // The PCM block size is 16-bit and the byte rate is 32-bit in the WAV header.
    return channels > 0 && channels <= UINT16_MAX / 2 && rate && rate <= UINT32_MAX / (uint32_t(channels) * 2);
}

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
    if (!valid_pcm16_format(rate, channels)) return false;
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

struct WavRecorder::State {
    Say say = nullptr;
    mutable std::mutex lock;
    std::condition_variable filled, emptied;
    std::vector<int16_t> ring;   // capacity * channels
    size_t capacity = 0, head = 0, queued = 0;  // in frames
    uint64_t gap = 0;       // frames left out after what is queued, not yet in the file
    uint64_t left_out = 0;  // all of them
    unsigned rate = 0;
    size_t channels = 0;
    bool started = false, ending = false, failed = false, complete = true;
    void (*hook)() = nullptr;
    std::filesystem::path path;
    std::thread thread;

    void tell(const std::string& line) const {
        if (say) say(line.c_str());
    }

    void run() {
        const std::string name = qilin::utf8_path(path);
        WavWriter file;
        const bool opened = file.open(path, rate, int(channels));
        if (opened)
            tell("capturing the final mix to " + name + " (" + std::to_string(rate) + " Hz, " + std::to_string(channels) +
                 " channels)");
        else tell("TOAD_AUDIO_CAPTURE: can't write " + name);
        bool good = opened;
        std::vector<int16_t> piece;
        for (;;) {
            uint64_t silent = 0;
            void (*before)() = nullptr;
            {
                std::unique_lock lk(lock);
                if (!good) {
                    failed = true;
                    queued = 0, gap = 0;
                    emptied.notify_all();
                    break;
                }
                filled.wait(lk, [&] { return queued || gap || ending; });
                if (!queued && !gap) break;
                // At most half a second at once, so that the queue empties in steps.
                const size_t count = std::min({queued, capacity - head, std::max<size_t>(rate / 2, 1)});
                piece.assign(ring.begin() + ptrdiff_t(head * channels), ring.begin() + ptrdiff_t((head + count) * channels));
                head = (head + count) % capacity;
                queued -= count;
                if (!queued) silent = std::exchange(gap, 0);
                before = hook;
            }
            emptied.notify_all();
            if (before) before();
            good = file.write(piece.data(), piece.size() / channels);
            if (silent) {
                tell("TOAD_AUDIO_CAPTURE: the disk was too slow: " + std::to_string(silent) + " frames left out at " +
                     std::to_string(double(file.frames()) / rate) + " s (silence in their place)");
                piece.assign(size_t(std::max(1u, rate / 10)) * channels, 0);
                for (uint64_t left = silent; good && left;) {
                    const auto n = size_t(std::min<uint64_t>(left, piece.size() / channels));
                    good = file.write(piece.data(), n);
                    left -= n;
                }
            }
            if (!good) tell("TOAD_AUDIO_CAPTURE stopped: couldn't write the complete mix to the WAV file");
        }
        const bool closed = file.close();
        if (opened && good && !closed) tell("TOAD_AUDIO_CAPTURE: couldn't finalize the WAV file");
        const std::lock_guard lk(lock);
        complete = opened && good && closed && !left_out;
        if (left_out)
            tell("TOAD_AUDIO_CAPTURE: " + std::to_string(left_out) + " frames in all were left out of " + name);
    }
};

WavRecorder::WavRecorder(Say say) : s_(std::make_unique<State>()) { s_->say = say; }
WavRecorder::~WavRecorder() { finish(); }

bool WavRecorder::start(std::filesystem::path path, unsigned rate, int channels, double queue_seconds) {
    State& s = *s_;
    if (s.thread.joinable() || !valid_pcm16_format(rate, channels) || !(queue_seconds > 0) || queue_seconds > 600)
        return false;
    const auto channel_count = size_t(channels);
    const double queue_frames = std::max(1.0, std::floor(queue_seconds * rate));
    if (queue_frames > static_cast<double>(s.ring.max_size() / channel_count)) return false;
    const auto capacity = size_t(queue_frames);
    try {
        s.ring.resize(capacity * channel_count);
        s.path = std::move(path);
        s.capacity = capacity, s.head = s.queued = 0, s.gap = s.left_out = 0;
        s.rate = rate, s.channels = channel_count;
        s.ending = s.failed = false, s.complete = true, s.started = true;
        s.thread = std::thread([&s] { s.run(); });
    } catch (const std::bad_alloc&) {
        return s.started = false;
    } catch (const std::system_error&) {
        return s.started = false;
    }
    return true;
}

bool WavRecorder::running() const {
    const std::lock_guard lk(s_->lock);
    return s_->started && !s_->ending && !s_->failed;
}

void WavRecorder::push(const int16_t* pcm, size_t frames, bool wait) {
    State& s = *s_;
    if (!pcm) return;
    while (frames) {
        size_t count;
        {
            std::unique_lock lk(s.lock);
            if (!s.started || s.ending || s.failed) return;
            // (After frames left out, none until those are accounted for: the file's order stays the sound's.)
            if (wait) s.emptied.wait(lk, [&] { return (!s.gap && s.queued < s.capacity) || s.ending || s.failed; });
            if (s.ending || s.failed) return;
            const size_t room = s.gap ? 0 : s.capacity - s.queued;
            if (!room) {
                s.gap += frames, s.left_out += frames;
                return;
            }
            const size_t tail = (s.head + s.queued) % s.capacity;
            count = std::min({frames, room, s.capacity - tail});
            std::memcpy(s.ring.data() + tail * s.channels, pcm, count * s.channels * sizeof *pcm);
            s.queued += count;
        }
        s.filled.notify_one();
        pcm += count * s.channels;
        frames -= count;
    }
}

bool WavRecorder::finish() {
    State& s = *s_;
    {
        const std::lock_guard lk(s.lock);
        s.ending = true;
    }
    s.filled.notify_all();
    s.emptied.notify_all();
    if (s.thread.joinable()) s.thread.join();
    return s.complete;
}

uint64_t WavRecorder::left_out() const {
    const std::lock_guard lk(s_->lock);
    return s_->left_out;
}

void WavRecorder::set_write_hook(void (*hook)()) {
    const std::lock_guard lk(s_->lock);
    s_->hook = hook;
}

}  // namespace nx::audio
