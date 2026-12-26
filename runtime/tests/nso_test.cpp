// The NSO reader (runtime/src/nso_image.cpp) on data made here: LZ4 blocks, malformed input, a whole module.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "nso_image.hpp"
#include "function_symbols.hpp"
#include "module_tables.hpp"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }

void check_long_match(size_t offset, size_t match) {
    const uint8_t token = uint8_t((std::min(offset, size_t{15}) << 4) | std::min(match - 4, size_t{15}));
    std::vector<uint8_t> block{token};
    const auto extension = [&](size_t length) {
        if (length < 15) return;
        length -= 15;
        while (length >= 255) {
            block.push_back(255);
            length -= 255;
        }
        block.push_back(uint8_t(length));
    };
    extension(offset);
    for (size_t i = 0; i < offset; ++i) block.push_back(uint8_t(i % 251));
    block.push_back(uint8_t(offset));
    block.push_back(uint8_t(offset >> 8));
    extension(match - 4);
    block.insert(block.end(), {0x50, '!', '!', '!', '!', '!'});
    std::vector<uint8_t> decoded(offset + match + 5);
    bool exact = nx::nso::lz4_block(block, decoded);
    for (size_t i = 0; i < offset + match; ++i) exact &= decoded[i] == uint8_t((i % offset) % 251);
    check(exact && decoded.back() == '!', "lz4: repeated matches and trailing literals keep their exact bytes");
}

// The block format's own rules, a byte at a time: what the reader must take, refuse and write.
bool plain_lz4(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, size_t size) {
    out.clear();
    size_t at = 0;
    const auto more = [&](size_t& length) {
        if (length != 15) return true;
        for (uint8_t b = 255; b == 255; length += b) {
            if (at == in.size()) return false;
            b = in[at++];
        }
        return true;
    };
    while (at < in.size()) {
        const uint8_t token = in[at++];
        size_t literals = token >> 4, match = token & 15;
        if (!more(literals)) return false;
        for (; literals; --literals) {
            if (at == in.size() || out.size() == size) return false;
            out.push_back(in[at++]);
        }
        if (at == in.size()) break;
        if (in.size() - at < 2) return false;
        const size_t back = in[at] + in[at + 1] * 256u;
        at += 2;
        if (!more(match) || !back || back > out.size()) return false;
        for (match += 4; match; --match) {
            if (out.size() == size) return false;
            out.push_back(out[out.size() - back]);
        }
    }
    return out.size() == size;
}

// Valid blocks at random, then the same with bytes changed or cut off: the same answer and the same bytes as above, and
// nothing written outside the output.
void random_blocks() {
    uint32_t seed = 20261225;
    const auto next = [&](uint32_t below) {
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        return seed % below;
    };
    int wrong = 0, taken = 0, refused = 0;
    for (int round = 0; round < 20000; ++round) {
        std::vector<uint8_t> block;
        size_t size = 0;
        const auto extend = [&](size_t length) {
            if (length < 15) return;
            for (length -= 15; length >= 255; length -= 255) block.push_back(255);
            block.push_back(uint8_t(length));
        };
        for (uint32_t sequences = next(6), k = 0; k <= sequences; ++k) {
            const bool last = k == sequences;
            const size_t literals = (size ? 0 : 1) + (next(8) ? next(20) : next(600));
            const size_t match = last ? 0 : next(8) ? next(24) : next(700);
            block.push_back(uint8_t(std::min<size_t>(literals, 15) << 4 | std::min<size_t>(match, 15)));
            extend(literals);
            for (size_t n = 0; n < literals; ++n) block.push_back(uint8_t(next(256)));
            size += literals;
            if (last) break;
            const uint32_t back = 1 + next(uint32_t(next(2) ? std::min<size_t>(size, 9) : size));
            block.push_back(uint8_t(back)), block.push_back(uint8_t(back >> 8));
            extend(match);
            size += match + 4;
        }
        if (round % 4 == 1) block[next(uint32_t(block.size()))] = uint8_t(next(256));
        if (round % 4 == 2) block.resize(next(uint32_t(block.size())));
        if (round % 4 == 3) size += next(2) ? 1 : size_t(0) - 1;
        std::vector<uint8_t> expected, got(size + 32, 0xA5);
        const bool valid = plain_lz4(block, expected, size);
        const bool ok = nx::nso::lz4_block(block, std::span(got).subspan(16, size));
        wrong += ok != valid || (ok && !std::equal(expected.begin(), expected.end(), got.begin() + 16));
        for (size_t k = 0; k < 16; ++k) wrong += got[k] != 0xA5 || got[size + 16 + k] != 0xA5;
        (valid ? taken : refused)++;
    }
    check(!wrong && taken > 5000 && refused > 5000, "lz4: random blocks, whole and damaged, as a plain reader has them");
}

}  // namespace

