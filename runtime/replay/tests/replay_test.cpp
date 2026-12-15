// The replay library without the game: scripts (and the corpus replay_check.py checks too), the controllers a
// script makes as nn::hid maps them, the clocks, the picture hash and files, and the program's side (lockstep,
// hash conditions, the end) with a guest thread presenting synthetic pictures.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "nx/hid/hid.hpp"
#include "nx/replay/capture.hpp"
#include "nx/replay/clock.hpp"
#include "nx/replay/player.hpp"
#include "nx/replay/replay.hpp"
#include "nx/replay/script.hpp"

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

    uint64_t f = 0;
    check(rp::parse_time("2.5s", f) && f == 150, "2.5 s is 150 frames");
    check(rp::parse_time("0.01s", f) && f == 1, "seconds round to the nearest frame");
    check(rp::parse_time("9999999.5s", f) && f == 599999970, "time conversion retains fractional seconds near the maximum");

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
    rp::Player late(parse("4294967296 A\n+18446744073709551615 shot boundary"));
    check(late.shots(4294967296ull).empty() && late.shots(UINT64_MAX) == std::vector<std::string>{"boundary"},
          "an overflowing relative offset does not bring a shot forward");
    at(29);
    check(!p.connected(1) && p.connected(0), "players as they were at 29");
    at(30);
    check(p.connected(1) && !p.connected(0), "players connect and go at 30");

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
    std::vector<uint8_t> many(4 * 1000);
    for (size_t i = 0; i < 1000; ++i) many[i * 4] = uint8_t(i), many[i * 4 + 1] = uint8_t(i >> 8);
    check(rp::count_colors(many) == 256, "colours counted up to 256");
    check(rp::hash_line(7, 0xAB, 1280, 720, 3) == "00000007 picture 00000000000000AB 1280x720 colors 3", "a hash line");

    const auto dir = scratch();
    rp::Capture::Options o;
    o.hashes = (dir / "hashes.txt").string();
    std::string error;
    rp::parse_frames("2-3", o.hash_frames, error);
    o.shot_dir = dir / "shots";
    rp::parse_frames("3", o.shot_frames, error);
    {
        rp::Capture cap(o, nullptr);
        check(cap.ok(), "a capture");
        check(!cap.wants(1, false) && cap.wants(1, true) && cap.wants(2, false) && cap.wants(3, false), "the frames wanted");
        for (uint64_t f = 1; f <= 3; ++f) {
            const auto p = picture(4, 2, uint8_t(f));
            const std::vector<std::string> named = f == 1 ? std::vector<std::string>{"first"} : std::vector<std::string>{};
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
    rp::Capture::Options bad;
    bad.hashes = (dir / "no" / "such" / "folder" / "h.txt").string();
    check(!rp::Capture(bad, nullptr).ok(), "a hash file that can't be written");

    bad.hashes = o.hashes;
    bad.shot_dir = dir / "hashes.txt" / "unwritable";
    check(!rp::Capture(bad, nullptr).ok() && read_lines(dir / "hashes.txt") == lines,
          "an invalid screenshot folder preserves the previous hash log");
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
        cap.picture(5, 4, 2, pic, blocked);
        check(messages.size() == 2 && std::filesystem::is_directory(o.shot_dir / "obstruction.png" / "inside"),
              "a failed screenshot publication preserves the destination and reports the failure");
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
}

// The guest presents frames whose pictures are their numbers; the main thread pumps and reads them back.
void program_tests() {
    const auto dir = scratch();
    const uint32_t w = 8, h = 4;
    const uint64_t hash3 = rp::picture_hash(picture(w, h, 3));
    {
        std::ofstream script(dir / "script.txt");
        char text[160];
        std::snprintf(text, sizeof text, "hash:%016llX A for 2\n+0 shot three\n+1 end\n", static_cast<unsigned long long>(hash3));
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
    hid::set_pad_source(rp::pad_source());
    rp::attach_display();

    std::atomic<uint64_t> presented{0};
    std::vector<uint32_t> buttons_seen(8);
    std::thread guest([&] {
        for (uint64_t f = 1; f <= 4; ++f) {  // (the script ends at 4)
            presented = f;   // nx::render::present
            rp::on_present();  // (waits for the picture)
            buttons_seen[f] = rp::pad_source()->pad(0).buttons;  // the game's polls in that frame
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
    hid::set_pad_source(nullptr);

    check(buttons_seen[3] == qilin::host::kPadB && buttons_seen[4] == qilin::host::kPadB && buttons_seen[2] == 0 &&
              buttons_seen[1] == 0,
          "A from the frame whose picture had the hash, for two frames");
    const auto lines = read_lines(dir / "hashes.txt");
    bool each = lines.size() == 4;
    for (size_t i = 0; i < lines.size() && each; ++i)
        each = lines[i] == rp::hash_line(i + 1, rp::picture_hash(picture(w, h, uint8_t(i + 1))), w, h, 3);
    check(each, "every frame's own picture hashed, in order (lockstep)");
    check(reads == lines.size(), "each picture read back once");
    check(std::filesystem::exists(dir / "shots" / "three.png"), "the shot a hash started (the next frame's picture)");
    check(!rp::active() && !rp::pad_source(), "stopped");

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
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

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
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
