#pragma once
// The game's courses in the order of its book, by their names: from the game's own list (SystemData/StageList.szs, unpacked:
// an archive with one BYML file in it, in this order of bytes). What it says of itself isn't trusted: nothing is read
// outside of what is given. Used to read ahead the course that comes next (read_ahead.cpp).
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nx {

class CourseList {
public:
    // Every "StageName" of the list, in its order; the pages of the book that are only a picture are among them.
    static std::vector<std::string> read(std::span<const uint8_t> archive) {
        for (size_t at = 0; at + 16 <= archive.size(); at += 4)
            if (std::memcmp(archive.data() + at, "YB\2\0", 4) == 0) {
                CourseList list(archive.subspan(at));
                list.node(list.word(12), 0);
                return std::move(list.found_);
            }
        return {};
    }

private:
    explicit CourseList(std::span<const uint8_t> data) : data_(data) {}

    uint32_t word(uint64_t at) const {
        if (at + 4 > data_.size()) return 0;
        const uint8_t* const p = data_.data() + at;
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }
    // Entry `index` of the table of keys (`header` 4) or of strings (8).
    std::string_view text(uint32_t header, uint32_t index) const {
        const uint64_t table = word(header);
        if (index >= word(table) >> 8) return {};
        const uint64_t at = table + word(table + 4 + uint64_t(index) * 4);
        if (at >= data_.size()) return {};
        const char* const from = reinterpret_cast<const char*>(data_.data() + at);
        const void* const end = std::memchr(from, 0, data_.size() - size_t(at));
        return end ? std::string_view(from, size_t(static_cast<const char*>(end) - from)) : std::string_view{};
    }
    void node(uint64_t at, int depth) {
        if (depth > 6 || at < 16 || at + 4 > data_.size()) return;
        const uint8_t kind = data_[size_t(at)];
        const uint32_t count = std::min(word(at) >> 8, kMost);
        if (kind == kArray) {
            const uint64_t values = at + 4 + ((uint64_t(count) + 3) & ~uint64_t{3});
            for (uint32_t k = 0; k < count && values + uint64_t(k) * 4 + 4 <= data_.size(); ++k)
                value(data_[size_t(at + 4 + k)], {}, word(values + uint64_t(k) * 4), depth);
        } else if (kind == kHash) {
            for (uint32_t k = 0; k < count && at + 12 + uint64_t(k) * 8 <= data_.size(); ++k) {
                const uint32_t head = word(at + 4 + uint64_t(k) * 8);
                value(uint8_t(head >> 24), text(4, head & 0xFFFFFF), word(at + 8 + uint64_t(k) * 8), depth);
            }
        }
    }
    void value(uint8_t kind, std::string_view key, uint32_t what, int depth) {
        if (++looked_ > 64 * kMost) return;  // (a list that leads back into itself)
        if (kind == kArray || kind == kHash) node(what, depth + 1);
        else if (kind == kString && key == "StageName" && found_.size() < kMost)
            if (const std::string_view name = text(8, what); !name.empty() && name.size() < 200) found_.emplace_back(name);
    }

    static constexpr uint8_t kString = 0xA0, kArray = 0xC0, kHash = 0xC1;
    static constexpr uint32_t kMost = 1024;
    std::span<const uint8_t> data_;
    std::vector<std::string> found_;
    uint32_t looked_ = 0;
};

}  // namespace nx
