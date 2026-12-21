// PNG screenshots and tar archives for local captures and reports.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

// An RGBA8 picture as a PNG (8-bit RGB; the alpha is dropped). Stored, not
// compressed: a capture is a few frames, and the archive is what gets sent.
// Returns an empty result if the input is invalid or memory for the PNG is unavailable.
std::vector<uint8_t> png_rgb(std::span<const uint8_t> rgba, uint32_t width, uint32_t height);
size_t rgb_png_size(std::span<const uint8_t> rgba, uint32_t width, uint32_t height);
// CRC-32 of the complete encoded file, for detecting capture mix-ups and accidental changes.
uint32_t capture_crc32(std::span<const uint8_t> encoded);
struct PngChecksum { size_t bytes = 0; uint32_t crc32 = 0; };
// Emit the same PNG to a file using a row-sized pixel buffer and a fixed write buffer.
bool write_rgb_png(std::FILE* out, std::span<const uint8_t> rgba, uint32_t width, uint32_t height,
                   PngChecksum* checksum = nullptr);
// Stream a texture dump with alpha retained.
bool write_rgba_png(std::FILE* out, std::span<const uint8_t> rgba, uint32_t width, uint32_t height);

// A unique basename for a capture, including a human-readable local timestamp.
std::string capture_archive_name();

// Write and close a sibling temporary before replacing the destination file.
bool replace_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit);
// Publish a new capture without replacing an existing file or link.
bool create_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit);

// A tar archive (ustar), written file by file. Only close() publishes a completed
// archive, and it refuses to overwrite an existing archive. Closing ends all
// additions and preserves the result for any subsequent calls to close().
class TarWriter {
public:
    explicit TarWriter(const std::filesystem::path& file);
    ~TarWriter();
    TarWriter(const TarWriter&) = delete;
    TarWriter& operator=(const TarWriter&) = delete;

    // Paths use /, must fit ustar's name fields, and must identify distinct files.
    void add(const std::string& name, const void* data, size_t size);
    // An unavailable or interrupted source is skipped when possible.
    // A failed archive write or rollback stops publication.
    bool add_file(const std::string& name, const std::filesystem::path& file);
    bool close();  // the end marker; true if everything was written
    bool ok() const { return ok_; }

private:
    bool header(const std::string& name, uint64_t size);
    bool pad(uint64_t size);
    std::filesystem::path file_;
    std::filesystem::path temporary_;
    std::set<std::string, std::less<>> members_;
    std::FILE* out_ = nullptr;
    bool ok_ = false;
};

}  // namespace qilin::host
