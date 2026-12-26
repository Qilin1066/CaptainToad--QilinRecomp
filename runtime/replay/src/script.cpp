// Input scripts and frame sets (script.hpp).
#include "nx/replay/script.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>

#include "qilin/rt/file.hpp"
#include "qilin/rt/text.hpp"

namespace nx::replay {

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

bool same(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> split(std::string_view s, char by) {
    std::vector<std::string_view> out;
    for (;;) {
        const size_t at = s.find(by);
        out.push_back(trim(s.substr(0, at)));
        if (at == std::string_view::npos) return out;
        s.remove_prefix(at + 1);
    }
}

std::vector<std::string_view> words(std::string_view s) {
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t') ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

bool parse_u64(std::string_view s, uint64_t& v, int base = 10) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v, base);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

bool parse_i32(std::string_view s, int32_t& v) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

// Read the script's decimal point independently of the process locale.
template <class Float>
bool parse_decimal(std::string_view s, Float& v) {
    if (s.empty() || s.size() > 40) return false;
    if (s.front() == '+') {
        s.remove_prefix(1);
        if (s.empty() || s.front() == '-' || s.front() == '+') return false;
    }
    Float parsed = 0;
    if constexpr (requires { std::from_chars(s.data(), s.data() + s.size(), parsed, std::chars_format::fixed); }) {
        const auto result = std::from_chars(s.data(), s.data() + s.size(), parsed, std::chars_format::fixed);
        if (result.ec != std::errc{} || result.ptr != s.data() + s.size()) return false;
    } else {
        // Older standard libraries provide integer from_chars only.
        for (char c : s)
            if (!((c >= '0' && c <= '9') || c == '.' || c == '-')) return false;
        std::istringstream stream{std::string(s)};
        stream.imbue(std::locale::classic());
        if (!(stream >> parsed) || !stream.eof()) return false;
    }
    if (!std::isfinite(parsed)) return false;
    v = parsed;
    return true;
}

bool parse_floats(std::string_view s, float* out, size_t n, double limit, bool& in_range) {
    in_range = true;
    for (size_t i = 0; i < n; ++i) {
        const size_t comma = s.find(',');
        if ((comma == std::string_view::npos) != (i + 1 == n)) return false;
        double value = 0;
        if (!parse_decimal(trim(s.substr(0, comma)), value) || std::abs(value) > std::numeric_limits<float>::max())
            return false;
        if (std::abs(value) > limit) in_range = false;
        out[i] = static_cast<float>(value);
        if (comma != std::string_view::npos) s.remove_prefix(comma + 1);
    }
    return true;
}

// "<base>" or "<base>+<time>": the offset after a mark or a hash.
bool split_offset(std::string_view s, std::string_view& base, uint64_t& offset) {
    const size_t plus = s.find('+');
    base = s.substr(0, plus);
    offset = 0;
    return plus == std::string_view::npos || parse_time(s.substr(plus + 1), offset);
}

bool parse_when(std::string_view s, When& w, std::string& why) {
    if (s.starts_with("+")) {
        w.kind = When::Kind::kAfter;
        if (!parse_time(s.substr(1), w.frames)) return why = "bad time after +", false;
        return true;
    }
    if (s.starts_with("mark:")) {
        std::string_view name;
        w.kind = When::Kind::kMark;
        if (!split_offset(s.substr(5), name, w.frames)) return why = "bad time after the mark", false;
        if (!valid_script_name(name)) return why = "bad mark name", false;
        w.mark = std::string(name);
        return true;
    }
    if (s.starts_with("hash:")) {
        std::string_view hex;
        w.kind = When::Kind::kHash;
        if (!split_offset(s.substr(5), hex, w.frames)) return why = "bad time after the hash", false;
        if (hex.size() != 16 || !parse_u64(hex, w.hash, 16)) return why = "a hash is 16 hex digits", false;
        return true;
    }
    w.kind = When::Kind::kFrame;
    if (!parse_time(s, w.frames)) return why = "a line starts with a frame, +frames, mark:name or hash:hex", false;
    return true;
}

struct Keyword {
    const char* name;
    Action action;
};
constexpr Keyword kKeywords[] = {
    {"lstick", Action::kLeftStick}, {"rstick", Action::kRightStick}, {"touch", Action::kTouch},
    {"gyro", Action::kGyro},        {"accel", Action::kAccel},       {"shot", Action::kShot},
    {"end", Action::kEnd},          {"connect", Action::kConnect},   {"disconnect", Action::kDisconnect},
    {"control", Action::kControl},  {"mouse", Action::kMouse},
};

bool parse_line(std::string_view text, Line& line, std::string& why) {
    auto w = words(text);
    size_t i = 0;
    if (!parse_when(w[i++], line.when, why)) return false;
    if (i < w.size() && w[i].size() == 2 && lower(w[i][0]) == 'p' && w[i][1] >= '1' && w[i][1] <= '0' + kMaxPlayers) {
        line.player = w[i][1] - '1';
        ++i;
    }
    if (i == w.size()) return why = "no input", false;
    // "for <time>" at the end: how long an input is held.
    bool has_for = false;
    if (w.size() >= i + 2 && same(w[w.size() - 2], "for")) {
        uint64_t hold = 0;
        if (!parse_time(w.back(), hold) || hold == 0) return why = "bad time after for", false;
        if (hold > UINT32_MAX) return why = "held too long", false;
        line.hold = uint32_t(hold);
        has_for = true;
        w.resize(w.size() - 2);
    }
    if (i == w.size()) return why = "no input", false;
    const std::string_view verb = w[i++];
    const size_t args = w.size() - i;
    const std::string_view values = args
        ? std::string_view(w[i].data(), static_cast<size_t>(w.back().data() + w.back().size() - w[i].data()))
        : std::string_view{};
    for (const Keyword& k : kKeywords) {
        if (!same(verb, k.name)) continue;
        if ((k.action == Action::kLeftStick || k.action == Action::kRightStick) &&
            values.find(',') == std::string_view::npos) break;
        line.action = k.action;
        bool in_range = false;
        switch (k.action) {
            case Action::kLeftStick:
            case Action::kRightStick:
                if (!parse_floats(values, line.value, 2, 1, in_range)) return why = "a stick takes x,y", false;
                if (!in_range) return why = "a stick's x and y are -1 to 1", false;
                return true;
            case Action::kTouch: {
                const size_t comma = values.find(',');
                if (comma == std::string_view::npos || !parse_i32(trim(values.substr(0, comma)), line.touch_x) ||
                    !parse_i32(trim(values.substr(comma + 1)), line.touch_y))
                    return why = "touch takes x,y in pixels", false;
                if (line.touch_x < 0 || line.touch_x >= kTouchWidth || line.touch_y < 0 || line.touch_y >= kTouchHeight)
                    return why = "touch is 0..1279, 0..719", false;
                return true;
            }
            case Action::kGyro:
            case Action::kAccel:
                if (!parse_floats(values, line.value, 3, 100, in_range)) return why = std::string(k.name) + " takes x,y,z", false;
                if (!in_range) return why = std::string(k.name) + " is out of range", false;
                return true;
            case Action::kMouse:
                if (!parse_floats(values, line.value, 2, 1000, in_range)) return why = "mouse takes x,y", false;
                if (!in_range) return why = "mouse is out of range", false;
                return true;
            case Action::kShot:
                if (has_for) return why = "shot isn't held", false;
                if (args > 1 || (args == 1 && !valid_script_name(w[i]))) return why = "shot takes a file name (letters, digits, _ - .)", false;
                if (args == 1) line.name = std::string(w[i]);
                return true;
            case Action::kControl:
                if (args == 1)
                    for (const std::string_view c : kControls)
                        if (same(w[i], c)) return line.name = std::string(c), true;
                why = "control takes one of";
                for (const std::string_view c : kControls) why += ' ' + std::string(c);
                return false;
            default:
                if (has_for) return why = std::string(k.name) + " isn't held", false;
                if (args) return why = std::string(k.name) + " takes nothing", false;
                return true;
        }
    }
    line.action = Action::kButtons;
    for (size_t j = i - 1; j < w.size(); ++j) {
        const uint32_t b = button_by_name(w[j]);
        if (!b) return why = "no input called " + std::string(w[j]), false;
        line.buttons |= b;
    }
    return true;
}

}  // namespace

uint32_t button_by_name(std::string_view name) {
    struct Named {
        const char* name;
        uint32_t bit;
    };
    static constexpr Named kNames[] = {
        {"A", kSwA},       {"B", kSwB},         {"X", kSwX},       {"Y", kSwY},         {"L", kSwL},
        {"R", kSwR},       {"ZL", kSwZL},       {"ZR", kSwZR},     {"Plus", kSwPlus},   {"Minus", kSwMinus},
        {"Up", kSwUp},     {"Down", kSwDown},   {"Left", kSwLeft}, {"Right", kSwRight}, {"LStick", kSwLStick},
        {"RStick", kSwRStick},
    };
    for (const Named& n : kNames)
        if (same(name, n.name)) return n.bit;
    return 0;
}

bool parse_time(std::string_view text, uint64_t& frames) {
    if (text.empty()) return false;
    if (text.back() == 's' || text.back() == 'S') {
        double seconds = 0;
        if (!parse_decimal(text.substr(0, text.size() - 1), seconds) || seconds < 0 || seconds > 1e7) return false;
        if (text.front() == '-' || text.front() == '+') return false;
        frames = uint64_t(std::llround(seconds * kFramesPerSecond));
        return true;
    }
    return parse_u64(text, frames);
}

bool valid_script_name(std::string_view name) {
    if (name.empty() || name.size() > 64) return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return false;
    return true;
}

bool parse_script(std::string_view text, Script& out, std::string& error) {
    qilin::rt::skip_utf8_bom(text);
    Script parsed;
    for (int number = 1; !text.empty(); ++number) {
        std::string_view raw = qilin::rt::take_line(text);
        if (const size_t hash = raw.find('#'); hash != std::string_view::npos) raw = raw.substr(0, hash);
        raw = trim(raw);
        if (raw.empty()) continue;
        Line line;
        line.number = number;
        std::string why;
        if (!parse_line(raw, line, why)) {
            error = "line " + std::to_string(number) + ": " + why;
            return false;
        }
        parsed.lines.push_back(std::move(line));
    }
    out = std::move(parsed);
    error.clear();
    return true;
}

bool load_script(const std::filesystem::path& file, Script& out, std::string& error) {
    std::error_code ec;
    std::string text;
    if (!qilin::rt::valid_file_path(file) || !std::filesystem::is_regular_file(file, ec) ||
        !qilin::rt::read_file(file, text)) {
        error = "cannot read the script";
        return false;
    }
    return parse_script(qilin::rt::player_text(text), out, error);
}

bool FrameSet::contains(uint64_t frame) const {
    if (all) return true;
    for (const auto& [a, b] : ranges)
        if (frame >= a && frame <= b) return true;
    return matches_interval(frame);
}

bool FrameSet::matches_interval(uint64_t frame) const {
    return std::ranges::any_of(every, [frame](uint64_t n) { return n != 0 && n <= frame && frame % n == 0; });
}

bool FrameSet::contains_normalized(uint64_t frame) const {
    if (all) return true;
    const auto next = std::ranges::upper_bound(ranges, frame, {}, &std::pair<uint64_t, uint64_t>::first);
    return (next != ranges.begin() && frame <= std::prev(next)->second) || matches_interval(frame);
}

bool parse_frames(std::string_view text, FrameSet& out, std::string& error) {
    FrameSet parsed;
    text = trim(text);
    if (text.empty() || same(text, "all")) {
        out = {};
        out.all = !text.empty();
        error.clear();
        return true;
    }
    for (std::string_view part : split(text, ',')) {
        uint64_t a = 0, b = 0;
        if (part.starts_with("every:")) {
            if (!parse_u64(part.substr(6), a) || a == 0) return error = "bad every:N in " + std::string(part), false;
            parsed.every.push_back(a);
        } else if (const size_t dash = part.find('-'); dash != std::string_view::npos) {
            if (!parse_u64(part.substr(0, dash), a) || !parse_u64(part.substr(dash + 1), b) || b < a)
                return error = "bad range " + std::string(part), false;
            parsed.ranges.emplace_back(a, b);
        } else {
            if (!parse_u64(part, a)) return error = "bad frame " + std::string(part), false;
            parsed.ranges.emplace_back(a, a);
        }
    }
    parsed.normalize();
    out = std::move(parsed);
    error.clear();
    return true;
}

void FrameSet::normalize() {
    std::ranges::sort(ranges);
    size_t merged = 0;
    for (const auto& range : ranges) {
        if (merged != 0 && (range.first <= ranges[merged - 1].second ||
                            range.first - ranges[merged - 1].second == 1)) {
            auto& end = ranges[merged - 1].second;
            end = std::max(end, range.second);
        } else {
            ranges[merged++] = range;
        }
    }
    ranges.resize(merged);
    std::ranges::sort(every);
    every.erase(std::unique(every.begin(), every.end()), every.end());
    if (every.size() > 1 && every.front() == 1) every.erase(every.begin() + 1, every.end());
}

}  // namespace nx::replay
