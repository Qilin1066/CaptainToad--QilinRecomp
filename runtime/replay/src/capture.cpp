// Picture hashes and PNG files (capture.hpp).
#include "nx/replay/capture.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstring>
#include <fstream>
#include <set>
#include <stdexcept>
#include <unordered_set>

#include "qilin/host/capture.hpp"  // png_rgb (host/src/capture.cpp)
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::replay {

uint64_t picture_hash(std::span<const uint8_t> bytes) {
    uint64_t h = 0xCBF29CE484222325ull;
    size_t i = 0;
    for (uint64_t w; i + 8 <= bytes.size(); i += 8) {
        std::memcpy(&w, bytes.data() + i, 8);
        if constexpr (std::endian::native == std::endian::big) w = std::byteswap(w);
        h = (h ^ w) * 0x100000001B3ull;
    }
    for (; i < bytes.size(); ++i) h = (h ^ bytes[i]) * 0x100000001B3ull;
    return h;
}

uint32_t count_colors(std::span<const uint8_t> rgba, uint32_t cap) {
    if (!cap || rgba.size() < 4) return 0;
    if (cap == 1) return 1;
    constexpr size_t inline_colors = 256;
    uint32_t previous;
    std::memcpy(&previous, rgba.data(), 4);
    if (cap > inline_colors) {
        std::unordered_set<uint32_t> seen;
        seen.reserve(std::min(inline_colors, rgba.size() / 4));
        seen.insert(previous);
        for (size_t i = 4; i + 4 <= rgba.size(); i += 4) {
            uint32_t color;
            std::memcpy(&color, rgba.data() + i, 4);
            if (color == previous) continue;
            previous = color;
            seen.insert(color);
            if (seen.size() >= cap) break;
        }
        return static_cast<uint32_t>(seen.size());
    }
    // The usual 256-colour bound keeps a fixed lookup table at most half full.
    // Occupancy is separate so all 32 bits of a pixel are usable as the key.
    constexpr size_t slots = inline_colors * 2;
    std::array<uint32_t, slots> seen;
    std::bitset<slots> occupied;
    const auto home = [](uint32_t color) { return size_t((color * 0x9E3779B9u) >> 23); };
    seen[home(previous)] = previous;
    occupied[home(previous)] = true;
    uint32_t count = 1;
    for (size_t i = 4; i + 4 <= rgba.size(); i += 4) {
        uint32_t c;
        std::memcpy(&c, rgba.data() + i, 4);
        if (c == previous) continue;
        previous = c;
        size_t at = home(c);
        while (occupied[at] && seen[at] != c) at = (at + 1) & (slots - 1);
        if (occupied[at]) continue;
        seen[at] = c;
        occupied[at] = true;
        if (++count == cap) break;
    }
    return count;
}

std::string hash_line(uint64_t frame, uint64_t hash, uint32_t width, uint32_t height, uint32_t colors) {
    char text[96];
    std::snprintf(text, sizeof text, "%08llu picture %016llX %ux%u colors %u", static_cast<unsigned long long>(frame),
                  static_cast<unsigned long long>(hash), width, height, colors);
    return text;
}

Capture::Capture(Options options, Log log) : options_(std::move(options)), log_(std::move(log)) {
    options_.hash_frames.normalize();
    options_.shot_frames.normalize();
    if (!log_) log_ = [](const std::string& s) { std::fprintf(stderr, "replay: %s\n", s.c_str()); };
    if (options_.shot_index && options_.shot_dir.empty()) {
        error_ = "a screenshot index needs a screenshot folder";
        return;
    }
    if ((options_.shot_limit || options_.shot_byte_limit) && options_.shot_dir.empty()) {
        error_ = "a screenshot limit needs a screenshot folder";
        return;
    }
    if (!options_.shot_dir.empty()) {
        if (!qilin::rt::valid_file_path(options_.shot_dir)) {
            error_ = "invalid folder for pictures";
            return;
        }
        std::error_code ec;
        auto directory = std::filesystem::absolute(options_.shot_dir, ec);
        if (ec) {
            error_ = "cannot resolve the folder for pictures " + qilin::utf8_path(options_.shot_dir);
            return;
        }
        options_.shot_dir = std::move(directory);
        std::filesystem::create_directories(options_.shot_dir, ec);
        if (ec) {
            error_ = "cannot make the folder for pictures " + qilin::utf8_path(options_.shot_dir);
            return;
        }
    }
    if (options_.shot_index) {
        const auto path = options_.shot_dir / "shots.csv";
        std::filesystem::path hashes;
        if (!options_.hashes.empty() && options_.hashes != "1") {
            try {
                hashes = qilin::native_path(options_.hashes);
            } catch (const std::runtime_error&) {
                error_ = "invalid path for picture hashes";
                return;
            }
            if (!qilin::rt::valid_file_path(hashes)) {
                error_ = "invalid path for picture hashes";
                return;
            }
            std::error_code hash_error, index_error;
            const auto hash_target = std::filesystem::weakly_canonical(hashes, hash_error);
            const auto index = std::filesystem::weakly_canonical(path, index_error);
            if (!hash_error && !index_error && hash_target == index) {
                error_ = "picture hashes and the screenshot index need different files";
                return;
            }
        }
        std::error_code ec;
        if (!qilin::rt::write_new_file_atomically(path, "frame,file,width,height,hash,kind,bytes,crc32\n", &ec)) {
            error_ = "cannot create the screenshot index " + qilin::utf8_path(path) + " (" + ec.message() + ")";
            return;
        }
        if (!hashes.empty() && std::filesystem::equivalent(hashes, path, ec)) {
            std::filesystem::remove(path, ec);
            error_ = "picture hashes and the screenshot index need different files";
            return;
        }
        index_.open(path, std::ios::binary | std::ios::app);
        if (!index_) {
            error_ = "cannot append to the screenshot index " + qilin::utf8_path(path);
            return;
        }
    }
    if (!options_.hashes.empty() && options_.hashes != "1") {
        try {
            const auto path = qilin::native_path(options_.hashes);
            if (qilin::rt::valid_file_path(path)) {
                std::error_code ec;
                const auto status = std::filesystem::status(path, ec);
                if ((!ec && std::filesystem::is_regular_file(status)) || status.type() == std::filesystem::file_type::not_found)
                    out_.open(path, std::ios::trunc);
            }
        } catch (const std::runtime_error&) {
            error_ = "invalid path for picture hashes";
            return;
        }
        if (!out_.is_open()) error_ = "cannot write the hash file " + options_.hashes;
    }
}

bool Capture::wants(uint64_t frame, bool shots) const {
    if (hashing() && (options_.hash_frames.empty() || options_.hash_frames.contains_normalized(frame))) return true;
    return !options_.shot_dir.empty() && !shot_limit_exceeded_.load(std::memory_order_relaxed) &&
           (shots || options_.shot_frames.contains_normalized(frame));
}

uint64_t Capture::picture(uint64_t frame, uint32_t width, uint32_t height, std::span<const uint8_t> rgba,
                          std::span<const std::string> shots, bool return_hash) {
    const std::lock_guard l(lock_);
    if (!width || !height || rgba.size() % 4 != 0 || uint64_t(width) * height != rgba.size() / 4) {
        output_failed_ = true;
        log_("frame " + std::to_string(frame) + ": the picture does not match its size");
        return 0;
    }
    const bool write_hash = hashing() && (options_.hash_frames.empty() || options_.hash_frames.contains_normalized(frame));
    const bool capture_shots = !options_.shot_dir.empty() && !shot_limit_exceeded_.load(std::memory_order_relaxed);
    const bool by_frame = capture_shots && options_.shot_frames.contains_normalized(frame);
    const bool saved_hash = write_hash || return_hash;
    const uint64_t hash = saved_hash || (index_.is_open() && capture_shots && (by_frame || !shots.empty())) ? picture_hash(rgba) : 0;
    if (write_hash) {
        const std::string line = hash_line(frame, hash, width, height, count_colors(rgba));
        if (out_.is_open()) {
            out_ << line << '\n';
            out_.flush();  // (a run that crashes keeps what it had)
            if (!out_) {
                output_failed_ = true;
                log_("cannot continue writing the hash file " + options_.hashes);
                out_.close();
                log_("hash " + line);
            }
        } else {
            log_("hash " + line);
        }
    }
    if (capture_shots) {
        if (by_frame && !shots.empty() && std::ranges::none_of(shots, &std::string::empty)) {
            std::vector<std::string> names(shots.begin(), shots.end());
            names.emplace_back();
            write_pngs(names, frame, width, height, rgba, hash);
        } else if (!shots.empty()) {
            write_pngs(shots, frame, width, height, rgba, hash);
        } else if (by_frame) {
            const std::string unnamed;
            write_pngs(std::span(&unnamed, 1), frame, width, height, rgba, hash);
        }
    }
    return saved_hash ? hash : 0;
}

void Capture::write_pngs(std::span<const std::string> names, uint64_t frame, uint32_t width, uint32_t height,
                         std::span<const uint8_t> rgba, uint64_t hash) {
    std::vector<uint8_t> png;
    uint32_t encoded_crc = 0;
    const uint64_t projected_bytes = options_.shot_byte_limit ? qilin::host::rgb_png_size(rgba, width, height) : 0;
    const auto complete = [&] {
        if (options_.shot_limit) ++shots_written_;
        if (options_.shot_byte_limit) shot_bytes_written_ += projected_bytes;
    };
    char by_frame[32];
    std::snprintf(by_frame, sizeof by_frame, "frame_%08llu", static_cast<unsigned long long>(frame));
    std::set<std::string_view> written;
    for (const auto& name : names) {
        if (!name.empty() && !valid_script_name(name)) {
            output_failed_ = true;
            log_("frame " + std::to_string(frame) + ": invalid screenshot name");
            continue;
        }
        const std::string_view stem = name.empty() ? std::string_view(by_frame) : std::string_view(name);
        if (names.size() > 1 && written.contains(stem)) continue;
        const bool reached_count = options_.shot_limit && shots_written_ == options_.shot_limit;
        const bool reached_bytes = options_.shot_byte_limit && projected_bytes > options_.shot_byte_limit - shot_bytes_written_;
        if (reached_count || reached_bytes) {
            shot_limit_exceeded_ = true;
            output_failed_ = true;
            log_("frame " + std::to_string(frame) + ": screenshot " + (reached_count ? "count" : "byte") + " limit reached");
            return;
        }
        const auto file = options_.shot_dir / (std::string(stem) + ".png");
        if (names.size() == 1) {
            qilin::host::PngChecksum encoded;
            if (!qilin::host::replace_capture(file, [&](std::FILE* staged) {
                    return qilin::host::write_rgb_png(staged, rgba, width, height, index_.is_open() ? &encoded : nullptr);
                })) {
                output_failed_ = true;
                log_("cannot write " + qilin::utf8_path(file));
            } else {
                complete();
                record_png(stem, frame, width, height, hash, !name.empty(), encoded.bytes, encoded.crc32);
            }
            return;
        }
        if (png.empty()) {
            png = qilin::host::png_rgb(rgba, width, height);
            if (png.empty()) {
                output_failed_ = true;
                log_("frame " + std::to_string(frame) + ": cannot encode the picture");
                return;
            }
            if (index_.is_open()) encoded_crc = qilin::host::capture_crc32(png);
        }
        const std::string_view bytes(reinterpret_cast<const char*>(png.data()), png.size());
        if (!qilin::rt::write_file_atomically(file, bytes)) {
            output_failed_ = true;
            log_("cannot write " + qilin::utf8_path(file));
        } else {
            complete();
            written.insert(stem);
            record_png(stem, frame, width, height, hash, !name.empty(), png.size(), encoded_crc);
        }
    }
}

void Capture::record_png(std::string_view stem, uint64_t frame, uint32_t width, uint32_t height,
                         uint64_t hash, bool named, size_t encoded_size, uint32_t encoded_crc) {
    if (!index_.is_open()) return;
    char hash_text[17];
    char crc_text[9];
    std::snprintf(hash_text, sizeof hash_text, "%016llX", static_cast<unsigned long long>(hash));
    std::snprintf(crc_text, sizeof crc_text, "%08X", static_cast<unsigned>(encoded_crc));
    index_ << frame << ',' << stem << ".png," << width << ',' << height << ',' << hash_text
           << ',' << (named ? "named" : "numbered") << ',' << encoded_size << ',' << crc_text << '\n';
    index_.flush();
    if (!index_) {
        output_failed_ = true;
        log_("cannot continue writing the screenshot index");
        index_.close();
    }
}

}  // namespace nx::replay
