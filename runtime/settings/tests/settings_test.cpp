// The settings without the game or a window: the defaults, the file's round trip, its mistakes and versions,
// loading and saving in a folder of the test's own, the command line's and the environment's overrides, what the
// settings come to for the engine, and the remapping.
#include <cmath>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "nx/settings/battery_watch.hpp"
#include "nx/settings/controls.hpp"
#include "nx/settings/needs.hpp"
#include "nx/settings/settings.hpp"
#include "nx/settings/menu_text.hpp"
#include "qilin/path.hpp"

using namespace nx::settings;
namespace host = qilin::host;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
static bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

static std::string read_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}
static void write_text(const std::filesystem::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
}
static bool has_line(const std::string& text, const std::string& line) {
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);)
        if (l == line) return true;
    return false;
}

static void test_defaults() {
    const Settings s = default_settings();
    check(s.frame_rate == FrameCap::fps60 && s.interpolate && !s.interpolate_models, "default frame rate: the game's 60, interpolation on");
    check(s.aspect == Aspect::r16_9 && s.internal_scale == 100, "default picture: the game's 16:9 at 100%");
    check(s.hud == Hud::edges && s.shadow_resolution == 100, "default HUD at the edges, the game's own shadows");
    check(s.mode == Mode::handheld, "default mode: handheld (the mouse is the touch screen)");
    check(s.volume == 100 && s.channels == Channels::stereo, "default sound: full volume, stereo");
    check(s.language == "auto", "default language: the computer's");
    check(s.pointer_toggle == kCtlRStick && s.pointer_touch == kCtlR, "default stick pointer: R-stick press toggles, R touches");
    // Every Switch button has a pad button and a key; the stick directions have keys. (The
    // program's own controls are for the player to set, but for the screenshot's Share button.)
    for (unsigned c = 0; c < kCtlSettings; ++c) {
        bool pad = false, key = false;
        for (const Binding& b : s.controls[c]) (b.kind == Binding::kPad ? pad : key) = true;
        check(key, "every control has a key by default");
        check(pad == is_button(Control(c)), "the buttons (only) have a pad button by default");
    }
    // By position: the pad's right face button is the Switch's A; by label, the pad's A is.
    check(s.controls[kCtlA][0] == Binding{Binding::kPad, host::kPadB, {}}, "by position: pad B is A");
    Settings l = s;
    default_controls(l, true);
    check(l.controls[kCtlA][0] == Binding{Binding::kPad, host::kPadA, {}}, "by label: pad A is A");
    check(l.controls[kCtlY][0] == Binding{Binding::kPad, host::kPadY, {}}, "by label: pad Y is Y");
    {
        // Where a pad prints A, B, X and Y, given the labels of its {south, east, west, north} buttons.
        using F = host::FaceLabel;
        using Faces = std::array<uint32_t, 4>;
        const Faces xbox{host::kPadA, host::kPadB, host::kPadX, host::kPadY};
        check(host::labelled_buttons({F::a, F::b, F::x, F::y}) == xbox, "an Xbox pad's letters are where kPadA..Y are");
        check(host::labelled_buttons({F::b, F::a, F::y, F::x}) == Faces{host::kPadB, host::kPadA, host::kPadY, host::kPadX},
              "a Switch pad's A is its right button, X its top one");
        check(host::labelled_buttons({F::a, F::x, F::b, F::y}) == Faces{host::kPadA, host::kPadX, host::kPadB, host::kPadY},
              "a GameCube-style pad's B is its left button, X its right one");
        check(host::labelled_buttons({F::other, F::other, F::other, F::other}) == xbox, "a PlayStation pad: as an Xbox pad");
        check(host::labelled_buttons({}) == xbox, "unknown labels: as an Xbox pad");
        check(host::labelled_buttons({F::a, F::a, F::x, F::y}) == xbox, "a letter twice: as an Xbox pad");
        check(!host::lettered_faces({F::a, F::b, F::x, F::unknown}) && host::lettered_faces({F::b, F::a, F::y, F::x}),
              "lettered only with all four letters");
        // By label on a Switch pad comes to the same as by position: its A is its right button.
        Settings n = s;
        default_controls(n, true, {F::b, F::a, F::y, F::x});
        bool same = true;
        for (unsigned c = 0; c < kControlCount; ++c) same = same && n.controls[c] == s.controls[c];
        check(same, "by label on a Switch pad: the defaults by position");
        check(n.controls[kCtlA][0] == Binding{Binding::kPad, host::kPadB, {}}, "by label on a Switch pad: A is its right button");
        Settings g = s;
        default_controls(g, true, {F::a, F::x, F::b, F::y});
        check(g.controls[kCtlA][0] == Binding{Binding::kPad, host::kPadA, {}} &&
                  g.controls[kCtlB][0] == Binding{Binding::kPad, host::kPadX, {}} &&
                  g.controls[kCtlX][0] == Binding{Binding::kPad, host::kPadB, {}},
              "by label on a GameCube-style pad: B is its left button, X its right one");
        Settings p = s;
        default_controls(p, true, {F::other, F::other, F::other, F::other});
        check(p.controls[kCtlA] == l.controls[kCtlA] && p.controls[kCtlB] == l.controls[kCtlB],
              "by label on a PlayStation pad: as on an Xbox pad");
    }
    // An input presses one control at most.
    std::map<std::string, int> seen;
    for (unsigned c = 0; c < kControlCount; ++c)
        for (const Binding& b : s.controls[c]) ++seen[binding_text(b)];
    bool unique = true;
    for (const auto& [text, count] : seen) unique = unique && count == 1;
    check(unique, "no default input is on two controls");
    // The defaults' text reads back as the defaults, with no mistakes.
    Settings back;
    std::string error;
    check(parse_settings(settings_text(s), back, error), "the defaults' text reads");
    check(back == s, "the defaults round-trip");
    check(error.empty(), "no error for the defaults");
    check(settings_text(s).starts_with("# Captain Toad"), "the file opens with its comment");
    check(has_line(settings_text(s), "version = " + std::to_string(kFormatVersion)), "the file says its version");
    check(s.anti_aliasing == AntiAliasing::off && s.anisotropic_filtering == 0 && s.area_downscale,
          "default anti-aliasing off, the game's own filtering, area downscaling");
}

// Every setting of the file says what it needs of the engine, and nothing else does; each thing the engine may lack greys
// something out.
static void test_needs() {
    const auto check = [](bool ok, const std::string& what) { ::check(ok, what.c_str()); };
    std::set<std::string> keys;
    std::istringstream lines(settings_text(default_settings()));
    for (std::string line; std::getline(lines, line);) {
        const size_t at = line.find(" =");
        if (line.empty() || line[0] == '#' || line[0] == '[' || at == std::string::npos) continue;
        keys.insert(line.substr(0, at));
    }
    check(keys.size() > 100, "the file's settings are found");
    std::set<std::string> controls;
    for (unsigned c = 0; c < kControlCount; ++c) controls.insert(control_name(Control(c)));
    for (const std::string& key : keys)
        if (key != "version" && !controls.contains(key)) check(need_of(key).has_value(), "nx/settings/needs.hpp doesn't know the setting " + key);
    std::set<std::string_view> named;
    std::set<nx::game::Option> used;
    for (const Need& n : kNeeds) {
        check(keys.contains(std::string(n.key)) || n.key == "photo_mode", "nx/settings/needs.hpp: no such setting: " + std::string(n.key));
        check(named.insert(n.key).second, "nx/settings/needs.hpp: twice: " + std::string(n.key));
        used.insert(n.option);
    }
    for (int o = 0; o < int(nx::game::Option::count); ++o)
        check(used.contains(nx::game::Option(o)), "nothing is greyed out for the engine's option " + std::to_string(o));
    // An earlier build's file with the setting that did nothing is read without a complaint and written without it.
    Settings old;
    std::string error;
    check(parse_settings("version = 4\n[display]\nanti_aliasing = fxaa\naa_ui = true\n", old, error) && error.empty() &&
              old.anti_aliasing == AntiAliasing::fxaa && settings_text(old).find("aa_ui") == std::string::npos, "aa_ui is passed over");
    // The light picture is lighter with whole multiples chosen too.
    old.scaling = host::Scaling::integer;
    set_picture_preset(old, PicturePreset::light);
    check(old.scaling == host::Scaling::fit && old.fsr && old.internal_scale == 75, "light: not at whole multiples");
    old.scaling = host::Scaling::integer;
    set_picture_preset(old, PicturePreset::best);
    check(old.scaling == host::Scaling::integer, "best: the scaling is the player's");
}

// One hand: everything a course needs under it, no input on two buttons.
static void test_one_hand() {
    for (const bool left : {true, false}) {
        Settings s = default_settings();
        s.controls[kCtlA] = {};
        one_hand_controls(s, left);
        uint32_t all = 0;
        bool twice = false;
        const auto pads = [&](Control c) {
            uint32_t buttons = 0;
            for (const Binding& b : s.controls[c]) buttons |= b.kind == Binding::kPad ? b.pad : 0;
            return buttons;
        };
        for (unsigned c = 0; c < kControlCount; ++c) twice = twice || (all & pads(Control(c))) != 0, all |= pads(Control(c));
        const uint32_t hand = left ? host::kPadUp | host::kPadDown | host::kPadLeft | host::kPadRight | host::kPadBack | host::kPadLT | host::kPadLB
                                   : host::kPadA | host::kPadB | host::kPadX | host::kPadY | host::kPadStart | host::kPadRT | host::kPadRB;
        bool reached = true;
        for (const Control c : {kCtlA, kCtlB, kCtlX, kCtlY, kCtlPlus, s.camera_button}) reached = reached && (pads(c) & hand) != 0;
        check(!twice, "one hand: each input for one button");
        check(reached && s.swap_sticks == !left, left ? "the left hand reaches all" : "the right hand reaches all");
        Settings back;
        std::string error;
        check(parse_settings(settings_text(s), back, error) && back == s, "and the file holds it");
    }
    Settings s;
    std::string error;
    check(!parse_settings("version = 4\n[controls]\nkept_button = move_up\n", s, error) && error.find("kept_button") != std::string::npos, "a stick can't stay pressed");
}

