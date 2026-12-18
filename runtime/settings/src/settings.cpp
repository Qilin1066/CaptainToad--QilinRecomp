// The settings file (settings.hpp). Runtime code: no std::format.
#include "nx/settings/settings.hpp"
#include "qilin/host/settings_storage.hpp"
#include "qilin/rt/options.hpp"

#include <sstream>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <optional>
#include <set>
#include <system_error>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::settings {
namespace host = qilin::host;

namespace {

constexpr const char* kFileName = "captaintoad.ini";

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

Binding pad(uint32_t bit) { return {Binding::kPad, bit, {}}; }
Binding key(const char* name) { return {Binding::kKey, 0, name}; }

// The frame caps and aspects, in their enums' order, as the file writes them.
constexpr const char* kFrameCaps[] = {"30", "60", "120", "144", "240", "unlocked"};
constexpr int kFrameRates[] = {30, 60, 120, 144, 240, kUnlockedFps};
constexpr const char* kAspects[] = {"16:9", "16:10", "21:9", "32:9", "auto"};
constexpr const char* kAntiAliasing[] = {"off", "fxaa", "smaa"};
constexpr float kAspectRatios[] = {16.0f / 9.0f, 16.0f / 10.0f, 21.0f / 9.0f, 32.0f / 9.0f, 0.0f};

bool frame_cap_from(const std::string& v, FrameCap& out) {
    for (unsigned i = 0; i < std::size(kFrameCaps); ++i)
        if (v == kFrameCaps[i]) {
            out = FrameCap(i);
            return true;
        }
    return false;
}
bool aspect_from(const std::string& v, Aspect& out) {
    for (unsigned i = 0; i < std::size(kAspects); ++i)
        if (v == kAspects[i]) {
            out = Aspect(i);
            return true;
        }
    if (v == "window") {
        out = Aspect::window;
        return true;
    }
    return false;
}
bool scale_from(const std::string& v, unsigned& out) {
    if (v == "auto") {
        out = 0;
        return true;
    }
    std::string digits = v;
    if (!digits.empty() && digits.back() == '%') digits.pop_back();
    if (digits.empty() || digits.size() > 3) return false;
    unsigned x = 0;
    for (char ch : digits) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
        x = x * 10 + unsigned(ch - '0');
    }
    for (unsigned s : kScales)
        if (x == s) {
            out = x;
            return true;
        }
    return false;
}
std::string scales_list() {
    std::string t;
    for (unsigned s : kScales) t += std::to_string(s) + ", ";
    return t + "or auto";
}
const char* scaling_name(host::Scaling s) {
    switch (s) {
        case host::Scaling::integer: return "integer";
        case host::Scaling::stretch: return "stretch";
        case host::Scaling::fit: break;
    }
    return "fit";
}

}  // namespace

void default_controls(Settings& s, bool by_label, const std::array<host::FaceLabel, 4>& labels) {
    // The pad by position: its bottom button is the Switch's B, its right one A (as on a Switch controller). By
    // label, the buttons printed A, B, X and Y are the Switch's, wherever the pad has them (kPadA..kPadY are
    // places: a Switch Pro Controller's A is its right button, kPadB).
    const std::array<uint32_t, 4> printed = host::labelled_buttons(labels);  // where A, B, X, Y are
    s.controls[kCtlA] = {pad(by_label ? printed[0] : host::kPadB), key("Space")};
    s.controls[kCtlB] = {pad(by_label ? printed[1] : host::kPadA), key("Left Shift")};
    s.controls[kCtlX] = {pad(by_label ? printed[2] : host::kPadY), key("E")};
    s.controls[kCtlY] = {pad(by_label ? printed[3] : host::kPadX), key("Q")};
    s.controls[kCtlL] = {pad(host::kPadLB), key("Z")};
    s.controls[kCtlR] = {pad(host::kPadRB), key("C")};
    s.controls[kCtlZL] = {pad(host::kPadLT), key("1")};
    s.controls[kCtlZR] = {pad(host::kPadRT), key("2")};
    s.controls[kCtlPlus] = {pad(host::kPadStart), key("Return")};
    s.controls[kCtlMinus] = {pad(host::kPadBack), key("Backspace")};
    s.controls[kCtlUp] = {pad(host::kPadUp), key("I")};
    s.controls[kCtlDown] = {pad(host::kPadDown), key("K")};
    s.controls[kCtlLeft] = {pad(host::kPadLeft), key("J")};
    s.controls[kCtlRight] = {pad(host::kPadRight), key("L")};
    s.controls[kCtlLStick] = {pad(host::kPadL3), key("Left Ctrl")};
    s.controls[kCtlRStick] = {pad(host::kPadR3), key("R")};
    s.controls[kCtlMoveUp] = {key("W")};
    s.controls[kCtlMoveDown] = {key("S")};
    s.controls[kCtlMoveLeft] = {key("A")};
    s.controls[kCtlMoveRight] = {key("D")};
    s.controls[kCtlCameraUp] = {key("Up")};
    s.controls[kCtlCameraDown] = {key("Down")};
    s.controls[kCtlCameraLeft] = {key("Left")};
    s.controls[kCtlCameraRight] = {key("Right")};
    s.controls[kCtlRecentre] = {key("T")};
}

Settings default_settings() {
    Settings s;
    default_controls(s);
    return s;
}

int frame_rate_of(const Settings& s) { return kFrameRates[unsigned(s.frame_rate)]; }

float display_aspect_of(const Settings& s, float window_aspect) {
    if (s.aspect == Aspect::window) return window_aspect > 0.0f ? window_aspect : 0.0f;
    if (s.aspect == Aspect::r16_9 || s.aspect == Aspect::r16_10) return 0.0f;  // the game's own
    // "21:9" is a family of displays (2560x1080 is 2.370, 3440x1440 2.389, 3840x1600 2.4): within 3% of the
    // window's shape, the window's exact one, so the picture fills it.
    const float preset = kAspectRatios[unsigned(s.aspect)];
    if (window_aspect > 0.0f && std::fabs(window_aspect / preset - 1.0f) <= kAspectMatch) return window_aspect;
    return preset;
}

