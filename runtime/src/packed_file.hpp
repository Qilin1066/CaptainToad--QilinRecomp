#pragma once
// The game's packed files (SZS: "Yaz0", see nx/game/szs.h for the format) looked at from outside: whether one is whole,
// without unpacking it, and a plain unpacker for the small ones. Neither reads or writes outside what it is given,
// whatever the file says.
#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

namespace nx {

// Follows a packed file, given in pieces, and says whether it holds all it promises.
class PackedCheck {
public:
    void feed(std::span<const uint8_t> piece) {
        const uint8_t* p = piece.data();
        const uint8_t* const end = p + piece.size();
        for (; head_ < 16 && p != end; ++p, ++head_) {
            if (head_ < 4 && *p != uint8_t("Yaz0"[head_])) foreign_ = true;
            if (head_ >= 4 && head_ < 8) size_ = size_ << 8 | *p;
        }
        if (foreign_ || broken_) return;
        while (p != end && made_ < size_) {
            if (!bits_ && !step_ && end - p >= 25 && size_ - made_ >= 8 * 273) {  // (a whole group: nothing to look for)
                uint32_t flags = *p++;
                if (flags == 0xFF) {
                    p += 8, made_ += 8;
                    continue;
                }
                // From copy to copy: the bytes between them say nothing.
                uint64_t made = made_;
                int seen = 0;
                for (uint32_t copies = ~flags & 0xFF; copies;) {
                    const int at = std::countl_zero(copies) - 24;
                    copies &= ~(0x80u >> at);
                    p += at - seen, made += uint32_t(at - seen), seen = at + 1;
                    const uint32_t high = p[0], distance = ((high & 0xF) << 8 | p[1]) + 1;
                    if (distance > made) return void(broken_ = true);
                    const uint32_t shorter = (high >> 4) + 2, longer = p[2] + 0x12u, is_long = high < 0x10;
                    made += is_long ? longer : shorter, p += 2 + is_long;
                }
                p += 8 - seen, made_ = made + uint32_t(8 - seen);
                continue;
            }
            const uint32_t byte = *p++;
            if (step_ == 1) {
                if ((uint64_t(high_ & 0xF) << 8 | byte) + 1 > made_) return void(broken_ = true);
                if (high_ >> 4) made_ += (high_ >> 4) + 2, step_ = 0;
                else step_ = 2;
            } else if (step_ == 2) {
                made_ += byte + 0x12u, step_ = 0;
            } else if (!bits_) {
                flags_ = byte, bits_ = 8;
            } else {
                --bits_;
                if (flags_ >> bits_ & 1) ++made_;
                else high_ = byte, step_ = 1;
            }
        }
    }
    // At the file's end: null, or what is wrong with it.
    const char* problem() const {
        if (foreign_ || head_ < 4) return "it isn't one of the game's packed files";
        if (broken_) return "its data is damaged";
        if (head_ < 16 || made_ < size_) return "its end is missing";
        return nullptr;
    }

private:
    uint64_t made_ = 0;
    uint32_t size_ = 0, flags_ = 0, high_ = 0;
    int head_ = 0, bits_ = 0, step_ = 0;
    bool foreign_ = false, broken_ = false;
};

// A whole packed file's contents; nothing when it is damaged or says it is larger than `most`.
inline std::optional<std::vector<uint8_t>> unpack_file(std::span<const uint8_t> in, size_t most) {
    if (in.size() < 16 || std::memcmp(in.data(), "Yaz0", 4) != 0) return std::nullopt;
    const size_t size = size_t(in[4]) << 24 | size_t(in[5]) << 16 | size_t(in[6]) << 8 | in[7];
    if (size > most) return std::nullopt;
    std::vector<uint8_t> out;
    out.reserve(size);
    size_t at = 16;
    uint32_t flags = 0, bits = 0;
    while (out.size() < size) {
        if (at >= in.size()) return std::nullopt;
        if (!bits) {
            flags = in[at++], bits = 8;
            continue;
        }
        if (flags >> --bits & 1) {
            out.push_back(in[at++]);
            continue;
        }
        if (in.size() - at < 2) return std::nullopt;
        const size_t distance = (size_t(in[at] & 0xF) << 8 | in[at + 1]) + 1;
        size_t n = (in[at] >> 4) + 2u;
        at += 2;
        if (n == 2) {
            if (at >= in.size()) return std::nullopt;
            n = in[at++] + 0x12u;
        }
        if (distance > out.size()) return std::nullopt;
        for (; n && out.size() < size; --n) out.push_back(out[out.size() - distance]);
    }
    return out;
}

}  // namespace nx