static void test_round_trip() {
    Settings s = default_settings();
    s.fullscreen = true;
    s.pause_unfocused = true;
    s.pause_on_disconnect = true, s.pause_asleep = false;
    s.window_width = 1600, s.window_height = 900, s.window_x = -1200, s.window_y = 40, s.window_maximized = true;
    s.monitor = "Monitor #2 \"left\"";  // a # and quotes: written in quotes
    s.aspect = Aspect::r32_9;
    s.internal_scale = 0;
    s.field_of_view = 115;
    s.hud = Hud::centre, s.shadow_resolution = 400;
    s.frame_rate = FrameCap::unlocked;
    s.interpolate = false, s.interpolate_models = true, s.adaptive_resolution = true;
    s.scaling = host::Scaling::integer;
    s.smooth = false, s.anti_aliasing = AntiAliasing::fxaa, s.fsr = true, s.sharpness = 33;
    s.look = host::Look::crt, s.scanlines = 45, s.mask = 0;
    s.brightness = 120, s.contrast = 50, s.gamma = 200, s.saturation = 0, s.colour_aid = host::ColourAid::blue;
    s.fsr3_mode = nx::Fsr3Mode::balanced;
    s.fsr3_frame_generation = true;
    s.anisotropic_filtering = 8, s.area_downscale = false, s.read_in_place = false, s.one_step = true;
    s.vsync = false, s.low_latency = false, s.late_start = true, s.game_first = false, s.match_refresh = false, s.variable_refresh = true, s.follow_display = true;
    s.gpu = " Spaced GPU ";  // white space at the ends: quoted
    s.performance_overlay = true;
    s.menu_scale = 175;
    s.mode = Mode::docked;
    s.language = "zh-Hant";
    s.controller1 = "usb:045e:028e#1", s.controller2 = "bt:054c:0ce6";
    s.stick_threshold = 30, s.trigger_threshold = 70, s.rumble_strength = 0;
    s.stick_deadzone = 12, s.circular_sticks = true;
    s.stick_curve = 185, s.swap_sticks = true;
    s.touch_controls = TouchPad::off, s.touch_size = 130, s.touch_opacity = 80;
    s.motion_controls = false, s.stick_pointer = false;
    s.stick_motion = false, s.keyboard_player = false;
    s.controls[kCtlRecentre] = {{Binding::kPad, host::kPadBack, {}}};
    s.pointer_toggle = kCtlMinus, s.pointer_touch = kCtlZR, s.pointer_speed = 250;
    s.mouse_gyro = false, s.gyro_sensitivity = 60, s.mouse_camera = true, s.mouse_sensitivity = 300;
    s.mouse_camera_hold_middle = true;
    s.camera_stick_sensitivity = 135, s.invert_camera_x = true, s.invert_camera_y = true;
    s.controls[kCtlA] = {{Binding::kKey, 0, ","}, {Binding::kPad, host::kPadGuide, {}}, {Binding::kKey, 0, "Keypad #"}};
    s.controls[kCtlB] = {};
    s.volume = 35, s.mute_unfocused = true, s.channels = Channels::surround;
    s.mono = true, s.balance = -35, s.night_mode = true;
    s.music_volume = 30, s.effects_volume = 80;
    s.battery_warning = s.overlay_simple = s.switch_held = s.short_course_card = s.menu_contrast = true, s.camera_shake = false, s.kept_button = kCtlY, s.camera_button = kCtlZL, s.pointer_size = 220, s.mods_off = "Blue hat/\"Quoted\" #2", s.mods_order = "Red # one/Blue hat";
    s.controls[kCtlSettings] = {{Binding::kPad, host::kPadTouchpad, {}}};
    s.sound_device = "Speakers (Realtek)", s.sound_latency_ms = 120;
    const std::string text = settings_text(s);
    Settings back;
    std::string error;
    check(parse_settings(text, back, error), "a changed file reads");
    if (!error.empty()) std::fprintf(stderr, "  %s\n", error.c_str());
    check(back == s, "every setting round-trips");
    check(back.monitor == s.monitor && back.gpu == s.gpu, "quoted values round-trip");
    check(back.controls[kCtlA].size() == 3 && back.controls[kCtlA][0].key == ",", "the comma key round-trips");
    check(back.controls[kCtlB].empty(), "an unused control round-trips");
    check(has_line(text, "recentre = pad:Back") && default_settings().controls[kCtlRecentre].size() == 1,
          "the recentre control is written; T by default");
    check(has_line(text, "b ="), "an unused control is written empty");
    check(settings_text(back) == text, "the text is stable");

    Settings unexpected = default_settings();
    unexpected.monitor = std::string("Panel\0west", 10);
    unexpected.language = "en-US\nvolume = 1";
    unexpected.frame_rate = FrameCap(255);
    unexpected.aspect = Aspect(255);
    unexpected.anti_aliasing = AntiAliasing(255);
    unexpected.fsr3_mode = nx::Fsr3Mode(255);
    check(parse_settings(settings_text(unexpected), back, error) && back.monitor == "Panel west" &&
              back.language == "auto" && back.volume == default_settings().volume &&
              back.frame_rate == FrameCap::fps60 && back.aspect == Aspect::r16_9 &&
              back.anti_aliasing == AntiAliasing::off && back.fsr3_mode == nx::Fsr3Mode::off,
          "programmatic setting values serialize safely and out-of-range choices use defaults");
    check(frame_rate_of(unexpected) == 60 && display_aspect_of(unexpected, 2.0f) == 0.0f,
          "an invalid frame cap and aspect use the native values");
}

static void test_mistakes() {
    Settings s;
    std::string error;
    check(parse_settings("[sound]\nbalance = +100\n", s, error) && s.balance == 100 &&
              parse_settings("[sound]\nbalance = 0\n", s, error) && s.balance == 0, "balance takes a sign or none");
    for (const char* bad : {"-101", "--5", "", "-", "left"})
        check(!parse_settings(std::string("[sound]\nbalance = ") + bad + "\n", s, error), "a balance out of range is refused");
    check(!parse_settings("[display]\nframe_rate = 90\n", s, error), "90 isn't a frame cap");
    check(error.starts_with("line 2:"), "the error names its line");
    check(!parse_settings("[display]\naspect = 4:3\n", s, error), "4:3 isn't an aspect");
    check(!parse_settings("[display]\ninternal_scale = 125\n", s, error), "125 isn't an internal resolution");
    check(!parse_settings("[display]\nfullscreen = sometimes\n", s, error), "booleans are true or false (or on/off, yes/no, 1/0)");
    check(!parse_settings("[display]\nvsync = true\nvsync = false\n", s, error), "a key set twice");
    check(!parse_settings("fullscreen = true\n", s, error), "a key before any section");
    check(!parse_settings("[video]\n", s, error), "an unknown section");
    check(!parse_settings("[display]\nbloom = true\n", s, error), "an unknown key");
    check(!parse_settings("[controls]\na = key:Escape\n", s, error), "Escape is the program's");
    check(!parse_settings("[controls]\na = mouse\n", s, error), "the mouse isn't bindable");
    check(!parse_settings("[controls]\na = pad:Z\n", s, error), "no such pad button");
    check(!parse_settings("[controls]\npointer_toggle = move_up\n", s, error), "the pointer's toggle is a button");
    check(!parse_settings("[controls]\npointer_toggle = r\npointer_touch = r\n", s, error), "toggle and touch differ");
    check(!parse_settings("[controls]\ncontroller1 = x\ncontroller2 = x\n", s, error), "two players, one controller");
    check(!parse_settings("[display]\nmonitor = \"open\n", s, error), "an unclosed quote");
    check(!parse_settings("[sound]\nvolume = 101\n", s, error), "volume past 100");
    check(!parse_settings("version = 0\n", s, error), "version 0");
    check(!parse_settings("[console]\nlanguage = klingon\n", s, error) && error.find("en-US") != std::string::npos,
          "an unknown language, with the list");
    check(parse_settings("[console]\nlanguage = EN-gb\n", s, error) && s.language == "en-GB", "language codes are case-blind");
    check(parse_settings("[console]\nlanguage =\n", s, error) && s.language == "auto", "an empty language is auto");
    check(language_code("es-419") == "es-419" && language_code("zh-hans") == "zh-Hans" && language_code("xx").empty(),
          "language_code");
    check(parse_settings("\xEF\xBB\xBF[display]\r\nvsync = false\r\n", s, error) && !s.vsync, "a BOM and CRLF lines read");
    check(parse_settings("[DISPLAY]\nFrame_Rate = 144 # comment\n", s, error) && s.frame_rate == FrameCap::fps144,
          "names are case-blind, comments after values");
    check(parse_settings("[sound]\nchannels = surround\n", s, error) && s.channels == Channels::surround, "surround is 5.1");
    check(parse_settings("[display]\naspect = window\ninternal_scale = 150%\n", s, error) && s.aspect == Aspect::window &&
              s.internal_scale == 150,
          "aspect window is auto; a scale may say %");
    // Past its mistakes: the good lines kept, the bad ones at their defaults, the control left whole.
    std::vector<std::string> errors;
    s = parse_settings_keeping_going(
        "[display]\nframe_rate = 120\naspect = 5:4\n[nonsense]\nx = 1\n[controls]\na = key:X, pad:Nope\nb = key:B\n", errors);
    check(errors.size() == 3, "three mistakes said");
    check(s.frame_rate == FrameCap::fps120, "a good line before a bad one is kept");
    check(s.aspect == Aspect::r16_9, "the bad line is at its default");
    check(s.controls[kCtlA] == default_settings().controls[kCtlA], "a control with a bad input is left as it was");
    check(s.controls[kCtlB].size() == 1 && s.controls[kCtlB][0].key == "B", "the line after is read");
    // A section header that lost its ']': said, and the settings under it still read (not reset to their defaults).
    errors.clear();
    s = parse_settings_keeping_going("[sound\nvolume = 40\n[display]\nframe_rate = 30\n", errors);
    check(errors.size() == 1 && s.volume == 40 && s.frame_rate == FrameCap::fps30, "[sound without ']' still reads its settings");
    // A heading deleted or misspelt: the settings under it still count where they belong, unless they stand there too.
    {
        std::vector<std::string> notes;
        s = parse_settings_keeping_going("frame_rate = 30\n[controls]\nstick_curve = 150\nvolume = 40\n[consle]\nmode = docked\nx = 1\nrubbish\n"
                                         "[display]\nmuted = true\nvsync = false\n[sound]\nmuted = false\n", errors, &notes);
        check(errors.size() == 1 && notes.size() == 4, "only the misspelt heading is a mistake");
        check(s.frame_rate == FrameCap::fps30 && s.stick_curve == 150 && s.volume == 40 && s.mode == Mode::docked && !s.vsync,
              "settings under a wrong heading, or none, are read");
        check(!s.muted, "the one that stands where it belongs wins");
        check(s.controls[kCtlX] == default_settings().controls[kCtlX], "and one that doesn't read there is left");
        s = parse_settings_keeping_going("[sound]\nvolume = 40\nvolume = 60\n", errors);
        check(s.volume == 40 && errors.size() == 1 && errors[0].ends_with("the first one counts"), "twice: the first counts, and it says so");
        check(!parse_settings("[display]\nvolume = 40\n", s, error), "strictly, a wrong heading is a mistake");
        s = parse_settings_keeping_going("version = 9\n[radio]\nvolume = 3\n", errors);
        check(errors.empty() && s.volume == default_settings().volume, "a newer build's section is left alone");
    }
    // Every setting with each kind of rubbish: never a value out of its range, and never another setting lost.
    {
        Settings mine = default_settings();
        mine.frame_rate = FrameCap::fps120, mine.volume = 35, mine.stick_curve = 140, mine.touch_size = 80, mine.mode = Mode::docked;
        mine.monitor = "Screen #2", mine.balance = -20, mine.window_width = 900;
        const std::string whole = settings_text(mine);
        const auto differ = [](const Settings& a, const Settings& b) {
            const std::string x = settings_text(a), y = settings_text(b);
            size_t i = 0, j = 0, n = 0;
            while (i < x.size() && j < y.size()) {
                const size_t e = x.find('\n', i), f = y.find('\n', j);
                n += x.substr(i, e - i) != y.substr(j, f - j);
                i = e + 1, j = f + 1;
            }
            return n;
        };
        const std::string long_one(5000, '9');
        unsigned keys = 0;
        for (size_t at = 0; at < whole.size();) {
            const size_t end = whole.find('\n', at), eq = whole.find(" =", at);
            if (whole[at] != '#' && whole[at] != '[' && end > at && eq < end && !whole.substr(at, eq - at).starts_with("version")) {
                ++keys;
                for (const std::string& bad : {std::string("rubbish"), std::string(), std::string("-1"), std::string("-99999999999999999999"),
                                               std::string("99999999999999999999"), long_one, std::string("nan"), std::string("inf"),
                                               std::string("1e9"), std::string("0x10"), std::string("\""), std::string("\xff\xfe\x80"),
                                               std::string("%s%n{0}"), std::string("=")}) {
                    const std::string text = whole.substr(0, eq) + " = " + bad + whole.substr(end);
                    const Settings kept = parse_settings_keeping_going(text, errors);
                    if (kept == mine) continue;
                    Settings back;
                    if (differ(kept, mine) <= 1 && parse_settings(settings_text(kept), back, error) && back == kept) continue;
                    check(false, (whole.substr(at, eq - at) + " with rubbish leaves the rest: " + bad.substr(0, 40)).c_str());
                }
                const std::string twice = whole.substr(0, end + 1) + whole.substr(at, eq - at) + " = rubbish" + whole.substr(end);
                if (parse_settings_keeping_going(twice, errors) != mine || errors.size() != 1)
                    check(false, (whole.substr(at, eq - at) + " twice leaves the first").c_str());
            }
            at = end + 1;
        }
        check(keys > 100, "every setting was tried");
    }
    // A repeated input in one list is kept once.
    check(parse_settings("[controls]\na = key:X, key:X\n", s, error) && s.controls[kCtlA].size() == 1, "duplicates dropped");
}