float internal_scale_of(const Settings& s, float window_height) {
    if (s.internal_scale) return float(s.internal_scale) / 100.0f;
    if (!(window_height > 0.0f)) return 1.0f;
    const float own = s.mode == Mode::handheld ? 720.0f : 1080.0f;
    return std::clamp(std::round(window_height / own * 4.0f) / 4.0f, 0.25f, 4.0f);
}

PictureArea picture_area_of(const Settings& s, unsigned width, unsigned height) {
    PictureArea a;
    if (!width || !height) return a;
    const float window = float(width) / float(height);
    float aspect = display_aspect_of(s, window);
    if (!(aspect > 0.0f)) aspect = 16.0f / 9.0f;  // the game's own (16:10 draws 16:9 too)
    if (std::fabs(aspect / window - 1.0f) < 0.001f) {
        a.width = width, a.height = height;
    } else if (aspect > window) {
        a.width = width, a.height = unsigned(std::lround(float(width) / aspect));
    } else {
        a.height = height, a.width = unsigned(std::lround(float(height) * aspect));
    }
    a.width = std::max(a.width, 1u), a.height = std::max(a.height, 1u);
    return a;
}

float internal_factor_of(const Settings& s) { return s.internal_scale ? float(s.internal_scale) / 100.0f : 1.0f; }

float mouse_counts_of(const Settings& s) { return 40.0f * 100.0f / float(std::max(s.mouse_sensitivity, 1u)); }

int output_channels_of(const Settings& s) { return s.channels == Channels::surround ? 6 : 2; }

host::Picture picture_of(const Settings& s) {
    host::Picture p;
    p.scaling = s.scaling;
    p.smooth = s.smooth;
    p.smaa = s.anti_aliasing == AntiAliasing::smaa;  // (FXAA, aa_ui, anisotropy, area downscale: the post layer's)
    p.fsr = s.fsr;
    p.sharpness = float(s.sharpness) / 100.0f;
    p.vsync = s.vsync;
    p.low_latency = s.low_latency;
    p.match_refresh = s.match_refresh;
    p.variable_refresh = s.variable_refresh;
    return p;
}

std::string language_code(const std::string& text) {
    const std::string l = lower(trim(text));
    if (l.empty()) return "auto";
    for (const Language& lang : kLanguages)
        if (l == lower(lang.code)) return lang.code;
    return {};
}

const char* frame_cap_text(FrameCap c) { return kFrameCaps[unsigned(c)]; }
const char* aspect_text(Aspect a) { return kAspects[unsigned(a)]; }
const char* hud_text(Hud h) { return h == Hud::centre ? "centre" : "edges"; }
const char* anti_aliasing_text(AntiAliasing a) { return kAntiAliasing[unsigned(a)]; }

namespace {

// The file's text as UTF-8 with \n line ends: a file saved as UTF-16 (Notepad's "Unicode", with its byte order
// mark, either order) decoded, and CR LF or a lone CR (old Mac editors: the whole file was one line) taken as a line
// end. Anything else is left as it is.
std::string readable_text(const std::string& raw) {
    std::string text;
    const bool le = raw.size() >= 2 && uint8_t(raw[0]) == 0xFF && uint8_t(raw[1]) == 0xFE;
    const bool be = raw.size() >= 2 && uint8_t(raw[0]) == 0xFE && uint8_t(raw[1]) == 0xFF;
    if (le || be) {
        const auto unit = [&](size_t i) -> uint32_t {
            const uint8_t a = uint8_t(raw[i]), b = uint8_t(raw[i + 1]);
            return le ? uint32_t(a | (b << 8)) : uint32_t((a << 8) | b);
        };
        const auto put = [&](uint32_t c) {
            if (c < 0x80) {
                text += char(c);
            } else if (c < 0x800) {
                text += char(0xC0 | (c >> 6)), text += char(0x80 | (c & 0x3F));
            } else if (c < 0x10000) {
                text += char(0xE0 | (c >> 12)), text += char(0x80 | ((c >> 6) & 0x3F)), text += char(0x80 | (c & 0x3F));
            } else {
                text += char(0xF0 | (c >> 18)), text += char(0x80 | ((c >> 12) & 0x3F));
                text += char(0x80 | ((c >> 6) & 0x3F)), text += char(0x80 | (c & 0x3F));
            }
        };
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            uint32_t c = unit(i);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < raw.size() && unit(i + 2) >= 0xDC00 && unit(i + 2) < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
                i += 2;
            } else if (c >= 0xD800 && c < 0xE000) {
                c = 0xFFFD;  // (a lone surrogate)
            }
            put(c);
        }
    } else {
        text = raw;
    }
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r') out += text[i];
        else if (i + 1 >= text.size() || text[i + 1] != '\n') out += '\n';
    }
    return out;
}

