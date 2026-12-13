// Picture hashes and PNG files (capture.hpp).
#include "nx/replay/capture.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

#include "qilin/host/capture.hpp"  // png_rgb (host/src/capture.cpp)
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::replay {

uint64_t picture_hash(std::span<const uint8_t> bytes) {
    uint64_t h = 0xCBF29CE484222325ull;
    size_t i = 0;
    for (uint64_t w; i + 8 <= bytes.size(); i += 8) {
        std::memcpy(&w, bytes.data() + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
    }
    for (; i < bytes.size(); ++i) h = (h ^ bytes[i]) * 0x100000001B3ull;
    return h;
}

uint32_t count_colors(std::span<const uint8_t> rgba, uint32_t cap) {
    if (!cap) return 0;
    std::vector<uint32_t> seen;  // sorted
    seen.reserve(cap);
    for (size_t i = 0; i + 4 <= rgba.size(); i += 4) {
        uint32_t c;
        std::memcpy(&c, rgba.data() + i, 4);
        const auto at = std::lower_bound(seen.begin(), seen.end(), c);
        if (at != seen.end() && *at == c) continue;
        seen.insert(at, c);
        if (seen.size() >= cap) break;
    }
    return uint32_t(seen.size());
}

std::string hash_line(uint64_t frame, uint64_t hash, uint32_t width, uint32_t height, uint32_t colors) {
    char text[96];
    std::snprintf(text, sizeof text, "%08llu picture %016llX %ux%u colors %u", static_cast<unsigned long long>(frame),
                  static_cast<unsigned long long>(hash), width, height, colors);
    return text;
}

Capture::Capture(Options options, Log log) : options_(std::move(options)), log_(std::move(log)) {
    if (!log_) log_ = [](const std::string& s) { std::fprintf(stderr, "replay: %s\n", s.c_str()); };
    if (!options_.shot_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(options_.shot_dir, ec);
        if (ec) {
            error_ = "cannot make the folder for pictures " + qilin::utf8_path(options_.shot_dir);
            return;
        }
    }
    if (!options_.hashes.empty() && options_.hashes != "1") {
        out_.open(qilin::native_path(options_.hashes), std::ios::trunc);
        if (!out_) error_ = "cannot write the hash file " + options_.hashes;
    }
}

bool Capture::wants(uint64_t frame, bool shots) const {
    if (hashing() && (options_.hash_frames.empty() || options_.hash_frames.contains(frame))) return true;
    return !options_.shot_dir.empty() && (shots || options_.shot_frames.contains(frame));
}

uint64_t Capture::picture(uint64_t frame, uint32_t width, uint32_t height, std::span<const uint8_t> rgba,
                          std::span<const std::string> shots) {
    const uint64_t hash = picture_hash(rgba);
    const std::lock_guard l(lock_);
    if (hashing() && (options_.hash_frames.empty() || options_.hash_frames.contains(frame))) {
        const std::string line = hash_line(frame, hash, width, height, count_colors(rgba));
        if (out_.is_open()) {
            out_ << line << '\n';
            out_.flush();  // (a run that crashes keeps what it had)
            if (!out_) {
                log_("cannot continue writing the hash file " + options_.hashes);
                out_.close();
                log_("hash " + line);
            }
        } else {
            log_("hash " + line);
        }
    }
    if (!options_.shot_dir.empty()) {
        for (const std::string& name : shots) write_png(name, frame, width, height, rgba);
        if (shots.empty() && options_.shot_frames.contains(frame)) write_png({}, frame, width, height, rgba);
    }
    return hash;
}

void Capture::write_png(const std::string& name, uint64_t frame, uint32_t width, uint32_t height, std::span<const uint8_t> rgba) {
    const std::vector<uint8_t> png = qilin::host::png_rgb(rgba, width, height);
    if (png.empty()) {
        log_("frame " + std::to_string(frame) + ": the picture does not match its size");
        return;
    }
    char by_frame[32];
    std::snprintf(by_frame, sizeof by_frame, "frame_%08llu", static_cast<unsigned long long>(frame));
    const std::filesystem::path file = options_.shot_dir / ((name.empty() ? std::string(by_frame) : name) + ".png");
    const std::string_view bytes(reinterpret_cast<const char*>(png.data()), png.size());
    if (!qilin::rt::write_file_atomically(file, bytes)) log_("cannot write " + qilin::utf8_path(file));
}

}  // namespace nx::replay
