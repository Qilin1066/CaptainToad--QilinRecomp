// The replay library without the game: scripts (and the corpus replay_check.py checks too), the controllers a
// script makes as nn::hid maps them, the clocks, the picture hash and files, and the program's side (lockstep,
// hash conditions, the end) with a guest thread presenting synthetic pictures.
#include <array>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "nx/hid/hid.hpp"
#include "nx/replay/capture.hpp"
#include "nx/replay/clock.hpp"
#include "nx/replay/player.hpp"
#include "nx/replay/replay.hpp"
#include "nx/replay/script.hpp"
#include "qilin/rt/file.hpp"

namespace hid = nx::hid;
namespace rp = nx::replay;
using qilin::host::PadState;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++failures;
}
bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

rp::Script parse(const char* text) {
    rp::Script s;
    std::string error;
    if (!rp::parse_script(text, s, error)) std::printf("  (%s)\n", error.c_str());
    return s;
}

std::filesystem::path scratch() {
    const auto dir = std::filesystem::temp_directory_path() / ("toad_replay_test-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    return dir;
}

std::vector<std::string> read_lines(const std::filesystem::path& file) {
    std::ifstream f(file);
    std::vector<std::string> out;
    for (std::string line; std::getline(f, line);)
        if (!line.empty()) out.push_back(line);
    return out;
}

// ---- scripts --------------------------------------------------------------------------------------------------

void corpus_tests() {
    std::ifstream f(TOAD_REPLAY_CORPUS);
    check(bool(f), "the corpus is there");
    int cases = 0;
    for (std::string line; std::getline(f, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const bool want = line.starts_with("ok ");
        const std::string text = line.substr(want ? 3 : 4);
        rp::Script s;
        std::string error;
        const bool got = rp::parse_script(text, s, error) && s.lines.size() == 1;
        check(got == want, std::string(want ? "parses: " : "refused: ") + text + (got || !want ? "" : " (" + error + ")"));
        ++cases;
    }
    check(cases > 30, "the corpus has its cases");
}

void script_tests() {
    rp::Script s = parse(
        "# a comment\n"
        "\n"
        "120 A\r\n"
        "+30 A B for 20\n"
        "5s lstick 0,1 for 1s\n"
        "mark:level_start+10 p2 touch 640,360 for 4\n"
        "hash:00000000000000FF+2 ZR\n"
        "+0 p3 connect\n"
        "60 gyro 0,0.25,-1\n"
        "2000 shot title\n"
        "3600 end");
    check(s.lines.size() == 9, "nine lines");
    if (s.lines.size() != 9) return;
    const auto& l = s.lines;
    check(l[0].number == 3 && l[0].when.kind == rp::When::Kind::kFrame && l[0].when.frames == 120, "a frame");
    check(l[0].buttons == rp::kSwA && l[0].hold == rp::kDefaultHold, "A, held the default fifth of a second");
    check(l[1].when.kind == rp::When::Kind::kAfter && l[1].when.frames == 30, "+30");
    check(l[1].buttons == (rp::kSwA | rp::kSwB) && l[1].hold == 20, "two buttons for 20");
    check(l[2].when.frames == 300 && l[2].hold == 60 && l[2].action == rp::Action::kLeftStick, "seconds");
    check(near(l[2].value[0], 0) && near(l[2].value[1], 1), "the stick's x and y");
    check(l[3].when.kind == rp::When::Kind::kMark && l[3].when.mark == "level_start" && l[3].when.frames == 10, "a mark and its offset");
    check(l[3].player == 1 && l[3].touch_x == 640 && l[3].touch_y == 360 && l[3].hold == 4, "p2's touch");
    check(l[4].when.kind == rp::When::Kind::kHash && l[4].when.hash == 0xFF && l[4].when.frames == 2, "a hash");
    check(l[5].action == rp::Action::kConnect && l[5].player == 2, "a connection");
    check(l[6].action == rp::Action::kGyro && near(l[6].value[1], 0.25f) && near(l[6].value[2], -1), "gyro");
    check(l[7].action == rp::Action::kShot && l[7].name == "title", "a shot");
    check(l[8].action == rp::Action::kEnd && l[8].when.frames == 3600, "the end");

    std::string error;
    check(!rp::parse_script("1 A\n2 B\n3 nothing\n", s, error) && error.starts_with("line 3:"), "errors name the line");
    check(s.lines.size() == 9, "a failed parse preserves the previous complete script");
    check(rp::parse_script("\xEF\xBB\xBF" "1 LStick RStick\n2 rstick 0.5,0", s, error) && error.empty() &&
              s.lines.size() == 2 && s.lines[0].buttons == (rp::kSwLStick | rp::kSwRStick) &&
              s.lines[1].action == rp::Action::kRightStick,
          "a BOM is accepted and stick clicks can be distinguished from axis changes");
    check(rp::parse_script("1 A\r2 B\r\n3 Y\n", s, error) && s.lines.size() == 3 && s.lines[2].number == 3,
          "mixed line endings keep the original input line numbers");
    check(!rp::load_script(std::filesystem::temp_directory_path(), s, error) && s.lines.size() == 3,
          "a directory cannot be loaded as a replay script");
    {
        const auto file = std::filesystem::temp_directory_path() / ("qilin-replay-utf16-" + std::to_string(std::random_device{}()) + ".txt");  // (PowerShell's > writes so)
        std::ofstream(file, std::ios::binary).write("\xFF\xFE" "1\0 \0A\0\n\0", 10);
        check(rp::load_script(file, s, error) && s.lines.size() == 1 && s.lines[0].buttons == rp::kSwA, "a script in UTF-16");
        std::filesystem::remove(file);
    }

    uint64_t f = 0;
    check(rp::parse_time("2.5s", f) && f == 150, "2.5 s is 150 frames");
    check(rp::parse_time("0.01s", f) && f == 1, "seconds round to the nearest frame");
    check(rp::parse_time("9999999.5s", f) && f == 599999970, "time conversion retains fractional seconds near the maximum");
    const std::string original_locale = std::setlocale(LC_NUMERIC, nullptr);
    for (const char* locale : {"de-DE", "German_Germany.1252", "de_DE.UTF-8", "fr_FR.UTF-8"}) {
        if (!std::setlocale(LC_NUMERIC, locale) || std::string_view(std::localeconv()->decimal_point) != ",") continue;
        check(rp::parse_time("2.5s", f) && f == 150 && !rp::parse_time("2,5s", f),
              "time syntax is independent of a comma-decimal locale");
        break;
    }
    std::setlocale(LC_NUMERIC, original_locale.c_str());

    rp::FrameSet set;
    check(rp::parse_frames("1,60,100-200,every:7", set, error), "a frame set");
    check(set.contains(1) && set.contains(60) && set.contains(150) && set.contains(14) && !set.contains(2) &&
              !set.contains(201) && !set.contains(0),
          "its frames");
    check(rp::parse_frames("all", set, error) && set.contains(12345), "all");
    check(rp::parse_frames("", set, error) && set.empty(), "none");
    check(!rp::parse_frames("5-2", set, error) && !rp::parse_frames("every:0", set, error) && !rp::parse_frames("x", set, error),
          "bad frame sets");
    check(rp::parse_frames("7", set, error) && !rp::parse_frames("1-3,x", set, error) && set.contains(7) && !set.contains(1),
          "a failed selector parse leaves the whole previous selector in place");
    set.every = {0};
    check(!set.contains(1), "a direct frame set with a zero interval does not match");
    check(rp::parse_frames("18446744073709551615,9-11,1-8,5,18446744073709551614,every:17,every:17", set, error) &&
              set.ranges.size() == 2 && set.every.size() == 1 && set.contains(UINT64_MAX) &&
              set.contains(11) && !set.contains(12) && set.contains(17),
          "frame selectors merge adjacent and overlapping ranges, including at the largest frame");
    check(rp::parse_frames("every:2,every:1,every:3", set, error) && set.every.size() == 1 &&
              !set.contains(0) && set.contains(1), "every:1 covers other intervals without including frame zero");
    rp::FrameSet direct{.ranges = {{100, 120}, {25, 75}, {30, 80}}, .every = {21, 0, 7}};
    const rp::FrameSet original = direct;
    direct.normalize();
    bool same_frames = true;
    for (uint64_t frame = 0; frame < 150; ++frame)
        same_frames &= direct.contains_normalized(frame) == original.contains(frame);
    check(same_frames && !direct.contains_normalized(UINT64_MAX),
          "sorted capture selection preserves all manually configured ranges and intervals");
}

// ---- the controllers, through nn::hid's own mapping -----------------------------------------------------------

void mapping_tests() {
    for (bool by_position : {true, false}) {
        const char* how = by_position ? " (by position)" : " (by label)";
        struct Case {
            uint32_t sw;
            uint64_t npad;
        };
        const Case cases[] = {
            {rp::kSwA, hid::kNpadA},         {rp::kSwB, hid::kNpadB},         {rp::kSwX, hid::kNpadX},
            {rp::kSwY, hid::kNpadY},         {rp::kSwL, hid::kNpadL},         {rp::kSwR, hid::kNpadR},
            {rp::kSwZL, hid::kNpadZL},       {rp::kSwZR, hid::kNpadZR},       {rp::kSwPlus, hid::kNpadPlus},
            {rp::kSwMinus, hid::kNpadMinus}, {rp::kSwUp, hid::kNpadUp},       {rp::kSwDown, hid::kNpadDown},
            {rp::kSwLeft, hid::kNpadLeft},   {rp::kSwRight, hid::kNpadRight}, {rp::kSwLStick, hid::kNpadStickL},
            {rp::kSwRStick, hid::kNpadStickR},
        };
        bool all = true;
        for (const Case& c : cases) {
            PadState pad;
            pad.buttons = rp::host_buttons(c.sw, by_position);
            const auto in = hid::map_pad(pad, hid::kStyleFullKey, hid::NpadJoyHoldType::Horizontal, by_position);
            if (in.buttons != c.npad) {
                std::printf("  switch button %#x gave npad %#llx\n", c.sw, static_cast<unsigned long long>(in.buttons));
                all = false;
            }
        }
        check(all, std::string("each Switch button is itself to the game") + how);
    }

    bool touch_ok = true;
    for (int32_t px : {0, 1, 639, 640, 1278, 1279})
        for (int32_t py : {0, 1, 359, 360, 718, 719}) {
            float x, y;
            int32_t gx = -1, gy = -1;
            rp::touch_to_screen(px, py, x, y);
            touch_ok &= hid::touch_point(x, y, gx, gy) && gx == px && gy == py;
        }
    check(touch_ok, "touch pixels come back as themselves through hid");

    const float accel[3] = {0.25f, -0.5f, -1}, gyro[3] = {0.5f, -0.125f, 2};
    const hid::MotionSample m = hid::from_host(rp::to_host(accel, gyro, 7));
    check(near(m.acceleration.x, 0.25f) && near(m.acceleration.y, -0.5f) && near(m.acceleration.z, -1), "acceleration through hid");
    check(near(m.angular_velocity.x, 0.5f) && near(m.angular_velocity.y, -0.125f) && near(m.angular_velocity.z, 2),
          "turning through hid");
}

// ---- playing a script --------------------------------------------------------------------------------------------

void player_tests() {
    rp::Player p(parse(
        "10 A for 5\n"
        "+2 lstick -1,0 for 3\n"      // 12..14
        "13 rstick 0.5,0.5 for 1\n"   // 13
        "13 rstick 0,-1 for 1\n"      // 13: the later line wins
        "mark:boss Y for 1\n"         // at the mark
        "+0 shot after_boss\n"
        "hash:00000000000000AB+1 B for 1\n"  // the frame after that picture
        "+0 shot\n"
        "+5 p2 connect\n"
        "+0 p1 disconnect\n"
        "+1 end\n"));
    auto at = [&](uint64_t frame) {
        while (p.frame() < frame) p.on_present();
    };
    const uint32_t A = qilin::host::kPadB, B = qilin::host::kPadA, Y = qilin::host::kPadX;  // (by position)
    at(9);
    check(p.pad(0).buttons == 0, "nothing before frame 10");
    at(10);
    check(p.pad(0).buttons == A, "A at frame 10");
    at(14);
    check((p.pad(0).buttons & A) != 0, "A held to frame 14");
    check(near(p.pad(0).left_x, -1) && (p.pad(0).stick_buttons & qilin::host::kPadLeft) &&
              (p.pad(0).buttons & qilin::host::kPadLeft),
          "the left stick left presses the D-pad's left, as the host's pad does");
    at(13 + 2);
    check(p.pad(0).buttons == 0 && near(p.pad(0).left_x, 0), "let go at frame 15");
    check(p.pad(1).buttons == 0 && !p.connected(1) && p.connected(0), "the second player isn't there");
    check(p.waiting() == 7, "seven lines wait for the mark");
    at(20);
    p.mark("other");
    p.mark("boss");
    check(p.pad(0).buttons == Y, "Y at the mark");
    check(p.shots(21) == std::vector<std::string>{"after_boss"}, "a shot at the mark is the next frame's (this one's is taken)");
    check(p.wants_hashes(), "a script waiting for a hash wants them");
    at(24);
    p.picture_hash(23, 0x12);
    p.picture_hash(24, 0xAB);
    check(p.pad(0).buttons == 0, "B waits for the frame after the picture");
    at(25);
    check(p.pad(0).buttons == B, "B the frame after the picture");
    check(p.shots(25) == std::vector<std::string>{""}, "a shot by frame");
    check(p.end_frame() == 31 && p.waiting() == 0, "the rest timed from there: the end at 31");
    check(!p.wants_hashes(), "resolved hashes no longer request frame readback");
    rp::Player matches(parse(
        "mark:ready Y for 1\n"
        "hash:00000000000000AB A for 1\n"
        "hash:00000000000000AB B for 1\n"
        "+0 end\n"));
    matches.picture_hash(3, 0xAB);
    matches.picture_hash(3, 0xDC);
    matches.picture_hash(5, 0xAB);
    matches.picture_hash(4, 0xAB);
    matches.picture_hash(0, 0xAB);
    for (uint64_t f = 1; f <= 6; ++f) {
        matches.on_present();
        if (f == 1) matches.mark("ready");
        if (f == 3) check(matches.pad(0).buttons == 0, "a replacement picture cancels the former hash at that frame");
        if (f == 4) check(matches.pad(0).buttons == A, "use the first matching frame after the mark");
        if (f == 5) check(matches.pad(0).buttons == B, "the next wait uses a separate matching frame");
    }
    check(matches.end_frame() == 5 && !matches.wants_hashes(), "only remaining hash waits require frame readback");
    rp::Player marks(parse("0 A for 1\nmark:gate B for 1\nmark:next Y for 1\nmark:next A for 1\n"));
    marks.mark("next");
    marks.on_present();
    marks.mark("next");
    marks.mark("next");
    marks.mark("gate");
    check(marks.waiting() == 0 && marks.pad(0).buttons == (A | B | Y),
          "an old mark is discarded and two occurrences at the same frame both count");
    rp::Player scheduled(parse("0 A for 2\n2 B for 2\n2 rstick 0,-1 for 1\n4 Y for 1\n"));
    check(scheduled.waiting() == 0 && scheduled.pad(0).buttons == A, "known future inputs stay inactive");
    scheduled.on_present();
    scheduled.on_present();
    check((scheduled.pad(0).buttons & B) != 0 && scheduled.pad(0).right_y == -1.0f &&
              (scheduled.pad(0).buttons & A) == 0, "all inputs scheduled for a frame activate together");
    scheduled.on_present();
    check(scheduled.pad(0).buttons == B && scheduled.pad(0).right_y == 0.0f, "independent input holds expire on time");
    rp::Player cached(parse("0 A for 4\n0 p2 B for 4\n0 touch 100,100 for 4\nmark:here Y for 1\n+0 touch 200,200 for 1\n"));
    check(cached.pad(0).buttons == A && cached.pad(1).buttons == B, "each player's cached pad state is independent");
    cached.mark("here");
    float x = 0, y = 0;
    int32_t px = 0, py = 0;
    check(cached.pad(0).buttons == (A | Y) && cached.pad(1).buttons == B,
          "an input resolved in the current frame updates a cached pad state");
    check(cached.touch(x, y) && hid::touch_point(x, y, px, py) && px == 200, "the later touch takes precedence");
    cached.on_present();
    check(cached.pad(0).buttons == A && cached.touch(x, y) && hid::touch_point(x, y, px, py) && px == 100,
          "the previous touch and pad input remain once a newer one expires");
    rp::Player late(parse("4294967296 A\n+18446744073709551615 shot boundary"));
    check(late.shots(4294967296ull).empty() && late.shots(UINT64_MAX) == std::vector<std::string>{"boundary"},
          "an overflowing relative offset does not bring a shot forward");
    rp::Player hash_boundary(parse("hash:00000000000000AB shot last"));
    hash_boundary.picture_hash(UINT64_MAX, 0xAB);
    check(hash_boundary.shots(UINT64_MAX) == std::vector<std::string>{"last"},
          "the frame after the largest capture index saturates");
    at(29);
    check(!p.connected(1) && p.connected(0), "players as they were at 29");
    at(30);
    check(p.connected(1) && !p.connected(0), "players connect and go at 30");

    rp::Player controls(parse("2 control Hide_HUD for 2\n"));
    bool held[6]{};
    for (bool& h : held) {
        h = controls.control_held("hide_hud");
        check(!controls.control_held("fast_forward"), "a control the script doesn't name stays up");
        controls.on_present();
    }
    check(!held[1] && held[2] && held[3] && !held[4], "a program's control is held for its frames");
    check(controls.pad(0).buttons == 0, "and is none of the pad's buttons");
    rp::Player mouse(parse("1 mouse 3,-2 for 2\n+1 mouse 1,0 for 1\n"));
    float moved[4][2];
    for (auto& m : moved) (void)mouse.mouse_motion(m[0], m[1]), mouse.on_present();
    check(moved[0][0] == 0 && moved[1][0] == 3 && moved[1][1] == -2 && moved[2][0] == 4 && moved[3][0] == 0, "the mouse moves in its frames");
    rp::Player connections(parse("0 p2 connect\n1 p2 disconnect\n+0 p2 connect\n+0 p8 connect\n2 p2 disconnect\n"));
    check(connections.connected(1) && !connections.connected(7), "only frame-zero connections apply at startup");
    connections.on_present();
    check(connections.connected(1) && connections.connected(7), "connection changes at the same frame apply in order");
    connections.on_present();
    check(!connections.connected(1) && connections.connected(7) && !connections.connected(8),
          "each player keeps its own connection timeline");

    rp::Player m(parse("5 gyro 0,0,1 for 2\n"));
    check(m.take_motion(1).empty() && !m.pad(1).motion, "no motion for a player whose script has none");
    check(m.pad(0).motion, "the sensors are on for one with gyro lines");
    auto first = m.take_motion(0);
    check(first.size() == 1 && first[0].ns == 0 && near(first[0].accel[1], 9.80665f), "the first reading: still, face up");
    while (m.frame() < 6) m.on_present();
    auto readings = m.take_motion(0);
    check(readings.size() == 6, "a reading a frame since the last");
    check(readings.size() == 6 && readings[4].ns == 5 * 1'000'000'000ull / 60 &&
              near(hid::from_host(readings[4]).angular_velocity.z, 1) && near(hid::from_host(readings[3]).angular_velocity.z, 0),
          "turning at frames 5 and 6");
    check(m.take_motion(0).empty(), "none twice for a frame");
    while (m.frame() < 106) m.on_present();
    readings.reserve(60);
    const auto capacity = readings.capacity();
    m.drain_motion(0, readings);
    check(readings.size() == 60 && readings.front().ns == 47 * 1'000'000'000ull / 60 &&
              readings.back().ns == 106 * 1'000'000'000ull / 60 && m.take_motion(0).empty(),
          "a long polling gap returns only the most recent second of readings once");
    m.drain_motion(0, readings);
    check(readings.empty() && readings.capacity() == capacity, "draining an empty frame retains storage");

    rp::Player overlays(parse("0 gyro 0,0,1 for 7\n2 accel 1,0,0 for 1\n2 gyro 0,0,2 for 1\n"));
    overlays.drain_motion(0, readings);
    for (unsigned i = 0; i < 4; ++i) overlays.on_present();
    overlays.drain_motion(0, readings);
    check(readings.size() == 4 && near(hid::from_host(readings[1]).angular_velocity.z, 2.0f) &&
              near(hid::from_host(readings[1]).acceleration.x, 1.0f) &&
              near(hid::from_host(readings[2]).angular_velocity.z, 1.0f),
          "catch-up keeps recent expired motion and selects the latest line for each sensor");
}

// ---- clocks ------------------------------------------------------------------------------------------------------

void clock_tests() {
    rp::Clock c;
    const uint64_t a = c.tick(), b = c.tick();
    check(a == rp::Clock::kReadTicks && b == 2 * rp::Clock::kReadTicks, "each reading moves the tick on");
    c.next_frame();
    check(c.tick() == rp::Clock::kTicksPerFrame + rp::Clock::kReadTicks, "a present moves it to the frame's time");
    for (int i = 0; i < 40000; ++i) c.tick();  // a loop timing itself past a frame
    const uint64_t before = c.peek();
    c.next_frame();
    check(c.peek() == before, "never backwards");
    c.advance_to(UINT64_MAX - 3);
    check(c.tick() == UINT64_MAX && c.tick() == UINT64_MAX, "reading the saturated clock never wraps");
    c.next_frame();
    check(c.peek() == UINT64_MAX, "a present cannot move a saturated clock backwards");
    using namespace std::chrono;
    const auto epoch = sys_days(year(2026) / January / 1).time_since_epoch();
    check(rp::Clock::kEpoch == duration_cast<seconds>(epoch).count(), "the epoch is 1 January 2026");
    rp::Clock d;
    for (int i = 0; i < 60; ++i) d.next_frame();
    check(d.posix_seconds() == rp::Clock::kEpoch + 1, "60 frames are a second of wall clock");
}

// ---- pictures ----------------------------------------------------------------------------------------------------

std::vector<uint8_t> picture(uint32_t w, uint32_t h, uint8_t shade) {
    std::vector<uint8_t> p(size_t(w) * h * 4, 255);
    for (size_t i = 0; i < p.size(); i += 4) p[i] = shade, p[i + 1] = uint8_t(i / 4 % 3);
    return p;
}

void capture_tests() {
    // FNV-1a over little-endian words, worked by hand.
    const uint64_t basis = 0xCBF29CE484222325ull, prime = 0x100000001B3ull;
    check(rp::picture_hash({}) == basis, "nothing hashes to the basis");
    const uint8_t nine[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const uint64_t word = 0x0807060504030201ull;
    check(rp::picture_hash(nine) == ((((basis ^ word) * prime) ^ 9) * prime), "a word, then a byte");
    const auto pic = picture(4, 2, 10);
    check(rp::count_colors(pic) == 3, "three colours");
    check(rp::count_colors(pic, 0) == 0, "a zero colour cap counts no colours");
    check(rp::count_colors(pic, 1) == 1 && rp::count_colors(pic, UINT32_MAX) == 3,
          "both very small and very large colour caps respect the available pixels");
    std::vector<uint8_t> flat(4096, 0);
    flat[flat.size() - 5] = 1;
    check(rp::count_colors(flat) == 2, "a long run of one colour still detects a later colour");
    std::vector<uint8_t> many(4 * 1000);
    for (size_t i = 0; i < 1000; ++i) many[i * 4] = uint8_t(i), many[i * 4 + 1] = uint8_t(i >> 8);
    check(rp::count_colors(many) == 256, "colours counted up to 256");
    std::vector<uint8_t> colliding;
    for (uint32_t i = 0; i < 96; ++i) {
        // The inverse of the lookup multiplier places these colours in the last bucket.
        const uint32_t color = ((511u << 23) + i % 48) * 0x144CBC89u;
        for (unsigned shift = 0; shift < 32; shift += 8) colliding.push_back(uint8_t(color >> shift));
    }
    check(rp::count_colors(colliding) == 48 && rp::count_colors(colliding, 17) == 17,
          "repeated colours sharing a bucket count once when probing wraps around");
    std::vector<uint8_t> wide_colors;
    for (uint32_t i = 0; i < 16000; ++i) {
        const uint32_t color = (i % 8000) * 2654435761u;
        for (unsigned shift = 0; shift < 32; shift += 8) wide_colors.push_back(uint8_t(color >> shift));
    }
    check(rp::count_colors(wide_colors, 257) == 257 && rp::count_colors(wide_colors, 10000) == 8000,
          "larger color limits count unique values and stop at the requested threshold");
    check(rp::hash_line(7, 0xAB, 1280, 720, 3) == "00000007 picture 00000000000000AB 1280x720 colors 3", "a hash line");

    const auto dir = scratch();
    rp::Capture::Options o;
    o.hashes = (dir / "hashes.txt").string();
    std::string error;
    rp::parse_frames("2-3", o.hash_frames, error);
    o.shot_dir = dir / "shots";
    o.shot_index = true;
    rp::parse_frames("3", o.shot_frames, error);
    {
        rp::Capture cap(o, nullptr);
        check(cap.ok(), "a capture");
        check(!cap.wants(1, false) && cap.wants(1, true) && cap.wants(2, false) && cap.wants(3, false), "the frames wanted");
        for (uint64_t f = 1; f <= 3; ++f) {
            const auto p = picture(4, 2, uint8_t(f));
            std::vector<std::string> named;
            if (f == 1) named.emplace_back("first");
            if (f == 3) named.emplace_back("third");
            cap.picture(f, 4, 2, p, named);
        }
    }
    const auto lines = read_lines(dir / "hashes.txt");
    check(lines.size() == 2 && lines[0] == rp::hash_line(2, rp::picture_hash(picture(4, 2, 2)), 4, 2, 3), "frames 2 and 3 hashed");
    std::ifstream png(dir / "shots" / "frame_00000003.png", std::ios::binary);
    char sig[8]{};
    png.read(sig, 8);
    check(std::memcmp(sig, "\x89PNG\r\n\x1a\n", 8) == 0, "frame 3 as a PNG");
    png.close();
    check(std::filesystem::exists(dir / "shots" / "first.png"), "the script's named shot");
    check(std::filesystem::exists(dir / "shots" / "third.png"),
          "a named screenshot is written alongside a frame-selected screenshot");
    const auto index = read_lines(o.shot_dir / "shots.csv");
    const auto indexed_hash = lines.back().substr(17, 16);
    const auto encoded_size = std::to_string(std::filesystem::file_size(o.shot_dir / "third.png"));
    check(index.size() == 4 && index[0] == "frame,file,width,height,hash,kind,bytes,crc32" &&
              index[1].starts_with("1,first.png,4,2,") && index[1].find(",named," + encoded_size + ",") != std::string::npos &&
              index[2].starts_with("3,third.png,4,2," + indexed_hash + ",named," + encoded_size + ",") &&
              index[3].starts_with("3,frame_00000003.png,4,2," + indexed_hash + ",numbered," + encoded_size + ",") &&
              index[2].substr(index[2].size() - 8) == index[3].substr(index[3].size() - 8),
          "the capture index records each published picture and its frame hash");
    check(!rp::Capture(o, nullptr).ok() && read_lines(o.shot_dir / "shots.csv") == index &&
              read_lines(dir / "hashes.txt") == lines,
          "an existing screenshot index and its picture hashes are preserved");
    rp::Capture::Options alias;
    alias.shot_dir = dir / "alias";
    alias.hashes = (alias.shot_dir / "shots.csv").string();
    alias.shot_index = true;
    check(!rp::Capture(alias, nullptr).ok() && !std::filesystem::exists(alias.shot_dir / "shots.csv"),
          "picture hashes cannot use the reserved screenshot index path");
    for (const bool by_bytes : {false, true}) {
        rp::Capture::Options limited;
        limited.shot_dir = dir / (by_bytes ? "byte-limit" : "count-limit");
        limited.hashes = (dir / (by_bytes ? "byte-limit.txt" : "count-limit.txt")).string();
        limited.shot_index = true;
        if (by_bytes) limited.shot_byte_limit = std::filesystem::file_size(o.shot_dir / "first.png");
        else limited.shot_limit = 1;
        std::vector<std::string> messages;
        rp::Capture bounded(limited, [&](const std::string& message) { messages.push_back(message); });
        const std::vector<std::string> names{"one", "one", "two"};
        bounded.picture(1, 4, 2, pic, names);
        bounded.picture(2, 4, 2, pic, names);
        check(bounded.ok() && bounded.failed() && messages.size() == 1 &&
                  messages.front().find(by_bytes ? "byte limit" : "count limit") != std::string::npos,
              "a screenshot budget records one failure for the first omitted picture");
        check(std::filesystem::exists(limited.shot_dir / "one.png") &&
                  !std::filesystem::exists(limited.shot_dir / "two.png") &&
                  read_lines(limited.shot_dir / "shots.csv").size() == 2 && read_lines(limited.hashes).size() == 2,
              "budget accounting preserves published images and keeps capturing hashes");
    }
    rp::Capture::Options bad;
    bad.hashes = (dir / "no" / "such" / "folder" / "h.txt").string();
    check(!rp::Capture(bad, nullptr).ok(), "a hash file that can't be written");
    bad.hashes = dir.string();
    check(!rp::Capture(bad, nullptr).ok() && std::filesystem::is_directory(dir),
          "a directory cannot be opened as a hash log");
    bad.hashes = (dir / "hashes.txt").string() + std::string("\0other", 6);
    check(!rp::Capture(bad, nullptr).ok() && read_lines(dir / "hashes.txt") == lines,
          "a path with an embedded NUL cannot truncate the existing hash log");

    bad.hashes = o.hashes;
    bad.shot_dir = dir / "hashes.txt" / "unwritable";
    check(!rp::Capture(bad, nullptr).ok() && read_lines(dir / "hashes.txt") == lines,
          "an invalid screenshot folder preserves the previous hash log");
    {
        rp::Capture::Options failed_start;
        failed_start.shot_dir = dir / "retry-capture";
        failed_start.shot_index = true;
        failed_start.hashes = (dir / "missing-parent" / "hashes.txt").string();
        check(!rp::Capture(failed_start, nullptr).ok() &&
                  !std::filesystem::exists(failed_start.shot_dir / "shots.csv"),
              "a hash file that fails to open leaves no screenshot index behind");
        failed_start.hashes = (dir / "retry-capture-hashes.txt").string();
        rp::parse_frames("9", failed_start.shot_frames, error);
        rp::Capture retried(failed_start, nullptr);
        const std::vector<std::string> names{"", "retry", ""};
        retried.picture(9, 4, 2, pic, names);
        check(retried.ok() && !retried.failed() &&
                  read_lines(failed_start.shot_dir / "shots.csv").size() == 3 &&
                  std::filesystem::is_regular_file(failed_start.shot_dir / "frame_00000009.png") &&
                  std::filesystem::is_regular_file(failed_start.shot_dir / "retry.png"),
              "retrying in the same folder can record one numbered and one named shot");
    }
    {
        rp::Capture::Options only_pictures;
        only_pictures.shot_dir = o.shot_dir;
        std::vector<std::string> messages;
        rp::Capture cap(only_pictures, [&](const std::string& message) { messages.push_back(message); });
        const std::vector<std::string> named = {"first"};
        const auto old_size = std::filesystem::file_size(o.shot_dir / "first.png");
        cap.picture(4, 0, 0, {}, named);
        check(messages.size() == 1 && std::filesystem::file_size(o.shot_dir / "first.png") == old_size,
              "an invalid readback cannot replace a completed image");
        std::filesystem::create_directories(o.shot_dir / "obstruction.png" / "inside");
        const std::vector<std::string> blocked = {"obstruction"};
        rp::Capture blocked_output(only_pictures, [&](const std::string& message) { messages.push_back(message); });
        blocked_output.picture(5, 4, 2, pic, blocked);
        check(blocked_output.failed() && messages.size() == 2 &&
                  std::filesystem::is_directory(o.shot_dir / "obstruction.png" / "inside"),
              "a failed screenshot publication preserves the destination and reports the failure");
        const std::vector<std::string> outside = {"../outside"};
        cap.picture(6, 4, 2, pic, outside);
        check(messages.size() == 3 && !std::filesystem::exists(dir / "outside.png"),
              "direct screenshot requests must use a name within the capture folder");
    }
    {
        namespace fs = std::filesystem;
        const auto original = fs::current_path();
        fs::current_path(dir);
        rp::Capture relative({"", {}, "relative", {}}, nullptr);
        fs::current_path(dir / "shots");
        const std::string names[] = {"left", "right", "left"};
        check(relative.picture(7, 4, 2, pic, names, false) == 0, "PNG-only capture skips an unused picture hash");
        fs::current_path(original);
        std::string left, right;
        check(qilin::rt::read_file(dir / "relative" / "left.png", left) &&
                  qilin::rt::read_file(dir / "relative" / "right.png", right) &&
                  left == right && !fs::exists(dir / "shots" / "relative"),
              "multiple screenshots share the same pixels in the original capture folder");
    }
    {
        rp::Capture hash_capture({"1", {}, {}, {}}, [&](const std::string& message) {
            check(message.starts_with("frame 8:"), "a malformed picture produces a diagnostic instead of a hash");
        });
        check(hash_capture.picture(8, 4, 2, std::span(pic).first(pic.size() - 1), {}) == 0,
              "hash capture rejects incomplete pixel data");
    }
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

// ---- the program's side ------------------------------------------------------------------------------------------

std::map<std::string, std::string> g_env;
const char* fake_getenv(const char* name) {
    auto it = g_env.find(name);
    return it == g_env.end() ? nullptr : it->second.c_str();
}

void settings_tests() {
    rp::Settings s;
    std::string error;
    g_env = {};
    check(rp::settings_from(fake_getenv, s, error) && !s.active && !s.headless, "nothing set: no replay");
    g_env = {{"TOAD_REPLAY", "1"}, {"TOAD_REPLAY_FRAMES", "10s"}};
    check(rp::settings_from(fake_getenv, s, error) && s.active && s.script.empty() && s.end_frame == 600, "TOAD_REPLAY=1, ten seconds");
    g_env = {{"TOAD_REPLAY", "a.txt"}, {"TOAD_PICTURE_HASHES", "h.txt"}};
    check(rp::settings_from(fake_getenv, s, error) && s.script == "a.txt" && s.headless, "a script; hashes are headless");
    g_env = {{"TOAD_REPLAY", "0"}, {"TOAD_HEADLESS", "1"}};
    check(rp::settings_from(fake_getenv, s, error) && !s.active && s.headless, "TOAD_REPLAY=0 is off");
    g_env = {{"TOAD_REPLAY_FRAMES", "ten"}};
    check(!rp::settings_from(fake_getenv, s, error) && error.starts_with("TOAD_REPLAY_FRAMES"), "a bad frame count");
    g_env = {{"TOAD_HASH_FRAMES", "3-1"}};
    check(!rp::settings_from(fake_getenv, s, error), "a bad frame set");
    g_env = {{"TOAD_HEADLESS", "mistyped"}};
    check(!rp::settings_from(fake_getenv, s, error) && error.starts_with("TOAD_HEADLESS") && s.headless,
          "an invalid headless value is reported and preserves the previous settings");
    check(rp::settings_from(nullptr, s, error) && error.empty() && !s.headless && !s.active,
          "a missing environment uses the default settings");

    g_env = {{"TOAD_REPLAY_FRAMES", "ten"}, {"TOAD_SHOT_FRAMES", "5-8"}};
    std::vector<std::string> args{"--game", "fixture game", "--replay", "my script.txt", "--replay-frames", "1",
                                  "--picture-hashes=1", "--shots", "frame pictures", "--replay-frames=2s", "--fps=60"};
    check(rp::settings_from_args(fake_getenv, args, s, args, error) && s.active && s.headless &&
              s.script == "my script.txt" && s.end_frame == 120 && s.hashes == "1" &&
              s.shot_dir == "frame pictures" && s.shot_frames == "5-8",
          "command-line replay options override the environment and retain other environment options");
    const std::vector<std::string> game{"--game", "fixture game", "--fps=60"};
    check(args == game, "only replay arguments are removed from the settings command line");
    const std::vector<std::string> invalid{"--replay-frames=bad"};
    check(!rp::settings_from_args(fake_getenv, invalid, s, args, error) && error.starts_with("--replay-frames") &&
              args == game && s.end_frame == 120, "invalid values are attributed to the flag and preserve the settings");
    const std::vector<std::string> missing{"--shots", "--windowed"};
    check(!rp::settings_from_args(nullptr, missing, s, args, error) && error == "--shots needs a value",
          "a replay option cannot consume another game flag as its value");
    const std::vector<std::string> no_shots{"--shot-frames=4"};
    check(!rp::settings_from_args(nullptr, no_shots, s, args, error) && error.starts_with("--shot-frames needs") && args == game,
          "an explicit frame selector requires a capture destination and preserves previous settings");
    g_env = {{"TOAD_SHOTS", "frames"}, {"TOAD_PICTURE_HASHES", "1"}};
    const std::vector<std::string> capture_frames{"--shot-frames=4", "--hash-frames", "every:2"};
    check(rp::settings_from_args(fake_getenv, capture_frames, s, args, error) && args.empty()
              && s.shot_frames == "4" && s.hash_frames == "every:2",
          "explicit selectors accept capture destinations from the environment");
    const std::vector<std::string> limits{"--shot-limit", "7", "--shot-byte-limit=4096"};
    check(rp::settings_from_args(fake_getenv, limits, s, args, error) && args.empty() &&
              s.shot_limit == 7 && s.shot_byte_limit == 4096, "explicit screenshot budgets parse over the environment");
    check(!rp::settings_from_args(nullptr, limits, s, args, error) && error.starts_with("--shot-limit"),
          "screenshot budgets require a destination");
}

// The guest presents frames whose pictures are their numbers; the main thread pumps and reads them back.
void program_tests() {
    const auto dir = scratch();
    const uint32_t w = 8, h = 4;
    const uint64_t hash3 = rp::picture_hash(picture(w, h, 3));
    {
        std::ofstream script(dir / "script.txt");
        char text[192];
        std::snprintf(text, sizeof text, "hash:%016llX A for 2\n+0 control hide_hud for 1\n+0 mouse 4,-1.5 for 1\n+0 shot three\n+1 end\n",
                      static_cast<unsigned long long>(hash3));
        script << text;
    }
    rp::set_log(+[](const char* line) { std::printf("  replay: %s\n", line); });
    rp::Settings s;
    s.active = true;
    s.script = (dir / "script.txt").string();
    s.hashes = (dir / "hashes.txt").string();
    s.shot_dir = (dir / "shots").string();
    std::string error;
    check(rp::start(s, error), "started: " + error);
    check(rp::active() && rp::capturing() && rp::headless() && rp::pad_source(), "a replay that captures");
    const auto* current_player = rp::pad_source();
    rp::Settings bad_destination;
    bad_destination.hashes = (dir / "missing-folder" / "hashes.txt").string();
    check(!rp::start(bad_destination, error) && rp::pad_source() == current_player && rp::capturing(),
          "a new capture that cannot open its output keeps the current replay");
    hid::set_pad_source(rp::pad_source());
    rp::attach_display();
    static bool hud_hidden = false;
    static std::array<float, 2> mouse_delta{};
    rp::set_control_sink([](std::string_view name, bool held) { if (name == "hide_hud") hud_hidden = held; });
    rp::set_mouse_sink([](float x, float y) { mouse_delta[0] += x; mouse_delta[1] += y; });

    std::atomic<uint64_t> presented{0};
    std::vector<uint32_t> buttons_seen(8);
    std::array<bool, 5> hud_seen{};
    std::array<std::array<float, 2>, 5> mouse_seen{};
    std::thread guest([&] {
        for (uint64_t f = 1; f <= 4; ++f) {  // (the script ends at 4)
            presented = f;   // nx::render::present
            rp::on_present();  // (waits for the picture)
            buttons_seen[f] = rp::pad_source()->pad(0).buttons;  // the game's polls in that frame
            hud_seen[f] = hud_hidden;
            mouse_seen[f] = mouse_delta;
            mouse_delta = {};
            const uint64_t t0 = rp::system_tick();
            check(t0 > f * rp::Clock::kTicksPerFrame && t0 < (f + 1) * rp::Clock::kTicksPerFrame, "the tick at frame " + std::to_string(f));
        }
    });
    uint64_t reads = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!rp::finished() && std::chrono::steady_clock::now() < until) {
        const uint64_t n = presented.load();
        rp::shown(n, [&] { ++reads; return picture(w, h, uint8_t(n)); }, w, h);
        std::this_thread::yield();
    }
    const bool done = rp::finished();
    check(done && rp::frame() == 4, "the script's end reached");
    guest.join();
    rp::stop();
    rp::set_control_sink(nullptr);
    rp::set_mouse_sink(nullptr);
    hid::set_pad_source(nullptr);

    check(buttons_seen[3] == qilin::host::kPadB && buttons_seen[4] == qilin::host::kPadB && buttons_seen[2] == 0 &&
              buttons_seen[1] == 0,
          "A from the frame whose picture had the hash, for two frames");
    check(hud_seen == std::array<bool, 5>{false, false, false, true, false},
          "a one-frame program control runs at the frame whose picture matched");
    check(mouse_seen == std::array<std::array<float, 2>, 5>{{{}, {}, {}, {4.0f, -1.5f}, {}}},
          "a one-frame mouse move from a picture match is delivered once");
    const auto lines = read_lines(dir / "hashes.txt");
    bool each = lines.size() == 4;
    for (size_t i = 0; i < lines.size() && each; ++i)
        each = lines[i] == rp::hash_line(i + 1, rp::picture_hash(picture(w, h, uint8_t(i + 1))), w, h, 3);
    check(each, "every frame's own picture hashed, in order (lockstep)");
    check(reads == lines.size(), "each picture read back once");
    check(std::filesystem::exists(dir / "shots" / "three.png"), "the shot a hash started (the next frame's picture)");
    check(!rp::active() && !rp::pad_source(), "stopped");
    check(current_player && current_player->pad(0).buttons == 0 && !current_player->connected(0),
          "a borrowed replay pad stays valid and stops delivering input after the session ends");

    rp::Settings invalid;
    invalid.hashes = s.hashes;
    invalid.hash_frames = "2-1";
    check(!rp::start(invalid, error) && error.starts_with("TOAD_HASH_FRAMES") && read_lines(dir / "hashes.txt") == lines,
          "programmatic setup refuses malformed selectors before it truncates outputs");

    rp::Settings zero;
    zero.active = true;
    zero.script = s.script;
    { std::ofstream script(dir / "script.txt"); script << "0 end\n"; }
    check(rp::start(zero, error) && rp::frame() == 0 && rp::finished(), "a script can end before the first frame");
    check(error.empty() && rp::pad_source() == current_player && current_player->connected(0),
          "a new replay session reuses the same input adapter and clears an earlier setup error");
    rp::stop();

    rp::Settings old, replacement;
    old.hashes = "1";
    replacement.active = true;
    replacement.end_frame = 1;
    check(rp::start(old, error) && rp::headless(), "programmatic capture requests a headless display");
    unsigned restarted = 0;
    rp::shown(1, [&] {
        rp::stop();
        restarted += rp::start(replacement, error);
        rp::attach_display();
        return picture(w, h, 1);
    }, w, h);
    check(restarted == 1 && rp::frame() == 0 && !rp::finished(), "a late picture cannot advance a replacement session");
    rp::shown(1, [] { return std::vector<uint8_t>{}; }, w, h);
    check(!rp::finished(), "a shown frame cannot finish the replay before the guest records it");
    rp::on_present();
    check(rp::finished(), "the replacement session finishes on its own frame");
    rp::stop();

    rp::Settings missing;
    missing.active = true;
    missing.script = s.script;
    missing.hashes = (dir / "missing-picture-hashes.txt").string();
    missing.shot_dir = (dir / "missing-picture-shots").string();
    { std::ofstream script(dir / "script.txt"); script << "1 shot first\n2 shot second\n2 end\n"; }
    check(rp::start(missing, error), "start a capture with a missing present");
    rp::attach_display();
    unsigned early = 0;
    rp::shown(1, [&] { ++early; return picture(w, h, 1); }, w, h);
    check(early == 0, "an early picture waits until the guest publishes its script actions");
    std::thread missing_guest([] { rp::on_present(); rp::on_present(); });
    const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (rp::frame() < 1 && std::chrono::steady_clock::now() < timeout) std::this_thread::yield();
    rp::shown(1, {}, w, h);
    while (rp::frame() < 2 && std::chrono::steady_clock::now() < timeout) std::this_thread::yield();
    rp::shown(2, [] { return picture(w, h, 2); }, w, h);
    check(rp::finished(), "the missing picture releases the guest and the next present finishes the replay");
    check(rp::capture_failed(), "the replay reports a failed capture despite finishing");
    rp::stop();
    missing_guest.join();
    const auto remaining_hashes = read_lines(dir / "missing-picture-hashes.txt");
    check(remaining_hashes.size() == 1 && remaining_hashes.front().starts_with("00000002 ") &&
              !std::filesystem::exists(dir / "missing-picture-shots" / "first.png") &&
              std::filesystem::exists(dir / "missing-picture-shots" / "second.png"),
          "the missing frame is not replaced with a previous picture and the next frame retains its number");

    rp::Settings failed_readback;
    failed_readback.active = true;
    failed_readback.end_frame = 1;
    failed_readback.hashes = "1";
    check(rp::start(failed_readback, error) && !rp::capture_failed(), "new captures start without prior errors");
    rp::on_present();
    rp::shown(1, []() -> std::vector<uint8_t> { throw std::runtime_error("fixture readback failure"); }, w, h);
    check(rp::finished() && rp::capture_failed(), "a readback exception records a failure and completes the replay");
    rp::stop();

    rp::Settings sparse;
    sparse.active = true;
    sparse.end_frame = 8;
    sparse.hash_frames = "5";
    sparse.hashes = (dir / "sparse-hashes.txt").string();
    check(rp::start(sparse, error), "start a sparse capture");
    rp::attach_display();
    std::atomic<uint64_t> returned{0};
    std::thread sparse_guest([&] {
        for (uint64_t f = 1; f <= 8; ++f) {
            rp::on_present();
            returned = f;
        }
    });
    const auto sparse_timeout = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (rp::frame() < 5 && std::chrono::steady_clock::now() < sparse_timeout) std::this_thread::yield();
    check(rp::frame() == 5 && returned == 4, "unselected frames run on until the requested picture");
    rp::shown(5, [] { return picture(w, h, 5); }, w, h);
    while (rp::frame() < 8 && std::chrono::steady_clock::now() < sparse_timeout) std::this_thread::yield();
    check(rp::frame() == 8 && returned == 7 && !rp::finished(), "a capture waits for the renderer at its last frame");
    rp::shown(8, {}, w, h);
    check(rp::finished(), "acknowledging the last present finishes a sparse capture");
    rp::stop();
    sparse_guest.join();
    const auto sparse_lines = read_lines(dir / "sparse-hashes.txt");
    check(sparse_lines.size() == 1 && sparse_lines.front().starts_with("00000005 "),
          "only the requested frame writes a picture hash");

    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

#if defined(_WIN32)
void windows_environment_test() {
    const auto dir = scratch();
    const auto script = dir / u8"script-\U0001f9ea.txt";
    const auto hashes = dir / u8"hashes-\U0001f9ea.txt";
    std::ofstream(script) << "1 end\n";
    for (const wchar_t* name : {L"TOAD_REPLAY_FRAMES", L"TOAD_HEADLESS", L"TOAD_HASH_FRAMES", L"TOAD_SHOTS", L"TOAD_SHOT_FRAMES"})
        check(_wputenv_s(name, L"") == 0, "clear a replay test override");
    check(_wputenv_s(L"TOAD_REPLAY", script.c_str()) == 0 &&
              _wputenv_s(L"TOAD_PICTURE_HASHES", hashes.c_str()) == 0,
          "set native Windows paths for a replay script and hash file");
    if (const bool started = rp::start_from_env(); started) {
        rp::on_present();
        rp::shown(1, [] { return picture(4, 2, 1); }, 4, 2);
        check(rp::finished(), "a script reached by its Unicode path controls the run");
        rp::stop();
        check(read_lines(hashes).size() == 1, "a hash capture works with a Unicode environment path");
    } else {
        check(false, "the runtime starts with Unicode replay environment paths");
    }
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}
#endif

}  // namespace

int main() {
    corpus_tests();
    script_tests();
    mapping_tests();
    player_tests();
    clock_tests();
    capture_tests();
    settings_tests();
    program_tests();
#if defined(_WIN32)
    windows_environment_test();
#endif
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