// Every line; a bad one stops it, or with keep_going is said and skipped (the rest still read).
bool parse_lines(const std::string& raw, Settings& out, std::vector<std::string>& errors,
                 std::vector<std::string>* notes, bool keep_going, int* version_out = nullptr) {
    Settings s = default_settings();
    const std::string text = readable_text(raw);
    std::istringstream in(text);
    std::string line, section;
    std::set<std::string> seen;
    int version = 1;  // without a version line: the first format
    // Version 1's smaa (true: SMAA), taken where the file doesn't say anti_aliasing itself.
    int legacy_smaa = -1;
    for (int n = 1; std::getline(in, line); ++n) {
        if (section == "?" && !trim(line).starts_with('[')) continue;
        bool section_kept = false;
        auto new_key = seen.end();
        const auto one = [&]() -> bool {
            const auto fail = [&](const std::string& why) {
                errors.push_back("line " + std::to_string(n) + ": " + why);
                return false;
            };
            if (line.find('\0') != std::string::npos) return fail("a setting contains a NUL character");
            if (n == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
            // A # starts a comment, except inside a value written in double quotes (a display can be called
            // "Monitor #2"); there, "" is a quote.
            std::string value;
            if (const size_t hash = line.find('#'), eq = line.find('=');
                eq != std::string::npos && (hash == std::string::npos || eq < hash)) {
                const std::string rest = trim(line.substr(eq + 1));
                if (!rest.empty() && rest.front() == '"') {
                    size_t at = 1;
                    for (;; ++at) {
                        if (at >= rest.size()) return fail("a value that opens with a quote needs its closing quote");
                        if (rest[at] != '"') value += rest[at];
                        else if (at + 1 < rest.size() && rest[at + 1] == '"') value += '"', ++at;
                        else break;
                    }
                    const std::string after = trim(rest.substr(at + 1));
                    if (!after.empty() && after.front() != '#') return fail("unexpected text after the closing quote");
                } else {
                    value = trim(rest.substr(0, rest.find('#')));
                }
                line.erase(eq + 1);
            } else if (hash != std::string::npos) {
                line.erase(hash);
            }
            line = trim(line);
            if (line.empty()) return true;
            if (line.front() == '[') {
                if (line.back() != ']') {
                    // "[display" with its ']' lost: still that section (said, and written back whole), not every
                    // setting under it skipped and reset.
                    const std::string name = lower(trim(line.substr(1)));
                    if (name == "display" || name == "console" || name == "controls" || name == "sound") {
                        section = name;
                        section_kept = true;
                    }
                    return fail("a section is written [name]");
                }
                section = lower(trim(line.substr(1, line.size() - 2)));
                if (section != "display" && section != "console" && section != "controls" && section != "sound") {
                    if (version > kFormatVersion) {  // a newer build's: skipped, said once
                        if (notes) notes->push_back("line " + std::to_string(n) + ": [" + section + "] is a newer build's: skipped");
                        section = "?";
                        return true;
                    }
                    return fail("there's no section [" + section + "] (display, console, controls, sound)");
                }
                return true;
            }
            const size_t eq = line.find('=');
            if (eq == std::string::npos) return fail("expected name = value");
            const std::string name = lower(trim(line.substr(0, eq)));
            const std::string v = lower(value);
            if (section.empty()) {
                if (name != "version") return fail("'" + name + "' comes before any [section]");
                if (seen.contains("version")) return fail("'version' is set twice");
                int x = 0;
                bool ok = !v.empty() && v.size() <= 4;
                for (char ch : v) {
                    if (!(ok = ok && std::isdigit(static_cast<unsigned char>(ch)))) break;
                    x = x * 10 + (ch - '0');
                }
                if (!ok || x < 1) return fail("version is a whole number (this build writes " + std::to_string(kFormatVersion) + ")");
                seen.insert("version");
                version = x;
                if (version > kFormatVersion && notes)
                    notes->push_back("the file is a newer build's (version " + std::to_string(version) + "; this build reads " +
                                     std::to_string(kFormatVersion) + "): what this build doesn't know is skipped");
                return true;
            }
            const auto [key, inserted] = seen.insert(section + "." + name);
            if (!inserted) return fail("'" + name + "' is set twice");
            new_key = key;
            bool ok = true;
            const auto boolean = [&](bool& to) {
                // (as written, true or false; by hand, also any case and on/off, yes/no, 1/0)
                if (const auto on = qilin::rt::parse_switch(v)) to = *on;
                else ok = false;
                return ok ? true : fail(name + " is true or false");
            };
            const auto number = [&](unsigned& to, unsigned lo, unsigned hi) {
                unsigned x = 0;
                ok = !v.empty() && v.size() <= 4;
                for (char ch : v) ok = ok && std::isdigit(static_cast<unsigned char>(ch)), x = x * 10 + unsigned(ch - '0');
                if (!ok || x < lo || x > hi)
                    return fail(name + " is a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
                to = x;
                return true;
            };
            // A key this build doesn't know: a mistake, unless the file is a newer build's.
            const auto unknown = [&](const std::string& known) {
                if (version > kFormatVersion) {
                    if (notes) notes->push_back("line " + std::to_string(n) + ": '" + name + "' is a newer build's: skipped");
                    return true;
                }
                return fail("[" + section + "] has no '" + name + "' (" + known + ")");
            };
            if (section == "display") {
                if (name == "fullscreen") return boolean(s.fullscreen);
                if (name == "monitor") return s.monitor = value, true;
                if (name == "aspect") {
                    if (!aspect_from(v, s.aspect)) return fail("aspect is 16:9, 16:10, 21:9, 32:9 or auto");
                    return true;
                }
                if (name == "internal_scale") {
                    if (!scale_from(v, s.internal_scale)) return fail("internal_scale is " + scales_list());
                    return true;
                }
                if (name == "field_of_view") return number(s.field_of_view, 70, 130);
                if (name == "hud") {
                    if (v == "edges") s.hud = Hud::edges;
                    else if (v == "centre" || v == "center") s.hud = Hud::centre;
                    else return fail("hud is edges or centre");
                    return true;
                }
                if (name == "shadow_resolution") {
                    std::string digits = v;
                    if (!digits.empty() && digits.back() == '%') digits.pop_back();
                    if (digits != "100" && digits != "200" && digits != "400")
                        return fail("shadow_resolution is 100 (the game's own), 200 or 400");
                    s.shadow_resolution = unsigned(std::stoul(digits));
                    return true;
                }
                if (name == "frame_rate") {
                    if (!frame_cap_from(v, s.frame_rate)) return fail("frame_rate is 30, 60, 120, 144, 240 or unlocked");
                    return true;
                }
                if (name == "interpolate") return boolean(s.interpolate);
                if (name == "scaling") {
                    if (v == "integer") s.scaling = host::Scaling::integer;
                    else if (v == "fit") s.scaling = host::Scaling::fit;
                    else if (v == "stretch") s.scaling = host::Scaling::stretch;
                    else return fail("scaling is integer, fit or stretch");
                    return true;
                }
                if (name == "smooth") return boolean(s.smooth);
                if (name == "anti_aliasing") {
                    unsigned pick = 0;
                    while (pick < 3 && v != kAntiAliasing[pick]) ++pick;
                    if (pick == 3) return fail("anti_aliasing is off, fxaa or smaa");
                    s.anti_aliasing = AntiAliasing(pick);
                    return true;
                }
                if (name == "smaa" && version < 2) {  // version 1's
                    bool on = false;
                    if (!boolean(on)) return false;
                    legacy_smaa = on;
                    return true;
                }
                if (name == "aa_ui") return boolean(s.aa_ui);
                if (name == "anisotropic_filtering") {
                    unsigned level = 0;  // (number's own words replaced: this setting has its own)
                    const size_t said = errors.size();
                    const bool whole = number(level, 0, 16);
                    errors.resize(said);
                    if (!whole || level == 1 || (level & (level - 1)))
                        return fail("anisotropic_filtering is 0 (the game's own), 2, 4, 8 or 16");
                    s.anisotropic_filtering = level;
                    return true;
                }
                if (name == "area_downscale") return boolean(s.area_downscale);
                if (name == "fsr") return boolean(s.fsr);
                if (name == "sharpness") return number(s.sharpness, 0, 100);
                if (name == "fsr3_mode") {
                    if (!parse_fsr3_mode(v, s.fsr3_mode)) return fail("fsr3_mode is off, native, quality, balanced or performance");
                    return true;
                }
                if (name == "fsr3_frame_generation") return boolean(s.fsr3_frame_generation);
                if (name == "vsync") return boolean(s.vsync);
                if (name == "low_latency") return boolean(s.low_latency);
                if (name == "match_refresh") return boolean(s.match_refresh);
                if (name == "variable_refresh") return boolean(s.variable_refresh);
                if (name == "gpu") return s.gpu = value, true;
                if (name == "performance_overlay") return boolean(s.performance_overlay);
                return unknown("fullscreen monitor aspect internal_scale field_of_view hud shadow_resolution frame_rate "
                               "interpolate scaling smooth "
                               "anti_aliasing aa_ui anisotropic_filtering area_downscale fsr sharpness fsr3_mode "
                               "fsr3_frame_generation vsync low_latency match_refresh "
                               "variable_refresh gpu performance_overlay");
            }
            if (section == "console") {
                if (name == "mode") {
                    if (v == "docked") s.mode = Mode::docked;
                    else if (v == "handheld") s.mode = Mode::handheld;
                    else return fail("mode is docked or handheld");
                    return true;
                }
                if (name == "language") {
                    const std::string code = language_code(value);
                    if (code.empty()) {
                        std::string list;
                        for (const Language& l : kLanguages) list += std::string(list.empty() ? "" : " ") + l.code;
                        return fail("language is one of: " + list);
                    }
                    s.language = code;
                    return true;
                }
                return unknown("mode language");
            }
            if (section == "sound") {
                if (name == "volume") return number(s.volume, 0, 100);
                if (name == "mute_unfocused") return boolean(s.mute_unfocused);
                if (name == "channels") {
                    if (v == "stereo") s.channels = Channels::stereo;
                    else if (v == "5.1" || v == "surround") s.channels = Channels::surround;
                    else return fail("channels is stereo or 5.1");
                    return true;
                }
                if (name == "sound_device") return s.sound_device = value, true;
                if (name == "sound_latency") return number(s.sound_latency_ms, 10, 200);
                return unknown("volume mute_unfocused channels sound_device sound_latency");
            }
            // [controls]
            if (name == "controller1") return s.controller1 = value, true;
            if (name == "controller2") return s.controller2 = value, true;
            if (name == "stick_threshold") return number(s.stick_threshold, 5, 95);
            if (name == "trigger_threshold") return number(s.trigger_threshold, 5, 95);
            if (name == "rumble_strength") return number(s.rumble_strength, 0, 100);
            if (name == "motion_controls") return boolean(s.motion_controls);
            if (name == "stick_motion") return boolean(s.stick_motion);
            if (name == "keyboard_player") return boolean(s.keyboard_player);
            if (name == "stick_pointer") return boolean(s.stick_pointer);
            if (name == "pointer_toggle" || name == "pointer_touch") {
                const Control c = control_by_name(v);
                if (c == kControlCount || !is_button(c))
                    return fail(name + " is one of the controller's buttons (a b x y l r zl zr plus minus up down left right lstick rstick)");
                (name == "pointer_toggle" ? s.pointer_toggle : s.pointer_touch) = c;
                return true;
            }
            if (name == "pointer_speed") return number(s.pointer_speed, 10, 300);
            if (name == "mouse_gyro") return boolean(s.mouse_gyro);
            if (name == "gyro_sensitivity") return number(s.gyro_sensitivity, 5, 100);
            if (name == "mouse_camera") return boolean(s.mouse_camera);
            if (name == "mouse_sensitivity") return number(s.mouse_sensitivity, 10, 400);
            const Control c = control_by_name(name);
            if (c == kControlCount)
                return unknown("a b x y l r zl zr plus minus up down left right lstick rstick, move_..., camera_..., "
                               "recentre, or a setting of [controls]");
            std::vector<Binding> list;  // (built aside and moved in whole: a bad item leaves the control as it was)
            for (const std::string& item : input_items(value)) {
                if (trim(item).empty()) continue;
                Binding b;
                std::string why;
                if (!parse_binding(item, b, why)) return fail(why);
                if (std::find(list.begin(), list.end(), b) == list.end()) list.push_back(b);
            }
            s.controls[c] = std::move(list);
            return true;
        };
        if (!one()) {
            if (!keep_going) return false;
            if (new_key != seen.end()) seen.erase(new_key);  // a failed value does not block a valid later line
            // (A section that isn't one: what follows it belongs to none, until the next.)
            if (trim(line).starts_with('[') && !section_kept) section = "?";
        }
    }
    if (legacy_smaa >= 0 && !seen.contains("display.anti_aliasing"))
        s.anti_aliasing = legacy_smaa ? AntiAliasing::smaa : AntiAliasing::off;
    if (version_out) *version_out = version;
    if (s.pointer_toggle == s.pointer_touch) {
        errors.push_back("pointer_toggle and pointer_touch can't be the same button");
        if (!keep_going) return false;
        s.pointer_toggle = Settings{}.pointer_toggle, s.pointer_touch = Settings{}.pointer_touch;
    }
    if (!s.controller1.empty() && s.controller1 == s.controller2) {
        errors.push_back("player one and player two can't use the same controller");
        if (!keep_going) return false;
        s.controller2.clear();
    }
    out = std::move(s);
    return errors.empty();
}

}  // namespace

bool parse_settings(const std::string& text, Settings& out, std::string& error) {
    std::vector<std::string> errors;
    Settings s;
    if (!parse_lines(text, s, errors, nullptr, false)) {
        error = errors.empty() ? std::string("unreadable") : errors.front();
        return false;
    }
    error.clear();
    out = std::move(s);
    return true;
}

Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors,
                                      std::vector<std::string>* notes, int* version) {
    errors.clear();
    Settings s;
    parse_lines(text, s, errors, notes, true, version);
    return s;
}

