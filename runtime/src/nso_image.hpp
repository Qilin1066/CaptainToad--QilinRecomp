#pragma once
// Reading an NSO module (the ExeFS's main, sdk) into memory: header, LZ4 segments.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace nx { struct ModuleInfo; }

namespace nx::nso {

inline constexpr std::size_t kHeaderBytes = 0x100;

struct Segment {
    uint32_t file_offset = 0, memory_offset = 0, size = 0, compressed_size = 0;
    bool compressed = false;
    bool hashed = false;                // the header gives the SHA-256 of what it unpacks to:
    std::array<uint8_t, 32> hash{};
};

struct Header {
    Segment text, ro, data;
    uint32_t bss_size = 0;
};

// Parses the 0x100-byte header. False when it is not an NSO.
bool parse_header(std::span<const uint8_t> file, Header& out);
bool matches_module(const Header& header, const ModuleInfo& module);
// Checks segment extents without reading or allocating any segment data.
const char* layout_problem(const Header& header, uint64_t file_size, uint64_t image_size);

// Decompresses one LZ4 block (no frame) into `out`. False when the input is malformed or does not fill `out`
// exactly.
bool lz4_block(std::span<const uint8_t> in, std::span<uint8_t> out);

// Writes the module's text, ro and data into `image` (module-relative: image[0] is the module base). `image` must
// hold data.memory_offset + data.size bytes. Returns "" or what went wrong.
std::string load(std::span<const uint8_t> file, std::span<uint8_t> image);

// Like load(), but reads just the segment data. The reader must fill the
// given span or report failure. Uncompressed segments go directly to image.
using SegmentReader = bool (*)(void*, uint64_t, std::span<uint8_t>);
std::string load(const Header& header, uint64_t file_size, std::span<uint8_t> image, SegmentReader read, void* context);

}  // namespace nx::nso