static void test_versions() {
    Settings s;
    std::string error;
    // No version line: the current format.
    check(parse_settings("[display]\nframe_rate = 30\n", s, error) && s.frame_rate == FrameCap::fps30, "no version: read");
    // A newer build's file: what this build knows is read, the rest said and skipped (not mistakes).
    std::vector<std::string> errors, notes;
    s = parse_settings_keeping_going(
        "version = 7\n[display]\nframe_rate = 240\nray_tracing = true\n[network]\nhost = x\n[sound]\nvolume = 20\n", errors, &notes);
    check(errors.empty(), "a newer file's keys aren't mistakes");
    check(notes.size() == 3, "the version, the unknown key and the unknown section are said");
    check(s.frame_rate == FrameCap::fps240 && s.volume == 20, "a newer file's known keys are read");
    // Version 1's smaa becomes anti_aliasing; a file without a version line is version 1.
    check(parse_settings("[display]\nsmaa = true\n", s, error) && s.anti_aliasing == AntiAliasing::smaa, "v1 smaa = true: smaa");
    check(parse_settings("version = 1\n[display]\nsmaa = false\n", s, error) && s.anti_aliasing == AntiAliasing::off,
          "v1 smaa = false: off");
    check(parse_settings("[display]\nanti_aliasing = fxaa\nsmaa = true\n", s, error) && s.anti_aliasing == AntiAliasing::fxaa,
          "anti_aliasing wins over a v1 smaa, in either order");
    check(!parse_settings("version = 2\n[display]\nsmaa = true\n", s, error), "smaa isn't a version 2 key");
    check(parse_settings("version = 3\n[controls]\nmouse_camera = on\n", s, error) &&
          s.camera_stick_sensitivity == 100 && !s.invert_camera_x && !s.invert_camera_y,
          "older settings keep the original camera direction and sensitivity");
    check(!parse_settings("[controls]\ncamera_stick_sensitivity = 201\n", s, error), "camera stick sensitivity is bounded");
    check(!parse_settings("[display]\nanti_aliasing = msaa\n", s, error), "msaa isn't an anti-aliasing");
    check(!parse_settings("[display]\nanisotropic_filtering = 3\n", s, error) && error.find("2, 4, 8 or 16") != std::string::npos,
          "anisotropy is a power of two");
    check(!parse_settings("[display]\nanisotropic_filtering = 1\n", s, error), "anisotropy 1 isn't offered");
    check(!parse_settings("[display]\nanisotropic_filtering = 32\n", s, error) && error.find("2, 4, 8 or 16") != std::string::npos,
          "anisotropy past 16");
    check(parse_settings("[display]\nanisotropic_filtering = 16\n", s, error) && s.anisotropic_filtering == 16, "16x");
    check(parse_settings("[display]\nhud = center\nshadow_resolution = 200%\n", s, error) && s.hud == Hud::centre &&
              s.shadow_resolution == 200,
          "hud center (either spelling), shadows 200%");
    check(!parse_settings("[display]\nhud = stretched\n", s, error) && error.find("edges or centre") != std::string::npos,
          "hud is edges or centre");
    check(!parse_settings("[display]\nshadow_resolution = 300\n", s, error) && error.find("200 or 400") != std::string::npos,
          "shadow resolution 300 isn't offered");
    int version = 0;
    std::vector<std::string> e2;
    parse_settings_keeping_going("[display]\nvsync = true\n", e2, nullptr, &version);
    check(version == 1, "no version line: version 1");
    parse_settings_keeping_going(settings_text(default_settings()), e2, nullptr, &version);
    check(version == kFormatVersion, "this build's text: this version");
    check(parse_settings("[display]\nwindow_width = 0\nwindow_x = center\nwindow_y = -20\n", s, error) && s.window_width == 0 &&
              s.window_x == kWindowCentered && s.window_y == -20,
          "the window's place: center, or a number, maybe negative");
    check(!parse_settings("[display]\nwindow_width = 100\n", s, error) && !parse_settings("[display]\nwindow_x = left\n", s, error) &&
              !parse_settings("[display]\nwindow_y = 40000\n", s, error),
          "a window too small, or a place that isn't one");
    for (const char* button : {"Misc", "P1", "P4", "Touchpad"}) {
        const std::string line = std::string("[controls]\na = pad:") + button + "\n";
        check(parse_settings(line, s, error) && s.controls[kCtlA].size() == 1, "the buttons only some pads have can be bound");
        const Settings bound = s;
        check(parse_settings(settings_text(bound), s, error) && s.controls[kCtlA] == bound.controls[kCtlA], "and are written back");
    }
    {
        Settings c = default_settings();
        check(changed_settings(c).empty(), "the defaults: nothing changed");
        c.vsync = false, c.controller1 = "serial 1234", c.window_width = 800, c.window_height = 600;
        const auto changed = changed_settings(c);
        check(changed == std::vector<std::string>{"vsync = false", "controller1 = (chosen)"},
              "a changed setting shows, a controller without its identity, the window's size not");
    }
    // The same keys in a file of this version are mistakes.
    check(!parse_settings("version = 1\n[display]\nray_tracing = true\n", s, error), "an unknown key in this version");
}