void set_original_display(Settings& s, bool original) {
    if (original == bool(s.enhanced_display)) return;
    if (original) {
        s.enhanced_display = std::make_shared<Settings>(s);
        if (s.scaling == host::Scaling::stretch) s.scaling = host::Scaling::fit;
        s.aspect = Aspect::r16_9;
        s.internal_scale = 100;
        s.field_of_view = 100;
        s.shadow_resolution = 100;
        s.frame_rate = FrameCap::fps60;
        s.interpolate = false;
        s.smooth = false;
        s.anti_aliasing = AntiAliasing::off;
        s.aa_ui = false;
        s.anisotropic_filtering = 0;
        s.fsr = false;
        return;
    }
    const auto enhanced = std::move(s.enhanced_display);
    s.scaling = enhanced->scaling;
    s.aspect = enhanced->aspect;
    s.internal_scale = enhanced->internal_scale;
    s.field_of_view = enhanced->field_of_view;
    s.shadow_resolution = enhanced->shadow_resolution;
    s.frame_rate = enhanced->frame_rate;
    s.interpolate = enhanced->interpolate;
    s.smooth = enhanced->smooth;
    s.anti_aliasing = enhanced->anti_aliasing;
    s.aa_ui = enhanced->aa_ui;
    s.anisotropic_filtering = enhanced->anisotropic_filtering;
    s.fsr = enhanced->fsr;
}

