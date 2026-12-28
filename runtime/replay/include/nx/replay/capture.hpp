// Pictures of a run (docs/testing.md): the hash of each picture shown, by frame, into a file that two runs or two
// builds are compared by (tools/check/replay_check.py), and PNG files of chosen frames.
//
// A hash line:  00000120 picture 0123456789ABCDEF 1280x720 colors 37
// (the frame; FNV-1a over the RGBA8 bytes eight at a time; the size; distinct colours, counted up to 256).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nx/replay/script.hpp"

namespace nx::replay {

// FNV-1a, 64 bits, a little-endian word of eight bytes a step, the bytes left over one at a time.
uint64_t picture_hash(std::span<const uint8_t> rgba);
// Distinct RGBA colours in the picture, counting stops at `cap`.
uint32_t count_colors(std::span<const uint8_t> rgba, uint32_t cap = 256);
// "00000120 picture 0123456789ABCDEF 1280x720 colors 37"
std::string hash_line(uint64_t frame, uint64_t hash, uint32_t width, uint32_t height, uint32_t colors);

class Capture {
public:
    struct Options {
        std::string hashes;               // the hash file; "1": the log; empty: none
        FrameSet hash_frames;             // which frames (empty: all)
        std::filesystem::path shot_dir;   // PNG files (empty: none)
        FrameSet shot_frames;             // which frames (as well as the script's shots)
        bool shot_index = false;          // record successful writes in shots.csv
        uint64_t shot_limit = 0, shot_byte_limit = 0;
    };
    using Log = std::function<void(const std::string&)>;
    // False from ok() when the hash file can't be written (`error` says why).
    Capture(Options options, Log log);
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    bool ok() const { return error_.empty(); }
    const std::string& error() const { return error_; }
    bool failed() const { return output_failed_.load(std::memory_order_relaxed); }

    bool hashing() const { return !options_.hashes.empty(); }
    // Whether this frame's picture is wanted (its hash, or a PNG: `shots` the script's names for it).
    bool wants(uint64_t frame, bool shots) const;
    // Write the requested hashes and PNGs. Return the picture hash when it is written or requested by the caller.
    // A mismatched pixel buffer or a picture that only needs a PNG returns zero.
    uint64_t picture(uint64_t frame, uint32_t width, uint32_t height, std::span<const uint8_t> rgba,
                     std::span<const std::string> shots, bool return_hash = true);

private:
    void write_pngs(std::span<const std::string> names, bool numbered, uint64_t frame, uint32_t width, uint32_t height,
                    std::span<const uint8_t> rgba, uint64_t hash);
    void record_png(std::string_view stem, uint64_t frame, uint32_t width, uint32_t height, uint64_t hash, bool named,
                    size_t encoded_size, uint32_t encoded_crc);
    Options options_;
    Log log_;
    std::string error_;
    std::ofstream out_;
    std::ofstream index_;
    std::mutex lock_;
    uint64_t shots_written_ = 0, shot_bytes_written_ = 0;
    std::atomic<bool> shot_limit_exceeded_{false};
    std::atomic<bool> output_failed_{false};
};

}  // namespace nx::replay