int main() {
    random_blocks();
    using namespace nx::nso;
    const nx::Symbol first{"first", 4, 4, 2, 1, 0};
    const std::array symbols = {
        nx::Symbol{"future", 32, 4, 2, 1, 0}, first,
        nx::Symbol{"alias", 4, 4, 2, 1, 0},
        nx::Symbol{"imported", 8, 0, 2, 1, 1},
        nx::Symbol{"data", 16, 4, 1, 1, 0},
    };
    const nx::detail::FunctionSymbols functions(symbols);
    check(!functions.preceding(0) && functions.preceding(4) == &symbols[1] &&
          functions.preceding(30) == &symbols[1] && functions.preceding(32) == &symbols[0],
          "function names keep the earliest alias and ignore imports and data symbols");
    nx::FuncEntry entry{0, [](nx::CPU&) {}};
    nx::Reloc relocation{0x80, nx::R_AARCH64_GLOB_DAT, 0, 0};
    nx::ModuleInfo info{};
    info.text_size = 32;
    info.funcs = &entry;
    info.func_count = 1;
    info.relocs = &relocation;
    info.reloc_count = 1;
    info.symbols = symbols.data();
    info.symbol_count = symbols.size();
    check(!nx::detail::check_module_tables(info, 0x100), "module metadata accepts a valid dispatch and relocation");
    entry.offset = 32;
    check(nx::detail::check_module_tables(info, 0x100) != nullptr, "dispatch entries must be inside the text");
    entry.offset = 0;
    relocation.sym = uint32_t(symbols.size());
    check(nx::detail::check_module_tables(info, 0x100) != nullptr, "a relocation must name an existing symbol");
    relocation.type = nx::R_AARCH64_RELATIVE;
    relocation.offset = 0xfc;
    check(nx::detail::check_module_tables(info, 0x100) != nullptr, "relocation storage must fit inside the mapped module");
    relocation.offset = 0x80;
    std::array<uint32_t, 2> left_out{4, 28};
    info.left_out = left_out.data(), info.left_out_count = left_out.size();
    check(!nx::detail::check_module_tables(info, 0x100), "a list of functions left out is accepted");
    for (const std::array<uint32_t, 2> wrong : {std::array<uint32_t, 2>{28, 4}, {4, 4}, {4, 32}, {4, 6}}) {
        left_out = wrong;
        check(nx::detail::check_module_tables(info, 0x100) != nullptr, "one out of order, twice, past the text or inside an instruction is not");
    }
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
    check_long_match(1, 8500);
    check_long_match(3, 8500);
    check_long_match(257, 8500);
    check_long_match(257, 128);
    auto aliased = block;
    aliased.resize(30);
    check(!lz4_block(std::span(aliased).first(block.size()), std::span(aliased).subspan(3, 17)),
          "lz4: refuses overlapping input and output");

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
    check(!h.text.hashed && !h.ro.hashed && !h.data.hashed, "nso: no hashes promised");
    std::vector<uint8_t> with_hashes(file);
    put32(with_hashes, 0xC, 1 | 1 << 4), with_hashes[0xC0] = 7, with_hashes[0xDF] = 9, with_hashes[0xE0] = 1;
    Header hashed;
    check(parse_header(with_hashes, hashed) && !hashed.text.hashed && hashed.ro.hashed && !hashed.data.hashed &&
              hashed.ro.hash.front() == 7 && hashed.ro.hash.back() == 9 && hashed.data.hash.front() == 1,
          "nso: each segment's own hash");
    nx::ModuleInfo known{};
    known.text_size = 17;
    known.ro = 0x1000;
    known.ro_size = 4;
    known.data = 0x2000;
    known.data_size = 4;
    check(matches_module(h, known) && !matches_module(h, info) && !layout_problem(h, file.size(), 0x2004),
          "nso: a preflight inspection checks the module layout without allocating the image");
    check(layout_problem(h, file.size() - 1, 0x2004) && layout_problem(h, file.size(), 0x2003),
          "nso: a preflight inspection catches truncated files and insufficient image ranges");
    std::vector<uint8_t> image(0x2004);
    check(load(file, image).empty(), "nso: load");
    check(std::memcmp(image.data(), "abcdabcdabcd!!!!!", 17) == 0, "nso: text");
    check(std::memcmp(image.data() + 0x1000, "roro", 4) == 0 && std::memcmp(image.data() + 0x2000, "data", 4) == 0,
          "nso: ro and data");
    struct ReadFixture {
        std::span<const uint8_t> file;
        std::span<uint8_t> image;
        std::vector<uint64_t> offsets;
        bool direct_data_read = false;
    };
    std::vector<uint8_t> streamed(image.size());
    ReadFixture fixture{file, streamed, {}};
    const auto read_segment = [](void* context, uint64_t offset, std::span<uint8_t> destination) {
        auto& in = *static_cast<ReadFixture*>(context);
        in.offsets.push_back(offset);
        if (destination.data() == in.image.data() + 0x2000) in.direct_data_read = true;
        if (offset > in.file.size() || destination.size() > in.file.size() - offset) return false;
        std::memcpy(destination.data(), in.file.data() + offset, destination.size());
        return true;
    };
    check(load(h, file.size(), streamed, read_segment, &fixture).empty() && streamed == image &&
          fixture.offsets == std::vector<uint64_t>({text_at, ro_at, data_at}) && fixture.direct_data_read,
          "nso: streaming reads only the segments and writes raw data into the final image");
    fixture.offsets.clear();
    check(!load(h, file.size() - 1, streamed, read_segment, &fixture).empty() && fixture.offsets.empty(),
          "nso: a short file is detected before issuing any segment reads");
    std::vector<uint8_t> short_image(0x2003, 0x29);
    check(!load(file, short_image).empty() && std::ranges::all_of(short_image, [](uint8_t b) { return b == 0x29; }),
          "nso: all segment bounds are checked before writing");
    put32(file, 0x24, 16);
    check(!load(file, image).empty(), "nso: overlapping destination segments are refused");
    file[0] = 'X';
    check(!load(file, image).empty(), "nso: not an NSO is refused");

    if (failures) return 1;
    std::printf("ok\n");
    return 0;
}