std::string settings_text(const Settings& s) {
    if (s.enhanced_display) {
        Settings saved = s;
        set_original_display(saved, false);
        return settings_text(saved);
    }
    const auto b = [](bool v) { return v ? "true" : "false"; };
    const auto u = [](unsigned v) { return std::to_string(v); };
    // A value as the file holds it: in quotes where it has a # (else a comment), opens with a quote, or begins or ends
    // with white space, which reading would trim. A line break can't be kept in a line: written as a space.
    const auto q = [](std::string v) {
        std::replace_if(v.begin(), v.end(), [](char ch) { return ch == '\n' || ch == '\r'; }, ' ');
        const auto space = [](char ch) { return std::isspace(static_cast<unsigned char>(ch)) != 0; };
        if (v.find('#') == std::string::npos && (v.empty() || (v.front() != '"' && !space(v.front()) && !space(v.back()))))
            return v;
        std::string out = "\"";
        for (char ch : v) out += ch == '"' ? std::string("\"\"") : std::string(1, ch);
        return out + "\"";
    };
    std::string t =
        "# Captain Toad: Treasure Tracker QilinRecomp settings. The settings menu (F1 or Esc in the game) changes\n"
        "# these and saves them here; any text editor works too. Delete the file to get the defaults back.\n"
        "# Each line is name = value; # starts a comment. A value with a # in it is written in double quotes\n"
        "# (monitor = \"Monitor #2\"), and a quote inside those twice. The command line and the environment can\n"
        "# override some for one run (--fps 144, TOAD_ASPECT=21:9 ...: README), without changing this file.\n"
        "version = " + std::to_string(kFormatVersion) + "\n"
        "\n"
        "[display]\n"
        "# Borderless full screen (F11 or Alt+Enter switch it), and on which display (its name; empty: the main one).\n"
        "fullscreen = " + b(s.fullscreen) + "\n"
        "monitor = " + q(s.monitor) + "\n"
        "# The picture's shape: 16:9 (the game's own), 16:10 (16:9 with bars), 21:9, 32:9, or auto (the window's).\n"
        "# Wider than 16:9 shows more at the sides (hud says where the HUD goes); 21:9 and 32:9 take the display's\n"
        "# exact shape when it is close (3440x1440, 2560x1080 ...). From the next start.\n"
        "aspect = " + aspect_text(s.aspect) + "\n"
        "# The game's resolution in percent of the picture's size on the display: 50, 75, 100 (the display's own),\n"
        "# 150, 200, 300 or 400, or auto (100). With integer scaling, a whole multiple (150 and up round to one), so\n"
        "# the picture shrinks to the display by whole pixels. Higher is sharper and needs a faster GPU and more\n"
        "# memory: the largest are limited by the game's effect textures (the menu and the log say so). From the\n"
        "# next start.\n"
        "internal_scale = " + (s.internal_scale ? u(s.internal_scale) : std::string("auto")) + "\n"
        "# The 3D cameras' field of view, percent of the game's (70 to 130).\n"
        "field_of_view = " + u(s.field_of_view) + "\n"
        "# Wider than 16:9, the HUD: edges (its sides at the screen's edges) or centre (all of it in the 16:9\n"
        "# middle). It is never stretched.\n"
        "hud = " + hud_text(s.hud) + "\n"
        "# The shadows' resolution in percent of the game's own: 100, 200 (sharper) or 400.\n"
        "shadow_resolution = " + u(s.shadow_resolution) + "\n"
        "# Frames a second: 30, 60 (the game's own), 120, 144, 240 or unlocked. The game still plays at its own\n"
        "# speed; above 60, interpolate draws the cameras between its steps (off: each step shown as it comes).\n"
        "frame_rate = " + frame_cap_text(s.frame_rate) + "\n"
        "interpolate = " + b(s.interpolate) + "\n"
        "# The picture's size: integer (whole multiples, the sharpest), fit (the largest that keeps its shape) or\n"
        "# stretch (the whole window). smooth: filtered; false: nearest pixel.\n"
        "scaling = " + scaling_name(s.scaling) + "\n"
        "smooth = " + b(s.smooth) + "\n"
        "# Anti-aliasing: off, fxaa (cheap, a little soft) or smaa (SMAA 1x, sharper). aa_ui: over the HUD and\n"
        "# menus too (false: the 3D scene only).\n"
        "anti_aliasing = " + anti_aliasing_text(s.anti_aliasing) + "\n"
        "aa_ui = " + b(s.aa_ui) + "\n"
        "# Texture filtering at an angle: 0 (the game's own), 2, 4, 8 or 16.\n"
        "anisotropic_filtering = " + u(s.anisotropic_filtering) + "\n"
        "# A picture drawn larger than the window, shrunk by averaging (true) or bilinear (false).\n"
        "area_downscale = " + b(s.area_downscale) + "\n"
        "# fsr: AMD FSR 1 upscaling where the picture is shown larger than it's drawn, with its sharpening, 0 to 100.\n"
        "fsr = " + b(s.fsr) + "\n"
        "sharpness = " + u(s.sharpness) + "\n"
        "# AMD FSR 3 temporal anti-aliasing (native) or upscaling (quality, balanced or performance). From the next start.\n"
        "fsr3_mode = " + std::string(kFsr3Modes[unsigned(s.fsr3_mode)]) + "\n"
        "# Insert one generated frame per game frame. Set a frame cap at most half your display's refresh rate.\n"
        "fsr3_frame_generation = " + b(s.fsr3_frame_generation) + "\n"
        "# vsync: no tearing; false, the lowest latency. low_latency: with vsync, at most one frame waiting.\n"
        "vsync = " + b(s.vsync) + "\n"
        "low_latency = " + b(s.low_latency) + "\n"
        "# Fullscreen on a display whose refresh isn't a multiple of 60 Hz: switch to one that is, at the same\n"
        "# resolution. variable_refresh: a G-Sync, FreeSync or VRR display (no switch, no locking to the refresh).\n"
        "match_refresh = " + b(s.match_refresh) + "\n"
        "variable_refresh = " + b(s.variable_refresh) + "\n"
        "# The graphics device, by name (empty: the best one). From the next start.\n"
        "gpu = " + q(s.gpu) + "\n"
        "# Frame rate and recent frame times in a corner (F3 switches it).\n"
        "performance_overlay = " + b(s.performance_overlay) + "\n"
        "\n"
        "[console]\n"
        "# docked (a 1920x1080 picture, a Pro Controller: the game aims with its motion sensor) or handheld\n"
        "# (1280x720, the touch screen: the mouse touches it). A change while playing docks or undocks the console.\n"
        "mode = " + (s.mode == Mode::docked ? "docked" : "handheld") + "\n"
        "# The console's language (the region follows it): auto (the computer's), en-US, en-GB, fr, fr-CA, de, it,\n"
        "# es, es-419, nl, pt, pt-BR, ru, ko, zh-Hans, zh-Hant or ja. From the next start.\n"
        "language = " + s.language + "\n"
        "\n"
        "[controls]\n"
        "# The controllers players one and two use (the menu picks them; empty: by the order each first has a\n"
        "# button pressed).\n"
        "controller1 = " + q(s.controller1) + "\n"
        "controller2 = " + q(s.controller2) + "\n"
        "# How far a stick or trigger goes before it counts as pressed, 5 to 95 percent; rumble's strength, 0 to 100.\n"
        "stick_threshold = " + u(s.stick_threshold) + "\n"
        "trigger_threshold = " + u(s.trigger_threshold) + "\n"
        "rumble_strength = " + u(s.rumble_strength) + "\n"
        "# A controller with motion sensors (DualSense, DualShock 4, Switch Pro, Joy-Con) is the motion sensor.\n"
        "motion_controls = " + b(s.motion_controls) + "\n"
        "# A controller without them turns the motion sensor with its right stick while the game reads it as one\n"
        "# Joy-Con held sideways (the two-player mode).\n"
        "stick_motion = " + b(s.stick_motion) + "\n"
        "# The two-player mode with one controller: the keyboard is player one, the controller player two.\n"
        "keyboard_player = " + b(s.keyboard_player) + "\n"
        "# The touch screen from the right stick: pointer_toggle's button turns the pointer on and off, the stick\n"
        "# moves it (pointer_speed: percent of the picture's width a second, 10 to 300) and pointer_touch's button\n"
        "# touches. Buttons by the names below (a b x y l r zl zr plus minus up down left right lstick rstick).\n"
        "stick_pointer = " + b(s.stick_pointer) + "\n"
        "pointer_toggle = " + control_name(s.pointer_toggle) + "\n"
        "pointer_touch = " + control_name(s.pointer_touch) + "\n"
        "pointer_speed = " + u(s.pointer_speed) + "\n"
        "# Without a motion controller, the mouse with its right button held turns the motion sensor:\n"
        "# gyro_sensitivity hundredths of a turn across the whole picture (5 to 100).\n"
        "mouse_gyro = " + b(s.mouse_gyro) + "\n"
        "gyro_sensitivity = " + u(s.gyro_sensitivity) + "\n"
        "# The mouse turns the camera (as the right stick), at mouse_sensitivity percent (10 to 400).\n"
        "mouse_camera = " + b(s.mouse_camera) + "\n"
        "mouse_sensitivity = " + u(s.mouse_sensitivity) + "\n"
        "# The Switch controller's buttons, and the sticks' directions all the way. Each takes a list of inputs,\n"
        "# separated by commas; an empty list leaves it unused. The menu's Controls page sets them by pressing them.\n"
        "#   pad:<button>  a gamepad's button by an Xbox pad's names: Up Down Left Right A B X Y Start Back Guide\n"
        "#                 LB RB LT RT L3 R3 (the sticks are the Switch's sticks as they are)\n"
        "#   key:<name>    a key, as SDL names it: A-Z, 0-9, Up, Down, Left, Right, Space, Return, Backspace, Tab,\n"
        "#                 Left Shift, Right Ctrl, F2 ... (not Escape, F1, F3, F9 or F11: they're the program's)\n"
        "# The mouse is the touch screen (and, docked, its right button the motion sensor): it isn't bound here.\n";
    for (unsigned c = 0; c < kControlCount; ++c) {
        std::string list;
        for (size_t i = 0; i < s.controls[c].size(); ++i) list += (i ? ", " : "") + binding_text(s.controls[c][i]);
        t += control_name(Control(c));
        t += list.empty() ? " =" : " = " + q(list);  // (a key can be called #: SDL's "Keypad #")
        t += "\n";
    }
    t += "\n"
         "[sound]\n"
         "# Volume, 0 to 100, and muting while another window has the focus.\n"
         "volume = " + u(s.volume) + "\n"
         "mute_unfocused = " + b(s.mute_unfocused) + "\n"
         "# What the game mixes for: stereo or 5.1 (folded to the device's speakers). From the next start.\n"
         "channels = " + (s.channels == Channels::surround ? "5.1" : "stereo") + "\n"
         "# The sound device by its name (empty: the system's default), and the sound queued ahead of it in\n"
         "# milliseconds, 10 to 200 (less: closer to the picture; too little: gaps).\n"
         "sound_device = " + q(s.sound_device) + "\n"
         "sound_latency = " + u(s.sound_latency_ms) + "\n";
    return t;
}

