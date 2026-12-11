#pragma once
// Reading an NSO module (the ExeFS's main, sdk) into memory: header, LZ4 segments.
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace nx::nso {

struct Segment {
    uint32_t file_offset = 0, memory_offset = 0, size = 0, compressed_size = 0;
    bool compressed = false;
};

struct Header {
    Segment text, ro, data;
    uint32_t bss_size = 0;
};

// Parses the 0x100-byte header. False when it is not an NSO.
bool parse_header(std::span<const uint8_t> file, Header& out);

// Decompresses one LZ4 block (no frame) into `out`. False when the input is malformed or does not fill `out`
// exactly.
bool lz4_block(std::span<const uint8_t> in, std::span<uint8_t> out);

// Writes the module's text, ro and data into `image` (module-relative: image[0] is the module base). `image` must
// hold data.memory_offset + data.size bytes. Returns "" or what went wrong.
std::string load(std::span<const uint8_t> file, std::span<uint8_t> image);

}  // namespace nx::nso
