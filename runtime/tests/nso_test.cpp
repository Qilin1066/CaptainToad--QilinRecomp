// The NSO reader (runtime/src/nso_image.cpp) on data made here: LZ4 blocks, malformed input, a whole module.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "nso_image.hpp"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }

}  // namespace

int main() {
    using namespace nx::nso;
    // "abcd" as literals, then a match of 8 at offset 4 (overlapping), then "!!!!!" as the last literals.
    const std::vector<uint8_t> block = {0x44, 'a', 'b', 'c', 'd', 0x04, 0x00, 0x50, '!', '!', '!', '!', '!'};
    std::vector<uint8_t> out(17);
    check(lz4_block(block, out), "lz4: valid block");
    check(std::memcmp(out.data(), "abcdabcdabcd!!!!!", 17) == 0, "lz4: contents");

    std::vector<uint8_t> small(16);
    check(!lz4_block(block, small), "lz4: output too small is refused");
    std::vector<uint8_t> big(18);
    check(!lz4_block(block, big), "lz4: output not filled is refused");
    std::vector<uint8_t> bad = block;
    bad[5] = 0x20;  // offset 32: before the start
    check(!lz4_block(bad, out), "lz4: offset before the start is refused");
    const std::vector<uint8_t> cut(block.begin(), block.begin() + 6);
    check(!lz4_block(cut, out), "lz4: truncated block is refused");

    // A long literal run (length byte continuation): 15 + 255 + 10 = 280 bytes.
    std::vector<uint8_t> lit = {0xF0, 255, 10};
    for (int k = 0; k < 280; k++) lit.push_back(uint8_t(k));
    std::vector<uint8_t> lit_out(280);
    check(lz4_block(lit, lit_out) && lit_out[279] == uint8_t(279), "lz4: long literal run");

    // A module: text compressed (the block above), ro and data stored.
    std::vector<uint8_t> file(0x100);
    std::memcpy(file.data(), "NSO0", 4);
    put32(file, 0xC, 1);  // text compressed
    const uint32_t text_at = 0x100, ro_at = text_at + uint32_t(block.size()), data_at = ro_at + 4;
    put32(file, 0x10, text_at), put32(file, 0x14, 0), put32(file, 0x18, 17);
    put32(file, 0x20, ro_at), put32(file, 0x24, 0x1000), put32(file, 0x28, 4);
    put32(file, 0x30, data_at), put32(file, 0x34, 0x2000), put32(file, 0x38, 4);
    put32(file, 0x3C, 0x100);
    put32(file, 0x60, uint32_t(block.size())), put32(file, 0x64, 4), put32(file, 0x68, 4);
    file.insert(file.end(), block.begin(), block.end());
    for (uint8_t b : {'r', 'o', 'r', 'o', 'd', 'a', 't', 'a'}) file.push_back(b);
    Header h;
    check(parse_header(file, h) && h.text.compressed && !h.ro.compressed && h.bss_size == 0x100, "nso: header");
    std::vector<uint8_t> image(0x2004);
    check(load(file, image).empty(), "nso: load");
    check(std::memcmp(image.data(), "abcdabcdabcd!!!!!", 17) == 0, "nso: text");
    check(std::memcmp(image.data() + 0x1000, "roro", 4) == 0 && std::memcmp(image.data() + 0x2000, "data", 4) == 0,
          "nso: ro and data");
    std::vector<uint8_t> short_image(0x2003);
    check(!load(file, short_image).empty(), "nso: image too small is refused");
    file[0] = 'X';
    check(!load(file, image).empty(), "nso: not an NSO is refused");

    if (failures) return 1;
    std::printf("ok\n");
    return 0;
}