std::filesystem::path settings_file(const std::filesystem::path& folder) { return folder / kFileName; }

bool save_settings(const std::filesystem::path& folder, const Settings& s) {
    if (!s.save_allowed) return false;
    const auto text = settings_text(s);
    if (text.size() > qilin::settings_io::max_settings_bytes) return false;
    return qilin::rt::write_file_atomically(settings_file(folder), text);
}

Loaded load_settings(const std::filesystem::path& folder) {
    Loaded r;
    const std::filesystem::path file = settings_file(folder);
    const std::string where = qilin::utf8_path(file);
    std::string text;
    bool missing = false;
    if (qilin::settings_io::read_text(file, text, missing)) {
        std::vector<std::string> errors, notes;
        int version = kFormatVersion;
        r.settings = parse_settings_keeping_going(text, errors, &notes, &version);
        for (const std::string& note : notes) r.log.push_back("settings: " + where + ", " + note);
        if (errors.empty()) {
            r.log.push_back("settings: read " + where);
            // An older format: written again in this one (what it said kept, as this version says it).
            if (version < kFormatVersion) {
                if (save_settings(folder, r.settings))
                    r.log.push_back("settings: " + where + " moved from version " + std::to_string(version) + " to " +
                                    std::to_string(kFormatVersion));
                else
                    r.log.push_back("settings: " + where + " can't be written in this version's format; it is read as it is");
            }
            // A newer build's file is left as it is (its own keys kept for it); the menu's save writes this build's.
            if (!notes.empty()) r.problems.push_back(std::string(kFileName) + " is from a newer build: its new settings are left alone");
            return r;
        }
        // A mistake (an edit, a setting from another version) needn't stop the game: the lines that read are kept,
        // the others go back to their defaults, the file as it was is kept beside it and a clean one written.
        const auto bad = qilin::settings_io::keep_bad_copy(file, text);
        const bool backed_up = !bad.empty();
        r.settings.save_allowed = r.writable = backed_up;
        const bool kept = save_settings(folder, r.settings);
        for (const std::string& e : errors) r.log.push_back("settings: " + where + ", " + e + ": left at its default");
        r.problems.push_back(std::string(kFileName) + ": " + std::to_string(errors.size()) +
                             (errors.size() == 1 ? " line" : " lines") + " didn't read and went back to the default" +
                             (backed_up ? std::string(" (the old file is ") + qilin::utf8_path(bad.filename()) + ")" : std::string()) + ":");
        if (!kept) {
            r.log.push_back("settings: could not repair " + where + " on disk");
            r.problems.push_back("  The settings file could not be repaired on disk.");
        }
        for (size_t i = 0; i < errors.size() && i < 3; ++i) r.problems.push_back("  " + errors[i]);
        if (errors.size() > 3) r.problems.push_back("  ... (the log has the rest)");
        return r;
    }
    if (!missing) {
        // There but unreadable (locked, no permission): played with the defaults, and the file isn't overwritten.
        r.settings = default_settings();
        r.settings.save_allowed = r.writable = false;
        r.log.push_back("settings: can't read " + where + ": playing with the defaults; it is left as it is");
        r.problems.push_back(std::string(kFileName) + " can't be read: playing with the defaults, and changes won't be saved");
        return r;
    }
    r.settings = default_settings();
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (!save_settings(folder, r.settings)) {
        r.writable = false;
        r.log.push_back("settings: " + where + " can't be written (a read-only or full folder?): playing with the defaults");
        r.problems.push_back(std::string(kFileName) + " can't be written: changes made in the menu won't be kept");
        return r;
    }
    r.log.push_back("settings: wrote the defaults to " + where);
    return r;
}