static void test_files() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto temporary = fs::temp_directory_path(ec);
    check(!ec, "find the settings test's temporary parent");
    if (ec) return;
    std::random_device name;
    fs::path dir;
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto candidate = temporary / ("toad_settings_test_" + std::to_string(name()));
        if (fs::create_directory(candidate, ec)) {
            dir = std::move(candidate);
            break;
        }
        if (ec) break;
    }
    check(!dir.empty(), "reserve a private directory for this settings test");
    if (dir.empty()) return;
    const std::filesystem::path sub = dir / "qilin" / "captaintoad";  // made by load
    const std::filesystem::path file = settings_file(sub);
    check(file.filename() == "captaintoad.ini", "the file is captaintoad.ini");

    Loaded l = load_settings(sub);
    check(l.writable && l.problems.empty(), "a first start writes the defaults");
    check(l.settings == default_settings(), "a first start plays with the defaults");
    check(std::filesystem::exists(file), "the defaults are written");
    check(read_text(file) == settings_text(default_settings()), "the written file is the defaults' text");

    Settings s = default_settings();
    s.frame_rate = FrameCap::fps144, s.volume = 10, s.mode = Mode::docked;
    check(save_settings(sub, s), "save");
    {
        const auto alternate = dir / "bindings.ini";
        { std::ofstream(alternate) << "[controls]\na = key:Home\nb =\n[sound]\nvolume = 27\n"; }
        const auto starting = read_text(file);
        std::vector<std::string> errors;
        const auto options = parse_overrides({"--bindings", qilin::utf8_path(alternate)}, nullptr, errors);
        const auto run = effective(s, options);
        check(errors.empty() && overridden(options, "bindings") && run.controls[kCtlA].size() == 1
              && run.controls[kCtlA][0].key == "Home" && run.controls[kCtlB].empty(), "a separate bindings file applies for one run");
        check(run.volume == s.volume && run.frame_rate == s.frame_rate && read_text(file) == starting,
              "a bindings override leaves base settings and the profile file intact");
        { std::ofstream(alternate) << "version = 99\n[controls]\na = key:Home\n"; }
        const auto future = parse_overrides({"--bindings=" + qilin::utf8_path(alternate)}, nullptr, errors);
        check(!future.bindings && !errors.empty() && errors.back().find("newer") != std::string::npos,
              "a bindings override refuses a newer settings format");
    }
    check(!std::filesystem::exists(std::filesystem::path(file).concat(".tmp")), "no temporary file left");
    {
        const auto old_temporary = std::filesystem::path(file).concat(".tmp");
        std::filesystem::create_directory(old_temporary);
        check(save_settings(sub, s) && std::filesystem::is_directory(old_temporary),
              "saving uses a fresh temporary without consuming an existing .tmp path");
        std::filesystem::remove(old_temporary);
    }
    l = load_settings(sub);
    check(l.settings == s && l.problems.empty(), "saved settings load back");

    // A file with a mistake: the good lines kept, the old file kept beside it, a clean one written.
    write_text(file, "[display]\nframe_rate = 120\nvsync = maybe\n");
    l = load_settings(sub);
    check(l.settings.frame_rate == FrameCap::fps120 && l.settings.vsync, "a mistaken file's good lines are kept");
    check(!l.problems.empty() && l.problems[0].english() == "Settings in captaintoad.ini that didn't read are back at their defaults:", "the mistake is told");
    check(read_text(std::filesystem::path(file).concat(".bad")) == "[display]\nframe_rate = 120\nvsync = maybe\n",
          "the old file is kept as .bad");
    Settings again;
    std::string error;
    check(parse_settings(read_text(file), again, error) && again == l.settings, "a clean file is written in its place");
    const auto backup_slot = std::filesystem::path(file).concat(".bad.1");
    std::filesystem::create_directory(backup_slot);
    const std::string later_error = "[display]\nframe_rate = 60\nvsync = neither\n";
    write_text(file, later_error);
    l = load_settings(sub);
    check(l.writable && std::filesystem::is_directory(backup_slot) &&
              read_text(std::filesystem::path(file).concat(".bad.2")) == later_error &&
              read_text(std::filesystem::path(file).concat(".bad")) == "[display]\nframe_rate = 120\nvsync = maybe\n",
          "repair uses the next available backup slot and preserves earlier entries");

    // A version 1 file is read as it was meant and written again in this version.
    write_text(file, "version = 1\n[display]\nsmaa = true\nframe_rate = 120\n");
    l = load_settings(sub);
    check(l.problems.empty() && l.settings.anti_aliasing == AntiAliasing::smaa && l.settings.frame_rate == FrameCap::fps120,
          "a version 1 file loads, smaa migrated");
    check(read_text(file) == settings_text(l.settings), "a version 1 file is written again in this version");
    check(has_line(read_text(file), "anti_aliasing = smaa") && !has_line(read_text(file), "smaa = true"), "smaa rewritten");

    // Notepad's "Unicode" (UTF-16 with a byte order mark, either order) and old Mac line ends (a lone CR) are read,
    // not taken for a file of mistakes and replaced by the defaults.
    {
        const std::string utf8 = "[display]\r\nframe_rate = 30\r\n[sound]\r\nsound_device = \"Haut-parleurs \xC3\xA9\xF0\x9F\x8E\xA7\"\r\n";
        const auto utf16 = [&](bool le) {
            std::string out = le ? std::string("\xFF\xFE") : std::string("\xFE\xFF");
            const auto unit = [&](uint32_t u) {
                const char hi = char(u >> 8), lo = char(u & 0xFF);
                out += le ? lo : hi, out += le ? hi : lo;
            };
            for (size_t i = 0; i < utf8.size();) {  // (decode the UTF-8 above, encode as UTF-16)
                const uint8_t c = uint8_t(utf8[i]);
                uint32_t cp = c;
                size_t n = 1;
                if (c >= 0xF0) cp = c & 0x07u, n = 4;
                else if (c >= 0xE0) cp = c & 0x0Fu, n = 3;
                else if (c >= 0xC0) cp = c & 0x1Fu, n = 2;
                for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (uint8_t(utf8[i + k]) & 0x3Fu);
                i += n;
                if (cp >= 0x10000) unit(0xD800 + ((cp - 0x10000) >> 10)), unit(0xDC00 + ((cp - 0x10000) & 0x3FF));
                else unit(cp);
            }
            return out;
        };
        for (const bool le : {true, false}) {
            Settings u;
            std::string why;
            check(parse_settings(utf16(le), u, why) && u.frame_rate == FrameCap::fps30 &&
                      u.sound_device == "Haut-parleurs \xC3\xA9\xF0\x9F\x8E\xA7",
                  le ? "a UTF-16 LE file is read" : "a UTF-16 BE file is read");
        }
        Settings cr;
        std::string why;
        check(parse_settings("[display]\nfullscreen = on\nvsync = No\nsmooth = 1\n", cr, why) && cr.fullscreen &&
                  !cr.vsync && cr.smooth,
              "a hand-written on/No/1 is a true or false");
        check(!parse_settings("[display]\nfullscreen = maybe\n", cr, why), "maybe is still a mistake");
        check(parse_settings("[display]\rframe_rate = 30\r[sound]\rvolume = 40\r", cr, why) &&
                  cr.frame_rate == FrameCap::fps30 && cr.volume == 40,
              "a file with lone CR line ends is read line by line");
        write_text(file, utf16(true));
        l = load_settings(sub);
        check(l.problems.empty() && l.settings.frame_rate == FrameCap::fps30, "a UTF-16 file loads without problems");
        const auto complete = utf16(true);
        const auto partial = complete + '\xff';
        check(!parse_settings(partial, cr, why) && why.find("UTF-16") != std::string::npos,
              "strict parsing reports a partial UTF-16 code unit");
        write_text(file, partial);
        l = load_settings(sub);
        check(!l.problems.empty() && l.settings.frame_rate == FrameCap::fps30 &&
                  read_text(std::filesystem::path(file).concat(".bad.3")) == partial,
              "recovering UTF-16 preserves the complete settings and backs up the original bytes");
    }

    // A settings file that is a symbolic link (kept with the player's other files) is written where it points;
    // the link stays. (Skipped where links can't be made: Windows without Developer Mode.)
    {
        const std::filesystem::path real = dir / "elsewhere.ini";
        write_text(real, "[display]\nframe_rate = 60\n");
        std::filesystem::remove(file, ec);
        std::filesystem::create_symlink(real, file, ec);
        if (!ec) {
            Settings linked = default_settings();
            linked.frame_rate = FrameCap::fps240;
            check(save_settings(sub, linked), "save through a link");
            check(std::filesystem::is_symlink(std::filesystem::symlink_status(file)), "the link is still a link");
            check(has_line(read_text(real), "frame_rate = 240"), "the linked file has the settings");
            std::filesystem::remove(file, ec);
        } else {
            std::printf("(symbolic links can't be made here: %s; that check skipped)\n", ec.message().c_str());
        }
    }

    // A power cut can leave the file empty or full of zeros: the copy of the last one that read well is taken.
    {
        const auto last = std::filesystem::path(file).concat(".last");
        write_text(file, "[display]\nframe_rate = 120\n[sound]\nvolume = 15\nsound_latency = 75\n");
        l = load_settings(sub);
        check(!l.restored && has_line(read_text(last), "volume = 15"), "a file that reads well is kept as .last");
        for (const std::string& lost : {std::string(), std::string(300, '\0'), std::string("\r\n \n")}) {
            write_text(file, lost);
            l = load_settings(sub);
            check(l.restored && l.writable && l.problems.size() == 1 && l.settings.volume == 15 &&
                      l.settings.frame_rate == FrameCap::fps120 && read_text(file) == settings_text(l.settings),
                  "an empty file: the settings of the last start are back, and written");
        }
        // One that breaks off, wherever it does: what's there counts, the rest is that copy's.
        {
            Settings mine = default_settings();
            mine.volume = 35, mine.stick_curve = 140, mine.frame_rate = FrameCap::fps30;
            mine.sound_latency_ms = 120;
            const std::string whole = settings_text(mine), kept_last = read_text(last);
            const Settings theirs = l.settings;
            for (size_t cut = whole.find("\n") + 2; cut < whole.size(); cut += 1511) {
                if (whole[cut - 1] == '\n' || cut > whole.find("\nsound_latency = ")) continue;
                write_text(file, whole.substr(0, cut) + std::string(cut % 2 ? 0 : 60, '\0'));
                l = load_settings(sub);
                const bool rate = cut > whole.find('\n', whole.find("\nframe_rate = ") + 1), curve = cut > whole.find('\n', whole.find("\nstick_curve = ") + 1),
                           volume = cut > whole.find('\n', whole.find("\nvolume = ") + 1);
                if (l.restored && l.writable && l.problems.size() == 1 && l.settings.frame_rate == (rate ? mine : theirs).frame_rate &&
                    l.settings.stick_curve == (curve ? mine : theirs).stick_curve && l.settings.volume == (volume ? mine : theirs).volume &&
                    read_text(file) == settings_text(l.settings) && read_text(last) == kept_last)
                    continue;
                check(false, ("a file cut at byte " + std::to_string(cut) + " has its rest from the copy").c_str());
            }
            const size_t last_value = whole.rfind("sound_latency = ") + std::string_view("sound_latency = ").size();
            write_text(file, whole.substr(0, last_value + 2) + std::string(60, '\0'));
            l = load_settings(sub);
            check(l.restored && l.settings.sound_latency_ms == 75 && l.settings.volume == mine.volume &&
                      read_text(file) == settings_text(l.settings) && read_text(last) == kept_last,
                  "a zero-padded partial final setting comes from the last good copy");
            write_text(file, whole + std::string(60, '\0'));
            l = load_settings(sub);
            check(l.restored && l.settings.sound_latency_ms == 120 && read_text(file) == whole && read_text(last) == kept_last,
                  "zero padding after the last complete line preserves its value");
        }
        write_text(file, "[sound]\nvolume = loud\n");
        l = load_settings(sub);
        check(!l.restored && read_text(last).find("volume = 15") != std::string::npos, "a file with a mistake isn't kept as .last");
        auto without_newline = settings_text(l.settings);
        without_newline.pop_back();
        write_text(file, without_newline);
        l = load_settings(sub);
        check(!l.restored && read_text(file) == without_newline, "an edit with no trailing newline remains readable");
        std::filesystem::remove(last, ec);
        write_text(file, "");
        l = load_settings(sub);
        check(!l.restored && l.settings == default_settings() && !std::filesystem::exists(last), "empty and no copy: the defaults");
        const std::string whole = settings_text(l.settings);
        write_text(file, whole.substr(0, whole.size() / 2));
        l = load_settings(sub);
        check(!l.restored && !l.problems.empty() && l.settings == default_settings() && read_text(file) == whole, "cut short and no copy: said");
    }

    // Written only where something changed; an edit made meanwhile is kept beside it.
    {
        std::filesystem::remove(file, ec);
        const auto beside = std::filesystem::path(file).concat(".edited");
        std::filesystem::remove(beside, ec);
        l = load_settings(sub);
        check(l.first_start && !load_settings(sub).first_start, "the first start is told, once");
        const auto old = std::filesystem::last_write_time(file, ec) - std::chrono::hours(1);
        std::filesystem::last_write_time(file, old, ec);
        check(save_settings(sub, l.settings) && std::filesystem::last_write_time(file, ec) == old,
              "the same settings aren't written again");
        Settings mine = l.settings;
        mine.volume = 30;
        check(save_settings(sub, mine) && !std::filesystem::exists(beside), "changed here: no copy");
        const std::string by_hand = "[display]\nframe_rate = 30\n";
        write_text(file, by_hand);
        mine.volume = 20;
        check(save_settings(sub, mine) && read_text(beside) == by_hand && has_line(read_text(file), "volume = 20"),
              "an edit made while the game runs is kept as .edited");

        std::filesystem::remove(beside, ec);
        check(std::filesystem::create_directory(beside, ec), "block publication of the edit backup");
        write_text(file, by_hand);
        mine.volume = 25;
        check(!save_settings(sub, mine) && read_text(file) == by_hand,
              "a failed edit backup leaves the original settings intact");
        std::filesystem::remove(beside, ec);
        check(save_settings(sub, mine) && read_text(beside) == by_hand && has_line(read_text(file), "volume = 25"),
              "retrying after the backup is available preserves the edit and saves the settings");

        const std::string oversized = "#" + std::string(2 * 1024 * 1024, 'x');
        write_text(file, oversized);
        mine.volume = 35;
        check(!save_settings(sub, mine) && read_text(file) == oversized,
              "saving leaves an existing file over the read limit intact");
    }

    // A newer build's file is read and left as it is.
    const std::string newer = "version = 9\n[display]\nframe_rate = 30\nfuture = 1\n";
    write_text(file, newer);
    l = load_settings(sub);
    check(l.settings.frame_rate == FrameCap::fps30, "a newer file's known keys load");
    check(read_text(file) == newer, "a newer file isn't rewritten at load");
    check(!l.problems.empty(), "a newer file is told");
    l.settings.frame_rate = FrameCap::fps144;
    check(!l.writable && !save_settings(sub, l.settings) && read_text(file) == newer,
          "saving a change in an older build preserves the newer file");
    const std::string newer_values = "version = 9\n[display]\nframe_rate = 360\nfullscreen = true\nfuture = 1\n";
    write_text(file, newer_values);
    l = load_settings(sub);
    check(l.settings.frame_rate == default_settings().frame_rate && l.settings.fullscreen,
          "an unsupported value falls back while compatible values load");
    check(!l.writable && read_text(file) == newer_values, "a newer file with unsupported values is not repaired");
    Settings future;
    check(parse_settings("version = 10000\n[display]\nfullscreen = true\n", future, error) &&
              future.fullscreen && !future.save_allowed,
          "direct parsing keeps settings from a higher format version read-only");
    std::filesystem::remove_all(dir, ec);
}

