#include "nso_image.hpp"

#include <cstring>

namespace nx::nso {

namespace {

uint32_t u32(std::span<const uint8_t> b, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

}  // namespace

bool parse_header(std::span<const uint8_t> file, Header& out) {
    if (file.size() < 0x100 || std::memcmp(file.data(), "NSO0", 4) != 0) return false;
    const uint32_t flags = u32(file, 0xC);
    Segment* segs[3] = {&out.text, &out.ro, &out.data};
    for (int k = 0; k < 3; k++) {
        Segment& s = *segs[k];
        s.file_offset = u32(file, 0x10 + 0x10 * size_t(k));
        s.memory_offset = u32(file, 0x14 + 0x10 * size_t(k));
        s.size = u32(file, 0x18 + 0x10 * size_t(k));
        s.compressed_size = u32(file, 0x60 + 4 * size_t(k));
        s.compressed = (flags >> k) & 1;
    }
    out.bss_size = u32(file, 0x3C);
    return true;
}

bool lz4_block(std::span<const uint8_t> in, std::span<uint8_t> out) {
    size_t ip = 0, op = 0;
    const size_t n = in.size(), m = out.size();
    auto length = [&](size_t base, size_t& len) {
        len = base;
        if (base != 15) return true;
        for (;;) {
            if (ip >= n) return false;
            const uint8_t b = in[ip++];
            len += b;
            if (b != 255) return true;
        }
    };
    while (ip < n) {
        const uint8_t token = in[ip++];
        size_t lit = 0;
        if (!length(token >> 4, lit) || lit > n - ip || lit > m - op) return false;
        std::memcpy(out.data() + op, in.data() + ip, lit);
        ip += lit, op += lit;
        if (ip == n) break;  // the last sequence has literals only
        if (n - ip < 2) return false;
        const size_t offset = size_t(in[ip]) | size_t(in[ip + 1]) << 8;
        ip += 2;
        size_t match = 0;
        if (!length(token & 15, match)) return false;
        match += 4;
        if (offset == 0 || offset > op || match > m - op) return false;
        for (size_t k = 0; k < match; k++, op++) out[op] = out[op - offset];  // may overlap: byte by byte
    }
    return op == m;
}

std::string load(std::span<const uint8_t> file, std::span<uint8_t> image) {
    Header h;
    if (!parse_header(file, h)) return "not an NSO";
    for (const Segment* s : {&h.text, &h.ro, &h.data}) {
        const uint32_t stored = s->compressed ? s->compressed_size : s->size;
        if (uint64_t(s->file_offset) + stored > file.size()) return "segment past the end of the file";
        if (uint64_t(s->memory_offset) + s->size > image.size()) return "segment past the end of the image";
        auto src = file.subspan(s->file_offset, stored);
        auto dst = image.subspan(s->memory_offset, s->size);
        if (s->compressed) {
            if (!lz4_block(src, dst)) return "bad LZ4 data";
        } else {
            std::memcpy(dst.data(), src.data(), s->size);
        }
    }
    return "";
}

}  // namespace nx::nso