// ---- Overrides ----------------------------------------------------------------------------------------------------

Overrides parse_overrides(const std::vector<std::string>& args, GetEnv getenv, std::vector<std::string>& errors) {
    Overrides o;
    // One option or variable: `value` lowered; `from` says where, for the log and errors.
    const auto take = [&](const std::string& what, const std::string& raw, const std::string& from) -> bool {
        const std::string v = lower(trim(raw));
        const auto bad = [&](const char* expected) {
            errors.push_back(from + ": " + expected);
            return false;
        };
        if (what == "mode") {
            const auto on = qilin::rt::parse_switch(v);  // (1/on/true/yes as TOAD_HANDHELD's handheld)
            if (v == "handheld" || (on && *on)) o.mode = Mode::handheld;
            else if (v == "docked" || (on && !*on)) o.mode = Mode::docked;
            else return bad("1 (handheld) or 0 (docked)");
            o.has_mode = true;
        } else if (what == "language") {
            const std::string code = language_code(v);
            if (code.empty()) return bad("auto, or a language code: en-US, en-GB, fr, fr-CA, de, it, es, es-419, nl, pt, pt-BR, ru, ko, zh-Hans, zh-Hant, ja");
            o.language = code, o.has_language = true;
        } else if (what == "fps") {
            if (!frame_cap_from(v, o.frame_rate)) return bad("30, 60, 120, 144, 240 or unlocked");
            o.has_frame_rate = true;
        } else if (what == "interpolate") {
            if (const auto on = qilin::rt::parse_switch(v)) o.interpolate = *on;
            else return bad("1 or 0");
            o.has_interpolate = true;
        } else if (what == "aspect") {
            if (!aspect_from(v, o.aspect)) return bad("16:9, 16:10, 21:9, 32:9 or auto");
            o.has_aspect = true;
        } else if (what == "scale") {
            if (!scale_from(v, o.internal_scale)) return bad(("a percent: " + scales_list()).c_str());
            o.has_scale = true;
        } else if (what == "volume") {
            unsigned x = 0;
            bool ok = !v.empty() && v.size() <= 3;
            for (char ch : v) ok = ok && std::isdigit(static_cast<unsigned char>(ch)), x = x * 10 + unsigned(ch - '0');
            if (!ok || x > 100) return bad("0 to 100");
            o.volume = x, o.has_volume = true;
        } else if (what == "channels") {
            if (v == "2" || v == "stereo") o.channels = Channels::stereo;
            else if (v == "6" || v == "5.1" || v == "surround") o.channels = Channels::surround;
            else return bad("2 (stereo) or 6 (5.1)");
            o.has_channels = true;
        } else if (what == "hud") {
            if (v == "edges") o.hud = Hud::edges;
            else if (v == "centre" || v == "center") o.hud = Hud::centre;
            else return bad("edges or centre");
            o.has_hud = true;
        } else if (what == "shadows") {
            std::string digits = v;
            if (!digits.empty() && digits.back() == '%') digits.pop_back();
            if (digits != "100" && digits != "200" && digits != "400") return bad("100 (the game's own), 200 or 400");
            o.shadow_resolution = unsigned(std::stoul(digits)), o.has_shadows = true;
        }
        o.said.push_back(from);
        return true;
    };
    // The environment first: the command line's say goes over it.
    if (getenv) {
        static constexpr const char* kVars[][2] = {{"TOAD_HANDHELD", "mode"},   {"TOAD_FPS", "fps"},
                                                   {"TOAD_INTERPOLATE", "interpolate"}, {"TOAD_ASPECT", "aspect"},
                                                   {"TOAD_SCALE", "scale"},     {"TOAD_VOLUME", "volume"},
                                                   {"TOAD_CHANNELS", "channels"}, {"TOAD_LANGUAGE", "language"},
                                                   {"TOAD_HUD", "hud"},         {"TOAD_SHADOWS", "shadows"}};
        for (const auto& var : kVars)
            if (const char* e = getenv(var[0]); e && *e) take(var[1], e, std::string(var[0]) + "=" + e);
    }
    for (size_t i = 0; i < args.size(); ++i) {
        // --fps=60 as --fps 60 (a common way to write it, which did nothing and said nothing).
        std::string a = args[i];
        std::optional<std::string> attached;
        if (const size_t eq = a.find('='); a.starts_with("--") && eq != std::string::npos)
            attached = a.substr(eq + 1), a.erase(eq);
        const auto flag = [&](const char* what, const char* value) {
            if (attached) errors.push_back(args[i] + ": " + a + " takes no value");
            else take(what, value, a);
        };
        const auto with_value = [&](const char* what) {
            if (attached) {
                take(what, *attached, args[i]);
                return;
            }
            // (the next option isn't this one's value: --fps --fullscreen keeps --fullscreen)
            if (i + 1 >= args.size() || args[i + 1].starts_with("--")) {
                errors.push_back(a + " needs a value");
                return;
            }
            const std::string v = args[++i];
            take(what, v, a + " " + v);
        };
        if (a == "--game") {  // (the program's own: main.cpp's)
            if (!attached) ++i;
            continue;
        }
        if (a == "--trace" || a == "--headless") continue;
        if (a == "--fullscreen" || a == "--windowed") {
            if (attached) {
                errors.push_back(args[i] + ": " + a + " takes no value");
                continue;
            }
            o.has_fullscreen = true, o.fullscreen = a == "--fullscreen";
            o.said.push_back(a);
        } else if (a == "--handheld") flag("mode", "handheld");
        else if (a == "--docked") flag("mode", "docked");
        else if (a == "--interpolate") flag("interpolate", "1");
        else if (a == "--no-interpolate") flag("interpolate", "0");
        else if (a == "--stereo") flag("channels", "stereo");
        else if (a == "--surround") flag("channels", "5.1");
        else if (a == "--fps") with_value("fps");
        else if (a == "--aspect") with_value("aspect");
        else if (a == "--scale") with_value("scale");
        else if (a == "--volume") with_value("volume");
        else if (a == "--language") with_value("language");
        else if (a == "--hud") with_value("hud");
        else if (a == "--shadows") with_value("shadows");
        else if (a.starts_with("-")) errors.push_back(args[i] + ": not an option of this game (README, \"Playing\")");
    }
    return o;
}