static const char* fake_env(const char* name) {
    static const std::map<std::string, std::string> env = {
        {"TOAD_HANDHELD", "0"}, {"TOAD_FPS", "120"}, {"TOAD_LANGUAGE", "fr-ca"}, {"TOAD_ASPECT", "21:9"}, {"TOAD_SCALE", "nope"}, {"TOAD_VOLUME", "50"},
        {"TOAD_HUD", "centre"}, {"TOAD_SHADOWS", "400"}};
    const auto it = env.find(name);
    return it == env.end() ? nullptr : it->second.c_str();
}

static void test_overrides() {
    std::vector<std::string> missing_game_errors;
    const Overrides without_game = parse_overrides({"--game", "--aspect=window"}, nullptr, missing_game_errors);
    check(missing_game_errors.empty() && without_game.has_aspect && without_game.aspect == Aspect::window,
          "a missing game folder does not absorb a display option");
    std::vector<std::string> errors;
    const Overrides o = parse_overrides({"--game", "x", "--fps", "240", "--windowed", "--surround", "--scale", "200",
                                         "--no-interpolate", "--volume"},
                                        fake_env, errors);
    check(o.has_mode && o.mode == Mode::docked, "TOAD_HANDHELD=0: docked");
    check(o.has_frame_rate && o.frame_rate == FrameCap::fps240, "the command line wins over the environment");
    check(o.has_aspect && o.aspect == Aspect::r21_9, "TOAD_ASPECT");
    check(o.has_scale && o.internal_scale == 200, "--scale");
    check(o.has_fullscreen && !o.fullscreen, "--windowed");
    check(o.has_channels && o.channels == Channels::surround, "--surround");
    check(o.has_interpolate && !o.interpolate, "--no-interpolate");
    check(o.has_volume && o.volume == 50, "TOAD_VOLUME");
    check(o.has_language && o.language == "fr-CA", "TOAD_LANGUAGE, spelled as the codes are");
    check(o.has_hud && o.hud == Hud::centre && overridden(o, "hud"), "TOAD_HUD");
    check(o.has_shadows && o.shadow_resolution == 400 && overridden(o, "shadow_resolution"), "TOAD_SHADOWS");
    std::vector<std::string> errs3;
    const Overrides sh = parse_overrides({"--shadows", "200%", "--hud", "edges"}, fake_env, errs3);
    check(errs3.size() == 1 && sh.shadow_resolution == 200 && sh.hud == Hud::edges, "--shadows and --hud win over the environment");
    const Settings eh = effective(default_settings(), sh);
    check(eh.shadow_resolution == 200 && eh.hud == Hud::edges, "effective takes the HUD and shadows");
    parse_overrides({"--shadows", "300"}, nullptr, errs3);
    check(errs3.size() == 2, "a bad --shadows is said");
    std::vector<std::string> errs2;
    {  // any setting, by its name in the file
        std::vector<std::string> wrong;
        const Overrides any = parse_overrides({"--set", "music_volume=0", "--set=balance = -20", "--set", "nothing=1", "--set", "music_volume=900",
                                               "--set", "gamma"}, [](const char* n) { return std::string_view(n) == "TOAD_SET" ? "night_mode=true; music_volume=5" : nullptr; }, wrong);
        Settings mine = default_settings();
        mine.volume = 40, mine.sound_device = "Headset";
        const Settings run = effective(mine, any);
        check(run.music_volume == 0 && run.balance == -20 && run.night_mode && run.volume == 40 && run.sound_device == "Headset",
              "--set and TOAD_SET, the command line's over the environment's, the rest as it was");
        check(wrong.size() == 3 && overridden(any, "night_mode") && !overridden(any, "volume"), "a name or a value there isn't is said");
    }
    {
        const auto env = [](const char* name) {
            return std::string_view(name) == "TOAD_SET"
                       ? R"(monitor = "Display ""A; B"" #2"; mods_off = "Two; Toads/Other"; gpu = Board"X; volume=15)"
                       : nullptr;
        };
        std::vector<std::string> quoted_errors;
        const Overrides options = parse_overrides({}, env, quoted_errors);
        const Settings run = effective(default_settings(), options);
        check(quoted_errors.empty() && run.monitor == "Display \"A; B\" #2" && run.mods_off == "Two; Toads/Other" &&
                  run.gpu == "Board\"X" && run.volume == 15,
              "TOAD_SET preserves semicolons and doubled quotes inside quoted values before reading the next assignment");
        const auto unclosed = [](const char* name) {
            return std::string_view(name) == "TOAD_SET" ? "monitor = \"Unclosed; volume=15" : nullptr;
        };
        const Overrides recovered = parse_overrides({}, unclosed, quoted_errors);
        check(quoted_errors.size() == 1 && !overridden(recovered, "monitor") && effective(default_settings(), recovered).volume == 15,
              "an unclosed TOAD_SET value is reported and the next assignment is read");
        const auto quoted_next = [](const char* name) {
            static const std::string settings = std::string(4096, ';') + R"(monitor="Unclosed; mods_off="Two Toads" # comment; volume=15)";
            return std::string_view(name) == "TOAD_SET" ? settings.c_str() : nullptr;
        };
        quoted_errors.clear();
        const Overrides next = parse_overrides({}, quoted_next, quoted_errors);
        const Settings recovered_next = effective(default_settings(), next);
        check(quoted_errors.size() == 1 && !overridden(next, "monitor") && recovered_next.mods_off == "Two Toads" &&
                  recovered_next.volume == 15,
              "a broken quote does not swallow the next quoted TOAD_SET assignment");
    }
    {
        std::vector<std::string> wrong;
        const auto env = [](const char* n) { return std::string_view(n) == "TOAD_SET" ? "frame_rate=30; volume=5" : nullptr; };
        const Overrides later = parse_overrides({"--fps", "120", "--set", "volume=7"}, env, wrong);
        const Settings run = effective(default_settings(), later);
        check(run.frame_rate == FrameCap::fps120 && run.volume == 7 && *override_source(later, "frame_rate") == "--fps 120",
              "an option of its own on the command line wins over TOAD_SET");
        Settings mine = default_settings();
        mine.controls[kCtlFastForward].clear();
        const Overrides any = parse_overrides({"--set", "fast_forward=key:Tab", "--set", "MONITOR=Screen #2", "--set", "version=9"}, nullptr, wrong);
        const Settings bound = effective(mine, any);
        check(bound.controls[kCtlFastForward].size() == 1, "--set gives an input to a control that has none");
        check(bound.monitor == "Screen #2", "a name with a # in it, and a key in capitals");
        check(wrong.size() == 1 && wrong[0].find("version") != std::string::npos, "the file's version is no setting");
        set_original_display(mine, true);
        const Settings compared = effective(mine, any);
        check(compared.enhanced_display && compared.monitor == "Screen #2", "the original picture to compare goes on beside a --set");
    }
    {
        Settings s;
        std::string error;
        check(parse_settings("version = 4\n[sound]\nvolume = 80 %\nmuted = yes\nsound_latency = 60 ms\nmusic_volume = 30%\n", s, error) &&
                  s.volume == 80 && s.muted && s.sound_latency_ms == 60 && s.music_volume == 30, "numbers with their units");
        check(!parse_settings("version = 4\n[sound]\nvolume = 80 ms\n", s, error), "another's unit isn't taken");
    }
    const Overrides lang = parse_overrides({"--language", "ja"}, fake_env, errs2);
    check(lang.language == "ja" && overridden(lang, "language"), "--language wins over TOAD_LANGUAGE");
    check(effective(default_settings(), lang).language == "ja", "effective takes the language");
    parse_overrides({"--language", "xx"}, nullptr, errs2);
    check(!errs2.empty(), "a bad --language is said");
    check(errors.size() == 2, "a bad TOAD_SCALE and a --volume without a value are said");
    check(overridden(o, "frame_rate") && !overridden(o, "vsync"), "overridden() by key");
    const auto* frame_rate_source = override_source(o, "frame_rate");
    const auto* shadow_source = override_source(o, "shadow_resolution");
    check(frame_rate_source && *frame_rate_source == "--fps 240" &&
              shadow_source && *shadow_source == "TOAD_SHADOWS=400" && !override_source(o, "vsync"),
          "each override identifies its own source and reports the command line over the environment");
    // --name=value is taken; an option missing its value leaves the next option alone; a misspelt one is said.
    std::vector<std::string> errs4;
    const Overrides eqs = parse_overrides({"--fps=144", "--aspect=21:9", "--trace", "--headless", "--game=x"}, nullptr, errs4);
    check(errs4.empty() && eqs.frame_rate == FrameCap::fps144 && eqs.aspect == Aspect::r21_9, "--fps=144 and --aspect=21:9");
    const Overrides next = parse_overrides({"--fps", "--fullscreen"}, nullptr, errs4);
    check(errs4.size() == 1 && next.has_fullscreen && next.fullscreen && !next.has_frame_rate, "--fps --fullscreen keeps --fullscreen");
    errs4.clear();
    parse_overrides({"--fulscreen", "--windowed=1"}, nullptr, errs4);
    check(errs4.size() == 2 && errs4[0].find("--fulscreen") != std::string::npos, "a misspelt option and a value on a flag are said");

    errs4.clear();
    const auto channels = parse_overrides({"--stereo", "--channels=6", "--channels", "8"}, nullptr, errs4);
    const auto* source = override_source(channels, "channels");
    check(channels.has_channels && channels.channels == Channels::surround && errs4.size() == 1 &&
              source && *source == "--channels=6", "a bad channel count leaves the prior command-line value in effect");
    errs4.clear();
    parse_overrides({"--trace=1", "--headless="}, nullptr, errs4);
    check(errs4 == std::vector<std::string>{"--trace=1: --trace takes no value", "--headless=: --headless takes no value"},
          "the program's flags report unexpected values");

    Settings base = default_settings();
    base.frame_rate = FrameCap::fps30;
    const Settings e = effective(base, o);
    check(e.frame_rate == FrameCap::fps240 && e.mode == Mode::docked && e.internal_scale == 200, "effective takes the overrides");
    check(base.frame_rate == FrameCap::fps30, "the base (what is saved) is left alone");
    const Overrides none = parse_overrides({"--game", "x"}, nullptr, errors);
    check(effective(base, none) == base, "no overrides: the base");
    check(none.said.empty(), "nothing said");

    base.monitor = "Saved Display";
    base.gpu = "Saved GPU";
    base.sound_device = "Saved Audio";
    std::vector<std::string> device_errors;
    const auto devices = parse_overrides({"--monitor", "Screen #2", "--gpu=auto", "--sound-device", "USB Audio",
                                          "--sound-device=", "--monitor=\nInvalid"}, nullptr, device_errors);
    const Settings live = effective(base, devices);
    check(device_errors.size() == 2 && live.monitor == "Screen #2" && live.gpu.empty() && live.sound_device == "USB Audio",
          "device overrides retain exact names and invalid replacements preserve their valid predecessors");
    check(base.monitor == "Saved Display" && base.gpu == "Saved GPU" && base.sound_device == "Saved Audio",
          "device overrides preserve saved preferences");
    const auto* sound_source = override_source(devices, "sound_device");
    check(overridden(devices, "monitor") && overridden(devices, "gpu") && overridden(devices, "sound_device") &&
              sound_source && *sound_source == "--sound-device USB Audio",
          "device overrides report their source even when selecting an automatic device");

    const auto performance_env = [](const char* name) -> const char* {
        const std::string_view key(name);
        if (key == "TOAD_VSYNC") return "on";
        if (key == "TOAD_PAUSE_UNFOCUSED") return "off";
        if (key == "TOAD_SOUND_LATENCY") return "50";
        return nullptr;
    };
    std::vector<std::string> performance_errors;
    const auto ambient = parse_overrides({}, performance_env, performance_errors);
    check(ambient.vsync == true && ambient.pause_unfocused == false && ambient.sound_latency_ms == 50u,
          "the environment can choose Vsync, focus pauses and sound latency for one run");
    const auto performance = parse_overrides({"--no-vsync", "--pause-unfocused", "--sound-latency", "25",
                                              "--sound-latency=201"}, performance_env, performance_errors);
    const auto applied = effective(base, performance);
    check(performance_errors.size() == 1 && !applied.vsync && applied.pause_unfocused && applied.sound_latency_ms == 25 &&
              base.vsync && base.sound_latency_ms == 40, "performance flags override the environment and preserve saved settings");
    check(overridden(performance, "vsync") && overridden(performance, "pause_unfocused") &&
              overridden(performance, "sound_latency") && override_source(performance, "sound_latency") &&
              *override_source(performance, "sound_latency") == "--sound-latency 25",
          "an invalid latency leaves its prior value and source intact");
}

