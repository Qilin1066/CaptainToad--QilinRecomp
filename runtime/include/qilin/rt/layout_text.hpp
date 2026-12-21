#pragma once

#include <cstdint>

#include "qilin/rt/options.hpp"
#include "qilin/rt/text.hpp"

namespace qilin::rt {

inline constexpr size_t kLayoutTextLimit = size_t{1} << 20;

inline std::string_view layout_path_field(std::string_view value) {
    value = trim_number(value);
    if (value.size() < 2 || (value.front() != '"' && value.front() != '\'')) return value;
    // Spaces and # inside quotes are part of the path. An unquoted # also belongs to the path.
    for (size_t close = value.find(value.front(), 1); close != std::string_view::npos;
         close = value.find(value.front(), close + 1)) {
        const auto tail = trim_number(value.substr(close + 1));
        if (tail.empty() || tail.starts_with('#')) return value.substr(1, close - 1);
    }
    return value;
}

inline std::optional<uint64_t> layout_title_id(std::string_view title) {
    title = trim_number(title);
    if (title.starts_with("0x") || title.starts_with("0X")) title.remove_prefix(2);
    const auto id = parse_integer<uint64_t>(title, 16);
    return id && *id ? id : std::nullopt;
}

// Each recognized path, with a title ID for add-on content. The consumer may return a line-specific error.
template <class Accept>
std::string layout_fields(std::string_view text, Accept&& accept) {
    skip_utf8_bom(text);
    for (size_t number = 1; !text.empty(); ++number) {
        const auto line = trim_number(take_line(text));
        const auto fail = [&](std::string why) {
            return "layout.txt line " + std::to_string(number) + ": " + why;
        };
        if (line.find('\0') != line.npos) return fail("embedded NUL byte");
        if (line.empty() || line.front() == '#') continue;
        const size_t eq = line.find('=');
        if (eq == line.npos) return fail("no '='");
        const auto key = trim_number(line.substr(0, eq));
        const bool addon = key.starts_with("aoc.");
        if (key != "exefs" && key != "romfs" && key != "shaders" && !addon) continue;
        const auto path = layout_path_field(line.substr(eq + 1));
        if (path.empty()) return fail("missing path for " + std::string(key));
        const auto id = addon ? layout_title_id(key.substr(4)) : std::nullopt;
        if (addon && !id) return fail("bad title id");
        if (const std::string why = accept(key, path, id); !why.empty()) return fail(why);
    }
    return {};
}

}  // namespace qilin::rt