Settings effective(const Settings& base, const Overrides& o) {
    Settings s = base;
    if (o.has_fullscreen) s.fullscreen = o.fullscreen;
    if (o.has_mode) s.mode = o.mode;
    if (o.has_language) s.language = o.language;
    if (o.has_frame_rate) s.frame_rate = o.frame_rate;
    if (o.has_interpolate) s.interpolate = o.interpolate;
    if (o.has_aspect) s.aspect = o.aspect;
    if (o.has_scale) s.internal_scale = o.internal_scale;
    if (o.has_volume) s.volume = o.volume;
    if (o.has_channels) s.channels = o.channels;
    if (o.has_hud) s.hud = o.hud;
    if (o.has_shadows) s.shadow_resolution = o.shadow_resolution;
    return s;
}

bool overridden(const Overrides& o, const char* key) {
    const std::string k = key;
    return (k == "fullscreen" && o.has_fullscreen) || (k == "mode" && o.has_mode) || (k == "language" && o.has_language) ||
           (k == "frame_rate" && o.has_frame_rate) || (k == "interpolate" && o.has_interpolate) ||
           (k == "aspect" && o.has_aspect) || (k == "internal_scale" && o.has_scale) ||
           (k == "volume" && o.has_volume) || (k == "channels" && o.has_channels) || (k == "hud" && o.has_hud) ||
           (k == "shadow_resolution" && o.has_shadows);
}

}  // namespace nx::settings