// Every setting of the file through --set, with values that fit and don't: the one line changes and no other, what is
// written reads back as it was, and a refused value leaves everything alone. Then settings drawn at random, all at once.
static void test_every_setting() {
    const auto lines = [](const std::string& text) {
        std::vector<std::string> found;
        for (size_t at = 0; at < text.size();) {
            const size_t end = std::min(text.find('\n', at), text.size());
            if (end > at && text[at] != '#' && text[at] != '[') found.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        return found;
    };
    const char* const values[] = {"true", "false", "on", "0", "1", "2", "3", "4", "5", "8", "10", "16", "20", "50", "75", "80 %", "100",
                                  "120", "144", "150", "200", "240", "400", "1000", "9999", "-100", "-7", "auto", "unlocked", "center",
                                  "edges", "centre", "16:10", "21:9", "32:9", "fit", "stretch", "integer", "crt", "plain", "red", "off",
                                  "fxaa", "smaa", "native", "quality", "docked", "handheld", "ja", "pt-BR", "stereo", "5.1", "zl", "a",
                                  "key:T", "pad:LB, key:Q, mouse:WheelUp", "A \"name\" #3", "One/Two", "", " ", "\t", "[x]", "=", "nan", "1e3"};
    const std::vector<std::string> usual = lines(settings_text(default_settings()));
    std::map<std::string, std::vector<std::string>> taken;
    std::string wrong;
    for (const std::string& line : usual) {
        const std::string key = line.substr(0, line.find(' '));
        for (const char* value : values) {
            std::vector<std::string> errors;
            const Overrides o = parse_overrides({"--set", key + "=" + value}, nullptr, errors);
            const Settings now = effective(default_settings(), o);
            if (!errors.empty()) {
                if (!(now == default_settings())) wrong += key + " refused " + value + " but changed; ";
                continue;
            }
            if (key != "version") taken[key].push_back(value);
            const std::vector<std::string> after = lines(settings_text(now));
            for (size_t i = 0; i < usual.size() && after.size() == usual.size(); ++i)
                if (after[i] != usual[i] && !after[i].starts_with(key + " ")) wrong += key + "=" + value + " changed " + after[i] + "; ";
            Settings back;
            std::string error;
            if (after.size() != usual.size() || !parse_settings(settings_text(now), back, error) || !(back == now))
                wrong += key + "=" + value + " doesn't read back (" + error + "); ";
        }
    }
    check(wrong.empty(), wrong.c_str());
    std::string none;
    for (const std::string& line : usual)
        if (const std::string key = line.substr(0, line.find(' ')); key != "version" && taken[key].empty()) none += key + " ";
    check(none.empty(), ("no value there is was taken by: " + none).c_str());

    std::mt19937 dice(1);
    for (int round = 0; round < 300; ++round) {
        std::vector<std::string> args, errors;
        for (const auto& [key, those] : taken)
            if (!those.empty() && dice() % 2) args.insert(args.end(), {"--set", key + "=" + those[dice() % those.size()]});
        const Settings now = effective(default_settings(), parse_overrides(args, nullptr, errors));
        Settings back;
        std::string error;
        if (parse_settings(settings_text(now), back, error) && back == now) continue;
        check(false, ("settings drawn at random read back: " + error).c_str());
        break;
    }
    // And a file with bytes changed at random: something is always left to play with, and it writes and reads.
    const std::string whole = settings_text(default_settings());
    for (int round = 0; round < 400; ++round) {
        std::string text = whole;
        for (int i = 0; i < 12; ++i) text[dice() % text.size()] = char(dice());
        if (round % 4 == 0) text.resize(dice() % text.size());
        std::vector<std::string> errors;
        Settings kept = parse_settings_keeping_going(text, errors);
        kept.save_allowed = true;  // (a version made higher by the damage: such a file is never written over)
        Settings back;
        std::string error;
        if (parse_settings(settings_text(kept), back, error) && back == kept) continue;
        check(false, ("a damaged file leaves settings that write and read: " + error).c_str());
        break;
    }
}

static void test_conversions() {
    Settings s = default_settings();
    check(frame_rate_of(s) == 60, "60");
    s.frame_rate = FrameCap::fps144;
    check(frame_rate_of(s) == 144, "144");
    s.frame_rate = FrameCap::unlocked;
    check(frame_rate_of(s) == kUnlockedFps, "unlocked");
    check(display_aspect_of(s, 2.0f) == 0.0f, "16:9 is the game's own (0)");
    s.aspect = Aspect::r16_10;
    check(display_aspect_of(s, 2.0f) == 0.0f, "16:10 draws at 16:9");
    s.aspect = Aspect::r21_9;
    check(near(display_aspect_of(s, 0.0f), 21.0 / 9.0), "21:9");
    s.aspect = Aspect::r32_9;
    check(near(display_aspect_of(s, 0.0f), 32.0 / 9.0), "32:9");
    s.aspect = Aspect::window;
    check(near(display_aspect_of(s, 2.4f), 2.4) && display_aspect_of(s, 0.0f) == 0.0f, "auto: the window's");
    check(display_aspect_of(s, std::numeric_limits<float>::infinity()) == 0.0f,
          "auto: an infinite window aspect uses the default");
    check(near(internal_scale_of(s, 1440.0f), 1.0), "100%");
    s.internal_scale = 150;
    check(near(internal_scale_of(s, 0.0f), 1.5), "150%");
    s.internal_scale = 0;
    s.mode = Mode::docked;
    check(near(internal_scale_of(s, 1440.0f), 1.25) && near(internal_scale_of(s, 2160.0f), 2.0), "auto docked: over 1080");
    s.mode = Mode::handheld;
    check(near(internal_scale_of(s, 1440.0f), 2.0) && near(internal_scale_of(s, 1080.0f), 1.5), "auto handheld: over 720");
    check(near(internal_scale_of(s, 0.0f), 1.0), "auto without a window: 1");
    check(internal_scale_of(s, std::numeric_limits<float>::infinity()) == 1.0f,
          "auto: an infinite window height uses the default scale");
    // The picture's area on the window: all of it at the window's shape, else the largest of the shape inside it.
    {
        Settings a = default_settings();
        a.aspect = Aspect::r21_9;
        PictureArea pa = picture_area_of(a, 3440, 1440);
        check(pa.width == 3440 && pa.height == 1440, "area: 21:9 on 3440x1440 is the whole window");
        a.aspect = Aspect::r16_9;
        pa = picture_area_of(a, 3440, 1440);
        check(pa.width == 2560 && pa.height == 1440, "area: 16:9 on 3440x1440 is 2560x1440");
        pa = picture_area_of(a, 1920, 1200);
        check(pa.width == 1920 && pa.height == 1080, "area: 16:9 on 1920x1200 is 1920x1080");
        a.scaling = host::Scaling::stretch;
        pa = picture_area_of(a, 1920, 1200);
        check(pa.width == 1920 && pa.height == 1200, "area: stretch fills a taller window at a fixed aspect");
        a.aspect = Aspect::r21_9;
        pa = picture_area_of(a, 1920, 1080);
        check(pa.width == 1920 && pa.height == 1080, "area: stretch fills a narrower window at a fixed aspect");
        a.scaling = host::Scaling::fit;
        a.aspect = Aspect::window;  // (a frame buffer is never narrower than 16:9)
        pa = picture_area_of(a, 1280, 800);
        check(pa.width == 1280 && pa.height == 720, "area: the window's own shape on 1280x800 is 1280x720 as well");
        pa = picture_area_of(a, 0, 0);
        const unsigned max_extent = std::numeric_limits<unsigned>::max();
        a.aspect = Aspect::r16_9;
        const auto large = picture_area_of(a, max_extent, max_extent);
        check(large.width == max_extent && large.height == (uint64_t(max_extent) * 9 + 8) / 16,
              "picture area calculates an extent beyond the range of a signed 32-bit long");
        check(pa.width == 0 && pa.height == 0, "area: no window: none");
        a.internal_scale = 0;
        check(near(internal_factor_of(a), 1.0), "factor: auto is the display's own");
        a.internal_scale = 300;
        check(near(internal_factor_of(a), 3.0), "factor: 300% is x3");
    }
    check(near(mouse_counts_of(s), 40.0), "mouse sensitivity 100%: 40 counts");
    s.mouse_sensitivity = 200;
    check(near(mouse_counts_of(s), 20.0), "200%: 20 counts");
    check(output_channels_of(s) == 2, "stereo: 2");
    s.channels = Channels::surround;
    check(output_channels_of(s) == 6, "5.1: 6");
    s.fsr = true, s.sharpness = 40, s.vsync = false;
    const host::Picture p = picture_of(s);
    check(p.fsr && near(p.sharpness, 0.4) && !p.vsync, "the picture");
    check(p.look == host::Look::plain, "the look is plain unless chosen");
    s.look = host::Look::crt, s.scanlines = 25, s.mask = 75;
    const host::Picture tube = picture_of(s);
    check(tube.look == host::Look::crt && near(tube.scanlines, 0.25) && near(tube.mask, 0.75) && tube.crt_lines == kCrtLines,
          "the CRT look");
    s.monitor = "Left", s.gpu = "A card", s.fullscreen = true, s.window_width = 900, s.menu_scale = 150, s.volume = 12;
    s.internal_scale = 400, s.frame_rate = FrameCap::fps30, s.aspect = Aspect::r32_9;
    default_picture(s);
    check(s.monitor == "Left" && s.gpu == "A card" && s.fullscreen && s.window_width == 900 && s.menu_scale == 150 && s.volume == 12,
          "the picture's defaults leave the window, the display, the card and the rest alone");
    const Settings usual = default_settings();
    Settings put = usual;
    put.monitor = s.monitor, put.gpu = s.gpu, put.fullscreen = true, put.window_width = 900, put.menu_scale = 150;
    put.volume = 12, put.channels = s.channels, put.mouse_sensitivity = s.mouse_sensitivity;
    check(changed_settings(s) == changed_settings(put), "and put every picture setting back");

    s = usual;
    s.volume = 5, s.music_volume = 0, s.effects_volume = 1, s.mono = true, s.balance = 40, s.night_mode = true, s.sound_latency_ms = 90, s.sound_device = "Headset";
    s.mute_unfocused = true, s.channels = Channels::surround;
    s.stick_curve = 200, s.rumble_strength = 10, s.invert_camera_y = true, s.mouse_camera = true, s.touch_size = 60;
    s.pointer_toggle = kCtlL, s.controller1 = "pad", s.controls[kCtlA] = {};
    Settings sound = s, handling = s;
    default_sound(sound);
    check(changed_settings(sound).size() + 9 == changed_settings(s).size() && sound.volume == 100 && sound.sound_device == "Headset",
          "the sound's defaults: the nine changed, the device and the rest as they were");
    default_handling(handling);
    check(handling.stick_curve == 100 && !handling.invert_camera_y && handling.pointer_toggle == usual.pointer_toggle &&
              handling.controller1 == "pad" && handling.controls[kCtlA].empty() && handling.volume == 5,
          "the handling's defaults leave the bindings, who plays with what and the sound");

    Settings fine = usual;
    fine.scanlines = 11, fine.frame_rate = FrameCap::fps120;
    set_picture_preset(fine, PicturePreset::best);
    check(fine.internal_scale == 200 && fine.shadow_resolution == 400 && !fine.fsr && fine.scanlines == 11 &&
              fine.frame_rate == FrameCap::fps120, "a preset sets the quality and nothing of the taste");
    Settings light = fine;
    set_original_display(light, true);
    set_picture_preset(light, PicturePreset::light);
    std::string error;
    Settings read_back;
    check(!light.enhanced_display && light.internal_scale == 75 && light.fsr && light.frame_rate == FrameCap::fps120 &&
              parse_settings(settings_text(light), read_back, error) && read_back == light,
          "a preset chosen while comparing with the original ends the comparison, and is kept in the file");

    Settings mods;
    leave_mod_out(mods, "Blue hat", true), leave_mod_out(mods, "Hard, very # hard", true), leave_mod_out(mods, "Blue hat", true);
    check(mods_left_out(mods) == std::vector<std::string>{"Hard, very # hard", "Blue hat"}, "mods left out, each once");
    check(parse_settings(settings_text(mods), read_back, error) && mods_left_out(read_back) == mods_left_out(mods),
          "their names come back from the file as they are");
    leave_mod_out(mods, "Hard, very # hard", false), leave_mod_out(mods, "Blue hat", false);
    check(mods.mods_off.empty() && mods_left_out(mods).empty(), "and all in again");
    order_mods(mods, {"Second", "First, # too"});
    check(parse_settings(settings_text(mods), read_back, error) && mods_in_order(read_back) == std::vector<std::string>{"Second", "First, # too"},
          "the mods' order written and read back");

    Settings older;
    std::vector<std::string> errors;
    older = parse_settings_keeping_going("version = 4\n[controls]\nx = pad:Misc\n", errors);
    check(errors.empty() && older.controls[kCtlScreenshot].empty() && older.controls[kCtlX].size() == 1,
          "a file from before the screenshot control keeps the Share button where the player put it");
    check(parse_settings_keeping_going("version = 4\n", errors).controls[kCtlScreenshot].size() == 1, "else it takes pictures");
}

static int key_code(const char* name, void*) {
    static const char* const kKeys[] = {"Space", "W", "Up", "E", "Left Shift", "D"};
    for (int i = 0; i < int(std::size(kKeys)); ++i)
        if (std::strcmp(kKeys[i], name) == 0) return i;
    return -1;
}

static void test_binding_edits() {
    constexpr auto labels = "Camera left (right stick) camera_left Pad LB key:Left Shift";
    check(binding_filter_matches(" CAMERA \tpad LB ", labels), "binding filters find words across names and input labels");
    check(binding_filter_matches("camera_left SHIFT", labels), "binding filters include canonical control and key names");
    check(binding_filter_matches(" \t\n", labels) && !binding_filter_matches("camera rightward", labels),
          "blank binding filters show all rows and unmatched words hide them");
    const Settings defaults = default_settings();
    Settings s = defaults;
    const Binding space{Binding::kKey, 0, "space"};
    const Binding custom{Binding::kKey, 0, "F4"};
    check(assign_control_input(s, kCtlA, space) == kControlCount && s == defaults,
          "binding an input again preserves its spelling and position");
    check(assign_control_input(s, kCtlB, space) == kCtlA &&
              s.controls[kCtlA].size() == 1 && s.controls[kCtlB].size() == 3,
          "moving an input preserves the other bindings in both rows");
    assign_control_input(s, kCtlA, custom);
    check(restore_control_defaults(s, kCtlA) == 1 && s == defaults,
          "resetting one row removes its custom input and reclaims its positional defaults");
    check(restore_control_defaults(s, kCtlA) == 0 && s == defaults, "resetting a default row is a no-op");
}

static void test_remap() {
    Settings s = default_settings();
    Remapper r;
    r.look_up(s.controls, key_code, nullptr);
    bool keys[5] = {};
    host::PadState pad;
    // Nothing held: nothing out.
    host::PadState out = r.apply(pad, keys, 5);
    check(out.buttons == 0 && out.left_x == 0 && out.right_y == 0, "nothing in, nothing out");
    // The pad by position: its B (right) is the Switch's A, which runtime/hid reads (by position) as kPadB.
    pad.buttons = host::kPadB;
    out = r.apply(pad, keys, 5);
    check(out.buttons == hid_bit(kCtlA) && hid_bit(kCtlA) == host::kPadB, "pad B presses A");
    pad.buttons = host::kPadA;
    out = r.apply(pad, keys, 5);
    check(out.buttons == hid_bit(kCtlB), "pad A presses B");
    // Keys: Space is A, W pushes the left stick up all the way, Up the right one.
    pad = {};
    keys[0] = keys[1] = keys[2] = true;
    out = r.apply(pad, keys, 5);
    check((out.buttons & hid_bit(kCtlA)) != 0, "Space presses A");
    check(out.left_y == 1.0f && out.right_y == 1.0f, "W and Up push the sticks all the way");
    check((out.stick_buttons & host::kPadUp) && (out.buttons & host::kPadUp), "the stick past half way counts as the D-pad");
    keys[0] = keys[1] = keys[2] = false;
    // The left stick's own D-pad bits don't press the D-pad's bindings; the stick goes through as it is.
    pad.buttons = host::kPadUp;
    pad.stick_buttons = host::kPadUp;
    pad.left_y = 0.9f;
    out = r.apply(pad, keys, 5);
    check(out.left_y == 0.9f && out.stick_buttons == host::kPadUp, "the stick stays a stick");
    pad.stick_buttons = 0;  // the real D-pad
    out = r.apply(pad, keys, 5);
    check((out.buttons & host::kPadUp) && !(out.stick_buttons & host::kPadUp), "the D-pad presses up");
    // ZR from the trigger: a button, pulled all the way.
    pad = {};
    pad.buttons = host::kPadRT;
    pad.right_trigger = 0.6f;
    out = r.apply(pad, keys, 5);
    check((out.buttons & host::kPadRT) && out.right_trigger == 1.0f, "ZR all the way");
    // The mouse's buttons go on for runtime/hid (it takes them as the touch screen).
    pad = {};
    pad.buttons = host::kPadClick;
    out = r.apply(pad, keys, 5);
    check(out.buttons == host::kPadClick, "the mouse passes through");
    // Remapped: A on pad X and key E; pad B now presses nothing.
    s.controls[kCtlA] = {{Binding::kPad, host::kPadX, {}}, {Binding::kKey, 0, "E"}};
    s.controls[kCtlY].clear();
    s.controls[kCtlX].clear();
    r.look_up(s.controls, key_code, nullptr);
    pad = {};
    pad.buttons = host::kPadX;
    check(r.apply(pad, keys, 5).buttons == hid_bit(kCtlA), "pad X presses A after a remap");
    pad.buttons = host::kPadB;
    check(r.apply(pad, keys, 5).buttons == 0, "pad B presses nothing after a remap");
    pad = {};
    keys[3] = true;
    check(r.held(kCtlA, pad, keys, 5), "key E holds A");
    check(!r.held(kCtlA, pad, nullptr, 0), "no keyboard: not held");
    // Opposite keys cancel.
    s.controls[kCtlMoveUp] = {{Binding::kKey, 0, "W"}};
    s.controls[kCtlMoveDown] = {{Binding::kKey, 0, "Up"}};
    r.look_up(s.controls, key_code, nullptr);
    bool both[5] = {false, true, true, false, false};
    pad = {};
    pad.left_y = -0.3f;
    check(r.apply(pad, both, 5).left_y == -0.3f, "opposite keys leave the stick as it is");
    const bool diagonal[] = {false, true, false, false, false, true};
    const auto square = r.apply({}, diagonal, int(std::size(diagonal)));
    const auto circular = r.apply({}, diagonal, int(std::size(diagonal)), true);
    check(square.left_x == 1 && square.left_y == 1 && circular.left_x == circular.left_y &&
              near(std::hypot(circular.left_x, circular.left_y), 1),
          "circular response limits keyboard diagonals to one stick radius");
    // The program's own controls: seen, and nothing of them in the game's pad.
    s.controls[kCtlFastForward] = {{Binding::kPad, host::kPadP1, {}}};
    s.controls[kCtlSettings] = {{Binding::kKey, 0, "Up"}};
    s.controls[kCtlCameraUp] = s.controls[kCtlMoveDown] = {};
    r.look_up(s.controls, key_code, nullptr);
    host::PadState held;
    held.buttons = host::kPadP1 | host::kPadMisc;
    const bool up[] = {false, false, true};
    check(r.active_controls(held, up, 3) == ((1u << kCtlFastForward) | (1u << kCtlSettings) | (1u << kCtlScreenshot)) &&
              r.apply(held, up, 3).buttons == 0, "the program's controls are held and don't reach the game");
    s.controls[kCtlMute] = {{Binding::kPad, host::kPadP2, {}}};
    r.look_up(s.controls, key_code, nullptr);
    held.buttons = host::kPadP2;
    check(r.active_controls(held, up, 0) == 1u << kCtlMute && r.apply(held, up, 0).buttons == 0, "the last control too");
    // Several actions may have the same physical binding in a hand-edited settings file.
    s.controls[kCtlA] = {{Binding::kPad, host::kPadX, {}}, {Binding::kKey, 0, "E"}};
    s.controls[kCtlX] = s.controls[kCtlA];
    s.controls[kCtlRecentre] = {{Binding::kKey, 0, "missing-key"}};
    r.look_up(s.controls, key_code, nullptr);
    pad = {};
    pad.buttons = host::kPadX;
    const uint32_t shared = hid_bit(kCtlA) | hid_bit(kCtlX);
    check(r.apply(pad, nullptr, 0).buttons == shared, "one gamepad button may activate two mapped actions");
    pad.buttons = 0;
    check(r.apply(pad, keys, 5).buttons == shared && r.apply(pad, keys, 3).buttons == 0,
          "one resolved key activates both actions while a short keyboard state is safe");
    // Names.
    check(control_by_name("ZL") == kCtlZL && control_by_name("nope") == kControlCount, "control names");
    Binding b;
    std::string why;
    check(parse_binding(" Pad:rb ", b, why) && b.pad == host::kPadRB, "pad names are case-blind");
    check(!parse_binding("key:F9", b, why) && why.find("reserved keys: Escape, F1, F3, F9 and F11") != std::string::npos,
          "the error lists every reserved key");
    check(!parse_binding(std::string("key:E\0x", 7), b, why) && b.pad == host::kPadRB,
          "a keyboard name containing a control character cannot replace a binding");
    check(parse_binding("key:e", b, why) && why.empty() && same_input(b, {Binding::kKey, 0, "E"}),
          "a valid binding clears the last parse error and compares key names case-insensitively");
    check(parse_binding("mouse:wheelup", b, why) && b.kind == Binding::kKey && b.key == "Mouse WheelUp" &&
              binding_text(b) == "mouse:WheelUp" && binding_label(b) == "Mouse wheel up", "a step of the mouse's wheel can be bound");
    check(!parse_binding("mouse:left", b, why) && why.find("touch screen") != std::string::npos, "the mouse's two playing buttons can't");
    check(parse_binding("pad:rb", b, why), "restore a pad binding for its label check");
    check(binding_text(b) == "pad:RB" && binding_label(b) == "Pad RB", "binding text and label");
    const std::vector<std::string> items = input_items("key:,, pad:A");
    check(items.size() == 2 && items[0] == "key:,", "the comma key splits right");
    std::vector<std::string> warnings;
    const auto unique = parse_settings_keeping_going("[controls]\na = key:e, key:E, pad:A, pad:a\n", warnings);
    check(warnings.empty() && unique.controls[kCtlA].size() == 2 && unique.controls[kCtlA][0].key == "e",
          "repeated input names keep only the first spelling of each binding");
}

// SettingsWriter: the menu's writes leave its thread at once; one at a time; only the newest asked meanwhile.
static void test_writer() {
    std::mutex lock;
    std::vector<unsigned> written;  // rumble_strength of each write made
    std::promise<void> release;
    const std::shared_future<void> gate = release.get_future().share();
    bool fail = false;
    {
        SettingsWriter writer("unused", [&](const std::filesystem::path& folder, const Settings& s) {
            gate.wait();
            std::lock_guard lk(lock);
            written.push_back(s.rumble_strength);
            return folder == "unused" && !fail;
        });
        check(!writer.busy() && !writer.poll(), "writer: nothing written at first");
        Settings s;
        s.rumble_strength = 10;
        writer.write(s);  // (the write waits for the gate: returning here at all is the point)
        check(writer.busy() && !writer.poll(), "writer: a write that hasn't ended isn't reported");
        s.rumble_strength = 20;
        writer.write(s);
        s.rumble_strength = 30;
        writer.write(s);
        release.set_value();
        const auto first = writer.poll(true);
        check(first && first->ok && first->settings.rumble_strength == 10, "writer: the first write's outcome");
        const auto second = writer.poll(true);
        check(second && second->ok && second->settings.rumble_strength == 30,
              "writer: of those asked meanwhile, only the newest is written");
        check(!writer.busy() && !writer.poll(true), "writer: idle after them");
        fail = true;
        s.rumble_strength = 40;
        writer.write(s);
        const auto failed = writer.poll(true);
        check(failed && !failed->ok && failed->settings.rumble_strength == 40, "writer: a failed write is reported");
        s.rumble_strength = 50;
        writer.write(s);  // left to the destructor
    }
    std::lock_guard lk(lock);
    check(written == std::vector<unsigned>{10, 30, 40, 50}, "writer: the destructor waits for the write going on");
}

void test_menu_texts() {
    using std::string;
    check(speak("en-US") == "en" && string(tr("Sound")) == "Sound" && string(L("Sound")) == "Sound", "English is itself");
    check(speak("de") == "de" && string(tr("Sound")) == "Ton" && string(L("Sound")) == "Ton###Sound", "a text and its label in German");
    check(string(tr("no such text")) == "no such text" && string(L("no such text")) == "no such text", "an unknown text stays");
    check(filled("{0} moved here from {1}.", "Q", "ZL") == "Q kam von ZL hierher.", "the places are filled in");
    const char* const kept = L("Sound");
    check(speak("fr_CA.UTF-8") == "fr" && speak("es-419") == "es" && speak("IT-it") == "it" &&
              speak("nl_BE") == "nl" && string(tr("Sound")) == "Geluid" && speak("pt-BR") == "pt" && string(tr("Sound")) == "Som",
          "locales and regions");
    check(string(kept) == "Ton###Sound", "a text outlives the change to another language");
    check(speak("ru_RU") == "ru" && speak("ja") == "ja" && string(L("Sound")).ends_with("###Sound") && speak("ko-KR") == "ko" &&
              speak("zh") == "zh-Hans" && speak("zh-CN") == "zh-Hans" && speak("zh_TW.UTF-8") == "zh-Hant" && speak("zh-Hant") == "zh-Hant",
          "Russian, Japanese, Korean and both ways of writing Chinese");
    check(needs_other_letters("ja") && needs_other_letters("zh-Hant") && !needs_other_letters("pt-BR") && !needs_other_letters("en"),
          "which need a font of the computer's");
    check(speak("fil") == "en" && speak("") == "en" && speak("C") == "en", "the others are English");
}

// Each low battery named once, one message at a time.
void test_batteries() {
    struct Pad { uint32_t id; int battery; bool charging; };
    std::vector<Pad> pads{{1, 80, false}, {2, 12, false}, {3, 5, false}, {4, 5, true}, {5, -1, false}};
    BatteryWatch watch;
    std::string said;  // "<second>:<id> "
    const auto play = [&](uint64_t from, uint64_t to) {
        said.clear();
        for (uint64_t now = from * 1000; now < to * 1000; now += 16)
            if (const Pad* const low = watch.look(now, pads)) said += std::to_string(now / 1000) + ":" + std::to_string(low->id) + " ";
        return said;
    };
    check(play(1, 200) == "1:2 9:3 ", "two low batteries: the second is named when the first's message has gone, and neither again");
    pads[1].battery = 18;
    check(play(200, 300).empty(), "a little more isn't charged");
    pads[1].battery = 12, pads[2].charging = true;
    check(play(300, 400).empty(), "on its cable");
    pads[2].charging = false;
    check(play(400, 500).ends_with(":3 "), "taken off it, still empty: named again");
    pads.erase(pads.begin(), pads.end());
    check(play(500, 600).empty(), "none connected");
}

int main() {
    test_batteries();
    {
        Settings display;
        display.scaling = host::Scaling::stretch;
        display.menu_scale = 125;
        display.draw_distance = 8, display.saturation = 40, display.colour_aid = host::ColourAid::green;
        const auto saved = settings_text(display);
        set_original_display(display, true);
        check(display.scaling == host::Scaling::fit && settings_text(display) == saved,
              "Original keeps the console picture's shape without changing saved display settings");
        check(display.draw_distance == 1 && display.saturation == 100 && display.colour_aid == host::ColourAid::green,
              "Original has the game's own draw distance and colours, and keeps the aid for the player's eyes");
        set_original_display(display, false);
        check(display.draw_distance == 8 && display.saturation == 40, "leaving Original brings the distance and colours back");
        check(display.scaling == host::Scaling::stretch, "leaving Original restores stretch scaling");
        check(display.menu_scale == 125, "Original preserves the settings menu's size");

        Settings menu;
        std::string menu_error;
        check(parse_settings("[display]\nmenu_scale = 200%\n", menu, menu_error) && menu.menu_scale == 200,
              "the file accepts the largest menu size with a percent sign");
        check(!parse_settings("[display]\nmenu_scale = 74\n", menu, menu_error) &&
                  !parse_settings("[display]\nmenu_scale = 201\n", menu, menu_error),
              "the file rejects menu scales outside the usable range");

        std::vector<std::string> errors;
        int version = 0;
        const auto recovered = parse_settings_keeping_going(
            "version = 999999999999999999999999999999\nversion = 2\n[unknown]\nextra = \"unterminated\n"
            "  [display]\nvsync = invalid\nvsync = false\nvsync = true\n", errors, nullptr, &version);
        check(version == 2 && !recovered.vsync && errors.size() == 4 &&
                  errors.back().find("set twice") != std::string::npos,
              "recovery skips unknown section contents and keeps the first valid declarations");
    }
    test_menu_texts();
    test_defaults();
    test_needs();
    test_round_trip();
    test_one_hand();
    test_mistakes();
    test_versions();
    test_files();
    test_overrides();
    test_every_setting();
    test_conversions();
    test_binding_edits();
    test_remap();
    test_writer();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_settings_test: all passed\n");
    return 0;
}
