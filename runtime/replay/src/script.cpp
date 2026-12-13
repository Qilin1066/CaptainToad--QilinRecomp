// Input scripts and frame sets (script.hpp).
#include "nx/replay/script.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "qilin/rt/file.hpp"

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

// (strtod: from_chars for floating point isn't on every host this builds for; the program keeps the C locale.)
bool parse_decimal(std::string_view s, double& v) {
    if (s.empty() || s.size() > 40) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+')) return false;
    const std::string text(s);
    char* end = nullptr;
    const double d = std::strtod(text.c_str(), &end);
    if (end != text.c_str() + text.size() || !std::isfinite(d)) return false;
    v = d;
    return true;
}

bool parse_floats(std::string_view s, float* out, size_t n) {
    const auto parts = split(s, ',');
    if (parts.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        double value = 0;
        if (!parse_decimal(parts[i], value) || std::abs(value) > std::numeric_limits<float>::max()) return false;
        out[i] = static_cast<float>(value);
    }
    return true;
}

bool name_ok(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return false;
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
        if (!name_ok(name)) return why = "bad mark name", false;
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
    for (const Keyword& k : kKeywords) {
        if (!same(verb, k.name)) continue;
        if ((k.action == Action::kLeftStick || k.action == Action::kRightStick) &&
            (args == 0 || w[i].find(',') == std::string_view::npos)) break;
        line.action = k.action;
        switch (k.action) {
            case Action::kLeftStick:
            case Action::kRightStick:
                if (args != 1 || !parse_floats(w[i], line.value, 2)) return why = "a stick takes x,y", false;
                if (std::abs(line.value[0]) > 1 || std::abs(line.value[1]) > 1) return why = "a stick's x and y are -1 to 1", false;
                return true;
            case Action::kTouch: {
                const auto xy = args == 1 ? split(w[i], ',') : std::vector<std::string_view>{};
                if (xy.size() != 2 || !parse_i32(xy[0], line.touch_x) || !parse_i32(xy[1], line.touch_y))
                    return why = "touch takes x,y in pixels", false;
                if (line.touch_x < 0 || line.touch_x >= kTouchWidth || line.touch_y < 0 || line.touch_y >= kTouchHeight)
                    return why = "touch is 0..1279, 0..719", false;
                return true;
            }
            case Action::kGyro:
            case Action::kAccel:
                if (args != 1 || !parse_floats(w[i], line.value, 3)) return why = std::string(k.name) + " takes x,y,z", false;
                for (float v : line.value)
                    if (std::abs(v) > 100) return why = std::string(k.name) + " is out of range", false;
                return true;
            case Action::kShot:
                if (has_for) return why = "shot isn't held", false;
                if (args > 1 || (args == 1 && !name_ok(w[i]))) return why = "shot takes a file name (letters, digits, _ - .)", false;
                if (args == 1) line.name = std::string(w[i]);
                return true;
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

bool parse_script(std::string_view text, Script& out, std::string& error) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    Script parsed;
    int number = 0;
    for (std::string_view rest = text; !rest.empty() || number == 0;) {
        const size_t nl = rest.find('\n');
        std::string_view raw = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        ++number;
        if (const size_t hash = raw.find('#'); hash != std::string_view::npos) raw = raw.substr(0, hash);
        raw = trim(raw);
        if (raw.empty()) {
            if (rest.empty()) break;
            continue;
        }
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
    std::string text;
    if (!qilin::rt::read_file(file, text)) {
        error = "cannot read the script";
        return false;
    }
    return parse_script(text, out, error);
}

bool FrameSet::contains(uint64_t frame) const {
    if (all) return true;
    for (const auto& [a, b] : ranges)
        if (frame >= a && frame <= b) return true;
    for (uint64_t n : every)
        if (frame && n && frame % n == 0) return true;
    return false;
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
    out = std::move(parsed);
    error.clear();
    return true;
}

}  // namespace nx::replay
