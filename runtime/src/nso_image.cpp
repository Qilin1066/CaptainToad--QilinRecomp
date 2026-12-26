#include "nso_image.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <stdexcept>
#include <vector>

#include <nx/module.h>

#include "qilin/rt/bytes.hpp"

namespace nx::nso {

namespace {

uint32_t u32(std::span<const uint8_t> b, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

}  // namespace

bool parse_header(std::span<const uint8_t> file, Header& out) {
    if (file.size() < kHeaderBytes || std::memcmp(file.data(), "NSO0", 4) != 0) return false;
    const uint32_t flags = u32(file, 0xC);
    Segment* segs[3] = {&out.text, &out.ro, &out.data};
    for (int k = 0; k < 3; k++) {
        Segment& s = *segs[k];
        s.file_offset = u32(file, 0x10 + 0x10 * size_t(k));
        s.memory_offset = u32(file, 0x14 + 0x10 * size_t(k));
        s.size = u32(file, 0x18 + 0x10 * size_t(k));
        s.compressed_size = u32(file, 0x60 + 4 * size_t(k));
        s.compressed = (flags >> k) & 1;
        s.hashed = (flags >> (3 + k)) & 1;
        std::memcpy(s.hash.data(), file.data() + 0xA0 + 0x20 * size_t(k), s.hash.size());
    }
    out.bss_size = u32(file, 0x3C);
    return true;
}

bool matches_module(const Header& h, const ModuleInfo& module) {
    return h.text.memory_offset == module.text && h.text.size == module.text_size &&
           h.ro.memory_offset == module.ro && h.ro.size == module.ro_size &&
           h.data.memory_offset == module.data && h.data.size == module.data_size;
}

const char* layout_problem(const Header& h, uint64_t file_size, uint64_t image_size) {
    const std::array segments{&h.text, &h.ro, &h.data};
    for (const Segment* s : segments) {
        const uint32_t stored = s->compressed ? s->compressed_size : s->size;
        if (uint64_t(s->file_offset) + stored > file_size) return "segment past the end of the file";
        if (uint64_t(s->memory_offset) + s->size > image_size) return "segment past the end of the image";
    }
    for (size_t i = 0; i < segments.size(); ++i) {
        const Segment& a = *segments[i];
        for (size_t j = 0; j < i; ++j) {
            const Segment& b = *segments[j];
            if (a.size && b.size && a.memory_offset < uint64_t(b.memory_offset) + b.size &&
                b.memory_offset < uint64_t(a.memory_offset) + a.size)
                return "module segments overlap in memory";
        }
    }
    return nullptr;
}

bool lz4_block(std::span<const uint8_t> in, std::span<uint8_t> out) {
    if (qilin::rt::overlap(in, out)) return false;
    size_t ip = 0, op = 0;
    const size_t n = in.size(), m = out.size();
    auto length = [&](size_t base, size_t limit, size_t& len) {
        len = base;
        if (len > limit) return false;
        if (base != 15) return true;
        for (;;) {
            if (ip >= n) return false;
            const uint8_t b = in[ip++];
            if (b > limit - len) return false;
            len += b;
            if (b != 255) return true;
        }
    };
    while (ip < n) {
        const uint8_t token = in[ip++];
        size_t lit = 0;
        if (!length(token >> 4, m - op, lit) || lit > n - ip) return false;
        if (lit) std::memcpy(out.data() + op, in.data() + ip, lit);
        ip += lit, op += lit;
        if (ip == n) break;  // the last sequence has literals only
        if (n - ip < 2) return false;
        const size_t offset = size_t(in[ip]) | size_t(in[ip + 1]) << 8;
        ip += 2;
        size_t match = 0;
        if (!offset || offset > op || m - op < 4 || !length(token & 15, m - op - 4, match)) return false;
        match += 4;
        uint8_t* destination = out.data() + op;
        if (offset == 1) {
            std::memset(destination, destination[-1], match);
        } else {
            // For an overlapping match, each copied prefix is a valid source
            // for the next repetition. Every individual memcpy is disjoint.
            size_t copied = std::min(offset, match);
            std::memcpy(destination, destination - offset, copied);
            while (copied < match) {
                const size_t chunk = std::min(copied, match - copied);
                std::memcpy(destination + copied, destination, chunk);
                copied += chunk;
            }
        }
        op += match;
    }
    return op == m;
}

namespace {

template <typename Decode>
std::string load_segments(const Header& h, uint64_t file_size, std::span<uint8_t> image, Decode decode) {
    if (const char* problem = layout_problem(h, file_size, image.size())) return problem;
    const std::array segments{&h.text, &h.ro, &h.data};
    for (const Segment* s : segments) {
        if (const char* error = decode(*s, image.subspan(s->memory_offset, s->size))) return error;
    }
    return "";
}

}  // namespace

std::string load(std::span<const uint8_t> file, std::span<uint8_t> image) {
    Header h;
    if (!parse_header(file, h)) return "not an NSO";
    if (qilin::rt::overlap(file, image)) return "the NSO file and module image overlap";
    return load_segments(h, file.size(), image, [&](const Segment& s, std::span<uint8_t> dst) -> const char* {
        if (s.compressed) {
            if (!lz4_block(file.subspan(s.file_offset, s.compressed_size), dst)) return "bad LZ4 data";
        } else if (!dst.empty()) {
            std::memcpy(dst.data(), file.data() + s.file_offset, dst.size());
        }
        return nullptr;
    });
}

std::string load(const Header& header, uint64_t file_size, std::span<uint8_t> image, SegmentReader read, void* context) {
    if (!read) return "no NSO segment reader";
    std::vector<uint8_t> compressed;
    try {
        return load_segments(header, file_size, image, [&](const Segment& s, std::span<uint8_t> dst) -> const char* {
            if (!s.compressed) return dst.empty() || read(context, s.file_offset, dst) ? nullptr : "cannot read NSO segment";
            compressed.resize(s.compressed_size);
            if (!compressed.empty() && !read(context, s.file_offset, compressed)) return "cannot read compressed NSO segment";
            return lz4_block(compressed, dst) ? nullptr : "bad LZ4 data";
        });
    } catch (const std::bad_alloc&) {
        return "insufficient memory for compressed NSO segment";
    } catch (const std::length_error&) {
        return "compressed NSO segment is too large";
    }
}

}  // namespace nx::nso
