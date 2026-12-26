// layout.txt, as players write it by hand (README, "Game files") and qilin extract writes it (runtime/src/game_layout.cpp):
// a byte order mark, Windows line ends, comments and other tools' keys are read past; paths relative to the game
// folder; add-on content by title id; and each mistake named with its line, never a start with half a layout.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <qilin/path.hpp>
#include <qilin/rt/layout_text.hpp>

#include "last_stop.hpp"
#include "layout_inventory.hpp"
#include "left_out.hpp"
#include "process.hpp"
#include "start_times.hpp"

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        failures++;
    }
}

void write(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

// The layout `text` in a game folder with an extracted exefs (main and sdk) and romfs: what read_layout says.
std::string read(const fs::path& game, const std::string& text, nx::Process& out) {
    write(game / "layout.txt", text);
    out = nx::Process{};
    return nx::read_layout(qilin::utf8_path(game), out);
}

bool starts(const std::string& text, const std::string& prefix) { return text.rfind(prefix, 0) == 0; }

}  // namespace

int main() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path game = fs::canonical(fs::temp_directory_path()) / ("toad_layout_test_" + std::to_string(stamp));
    fs::create_directories(game / "exefs");
    fs::create_directories(game / "romfs");
    fs::create_directories(game / "aoc" / "01009BF0072D5001");
    write(game / "exefs" / "main", "NSO0");
    write(game / "exefs" / "sdk", "NSO0");
    nx::Process p;

    check(starts(nx::read_layout(qilin::utf8_path(game / "missing"), p), "no layout.txt in "), "no layout.txt: named");

    // As qilin extract writes it, with what a hand-edited file may add.
    std::string e = read(game,
                         "\xEF\xBB\xBF# made by hand\r\n"
                         "\r\n"
                         "exefs = exefs\r\n"
                         "  romfs=romfs  \r\n"
                         "keys = elsewhere\r\n"
                         "aoc.0x01009BF0072D5001 = aoc/01009BF0072D5001\r\n"
                         "aoc.01009bf0072d5002 = " + qilin::utf8_path(game / "aoc" / "other") + "\r\n",
                         p);
    check(e.empty(), "a good layout: " + e);
    check(p.exefs == qilin::utf8_path(game / "exefs"), "exefs relative to the game folder: " + p.exefs);
    check(p.romfs == qilin::utf8_path(game / "romfs"), "romfs, spaces trimmed: " + p.romfs);
    check(p.aoc.size() == 2, "two add-on contents");
    check(p.aoc.count(0x01009BF0072D5001ull) && p.aoc[0x01009BF0072D5001ull] == qilin::utf8_path(game / "aoc" / "01009BF0072D5001"),
          "add-on content by title id, 0x or not");
    check(p.aoc.count(0x01009BF0072D5002ull) && p.aoc[0x01009BF0072D5002ull] == qilin::utf8_path(game / "aoc" / "other"),
          "an absolute path kept as it is");
    nx::Process mixed;
    std::string at_limit = "exefs=exefs\rromfs=romfs\r\n# ";
    at_limit.resize(qilin::rt::kLayoutTextLimit, ' ');
    check(read(game, at_limit, mixed).empty() && mixed.romfs == qilin::utf8_path(game / "romfs"),
          "mixed line endings and a layout at the size limit are accepted");
    write(game / "layout.txt", at_limit + ' ');
    check(!nx::read_layout(qilin::utf8_path(game), mixed).empty() && mixed.romfs == qilin::utf8_path(game / "romfs"),
          "an oversized layout leaves the previous snapshot intact");

    p.data = "the existing data folder";
    p.main_stack_size = 12345;
    write(game / "layout.txt", "exefs = exefs\nromfs = missing\n");
    check(!nx::read_layout(qilin::utf8_path(game), p).empty() && p.aoc.size() == 2 &&
              p.romfs == qilin::utf8_path(game / "romfs"),
          "a failed reload keeps the previous layout");
    write(game / "layout.txt", "exefs = exefs\n");
    check(nx::read_layout(qilin::utf8_path(game), p) == "layout.txt names no romfs",
          "a reload cannot use a required path from the old layout");
    write(game / "layout.txt", "exefs = exefs\nromfs = romfs\n");
    check(nx::read_layout(qilin::utf8_path(game), p).empty() && p.aoc.empty() &&
              p.data == "the existing data folder" && p.main_stack_size == 12345,
          "a successful reload clears stale add-ons and preserves other process fields");
    fs::create_directories(game / "bad" / "layout.txt");
    check(nx::read_layout(qilin::utf8_path(game / "bad"), p).ends_with("must be a regular file") &&
              p.game == qilin::utf8_path(game),
          "a directory named layout.txt gives a file-type error and preserves game state");
    const auto previous_working_dir = fs::current_path();
    fs::current_path(game.parent_path());
    e = nx::read_layout(qilin::utf8_path(game.filename()), p);
    fs::current_path(previous_working_dir);
    check(e.empty() && p.game == qilin::utf8_path(game) && fs::is_regular_file(qilin::native_path(p.exefs) / "main"),
          "a relative game folder remains usable after the working directory changes");

    // A path in quotes, as for a command line.
    e = read(game, "exefs = \"exefs\"\nromfs = 'romfs'\n", p);
    check(e.empty() && p.exefs == qilin::utf8_path(game / "exefs") && p.romfs == qilin::utf8_path(game / "romfs"),
          "paths in quotes: " + e);
    const fs::path commented_romfs = game / " romfs #2";
    fs::create_directory(commented_romfs);
    e = read(game, "exefs = exefs\nromfs = \" romfs #2\" # comment\n", p);
    check(e.empty() && p.romfs == qilin::utf8_path(commented_romfs),
          "quoted paths preserve leading spaces and # while allowing a trailing comment");
    e = read(game, "exefs = exefs\nromfs = \" romfs #2\"  # comment can contain \"quotes\"\n", p);
    check(e.empty() && p.romfs == qilin::utf8_path(commented_romfs), "other quotes in a comment remain part of the comment");

    // Each mistake: what is wrong, and where.
    e = read(game, "exefs = exefs\nromfs romfs\n", p);
    check(e == "layout.txt line 2: no '='", "no '=': " + e);
    e = read(game, "exefs = exefs\nromfs =\n", p);
    check(e == "layout.txt line 2: missing path for romfs", "no path: " + e);
    e = read(game, "exefs = exefs\nromfs = romfs\naoc.xyz = aoc\n", p);
    check(e == "layout.txt line 3: bad title id", "a title id that isn't hexadecimal: " + e);
    e = read(game, "exefs = exefs\nromfs = romfs\naoc.0 = aoc\n", p);
    check(e == "layout.txt line 3: bad title id", "title id 0: " + e);
    e = read(game, std::string("exefs = exefs\nromfs = ro\0mfs\n", 29), p);
    check(e == "layout.txt line 2: embedded NUL byte", "an embedded NUL: " + e);
    e = read(game, "romfs = romfs\n", p);
    check(e == "layout.txt names no exefs", "no exefs: " + e);
    e = read(game, "exefs = exefs\n", p);
    check(e == "layout.txt names no romfs", "no romfs: " + e);
    e = read(game, "exefs = romfs\nromfs = romfs\n", p);
    check(starts(e, "no main in "), "an exefs without the game's modules: " + e);
    write(game / "not-exefs", "fixture");
    e = read(game, "exefs = not-exefs\nromfs = romfs\n", p);
    check(starts(e, "no folder ") && e.find("layout.txt's exefs") != e.npos,
          "a file in place of the ExeFS folder is diagnosed directly");
    fs::remove(game / "exefs" / "sdk");
    e = read(game, "exefs = exefs\nromfs = romfs\n", p);
    check(starts(e, "no sdk in "), "an exefs without sdk: " + e);
    write(game / "exefs" / "sdk", "NSO0");
    e = read(game, "exefs = exefs\nromfs = nothing-here\n", p);
    check(starts(e, "no folder "), "a romfs that isn't there: " + e);

    // The shader pack: beside the exefs, else in the game folder (an exefs named somewhere else).
    fs::create_directories(game / "dumps" / "exefs");
    write(game / "dumps" / "exefs" / "main", "NSO0");
    write(game / "dumps" / "exefs" / "sdk", "NSO0");
    e = read(game, "exefs = dumps/exefs/\nromfs = romfs\n", p);
    check(e.empty() && nx::shader_pack_path(p) == game / "dumps" / "shaders.pack", "no pack: beside the exefs (named)");
    write(game / "shaders.pack", "pack");
    check(nx::shader_pack_path(p) == game / "shaders.pack", "the pack in the game folder is found");
    write(game / "dumps" / "shaders.pack", "pack");
    check(nx::shader_pack_path(p) == game / "dumps" / "shaders.pack", "the pack beside the exefs comes first");
    e = read(game, "exefs = dumps/exefs/./\nromfs = romfs\n", p);
    check(e.empty() && nx::shader_pack_path(p) == game / "dumps" / "shaders.pack",
          "a trailing dot in the ExeFS path keeps the pack beside that folder");
    const fs::path explicit_pack = game / "custom #2.pack";
    write(game / "layout.txt", "exefs = dumps/exefs\nromfs = romfs\nshaders = \"custom #2.pack\"\n");
    check(nx::read_layout(qilin::utf8_path(game), p).empty() && nx::shader_pack_path(p) == explicit_pack,
          "an explicitly named shader pack is used even if its file is missing");
    write(game / "layout.txt", "exefs = dumps/exefs\nromfs = romfs\n");
    check(nx::read_layout(qilin::utf8_path(game), p).empty() && p.shaders.empty() &&
              nx::shader_pack_path(p) == game / "dumps" / "shaders.pack",
          "a successful reload without a shader path restores automatic shader pack lookup");

    const fs::path documents = game / "Documents";
    check(nx::find_game_in_documents(documents, e).empty() && starts(e, "can't read the Documents folder"),
          "automatic discovery reports a missing or unreadable Documents folder");
    fs::create_directories(documents / "qilin" / "exefs");
    write(documents / "note.txt", "unrelated");
    check(nx::find_game_in_documents(documents, e).empty() && starts(e, "no game folder"),
          "automatic discovery ignores runtime data and unrelated files");
    fs::create_directories(documents / "bad-index" / "layout.txt");
    check(nx::find_game_in_documents(documents, e) == documents / "bad-index" && e.empty(),
          "automatic discovery offers a malformed index for a specific layout diagnosis");
    fs::remove(documents / "bad-index" / "layout.txt");
    fs::remove(documents / "bad-index");
    const auto extracted = documents / fs::path(u8"game-\u4fdd");
    fs::create_directories(extracted / "exefs");
    check(nx::find_game_in_documents(documents, e) == extracted && e.empty(),
          "automatic discovery finds a single game and clears an earlier error");
    std::error_code link_error;
    fs::create_directory_symlink(extracted, documents / "shortcut", link_error);
    if (!link_error)
        check(fs::equivalent(nx::find_game_in_documents(documents, e), extracted),
              "automatic discovery counts a folder and its shortcut only once");
    fs::create_directories(documents / "another" / "exefs");
    check(nx::find_game_in_documents(documents, e).empty() && starts(e, "more than one game folder"),
          "automatic discovery asks which folder to keep when there are multiple games");
    const fs::path installed = documents / "installed";
    fs::create_directories(installed / "custom-exefs");
    fs::create_directories(installed / "custom-romfs");
    write(installed / "custom-exefs" / "main", "NSO0");
    write(installed / "custom-exefs" / "sdk", "NSO0");
    write(installed / "layout.txt", "exefs=custom-exefs\nromfs=custom-romfs\n");
    check(nx::find_game_in_documents(documents, e) == installed && e.empty(),
          "automatic discovery prefers a complete layout with custom folder names");
    const fs::path second = documents / "another";
    write(second / "layout.txt", "exefs=../installed/custom-exefs\nromfs=../installed/custom-romfs\n");
    check(nx::find_game_in_documents(documents, e).empty() && starts(e, "more than one game folder"),
          "automatic discovery still reports multiple complete layouts");
#if defined(_WIN32)
    e = read(installed, "exefs=Q:custom-exefs\nromfs=custom-romfs\n", p);
    check(e.find("ambiguous path for exefs") != std::string::npos, "drive-relative layout paths produce a specific diagnosis");
#endif
    // The RomFS (and an add-on's) one folder deeper than layout.txt says, and one that isn't whole.
    fs::create_directories(installed / "custom-romfs" / "romfs" / "StageData");
    fs::create_directories(installed / "addon" / "romfs" / "ObjectData");
    e = read(installed, "exefs=custom-exefs\nromfs=custom-romfs\naoc.01009BF0072D5001=addon\n", p);
    check(e.empty() && qilin::native_path(p.romfs) == installed / "custom-romfs" / "romfs" && p.aoc.size() == 1 &&
              qilin::native_path(p.aoc.begin()->second) == installed / "addon" / "romfs",
          "the RomFS in a folder named romfs inside the one named is found");
    check(nx::romfs_problem(p.romfs).find("empty: EffectData, FontData, ") != std::string::npos &&
              nx::romfs_problem(p.romfs).find("StageData") != std::string::npos, "a RomFS that isn't whole says what is missing");
    for (const char* name : {"EffectData", "FontData", "LayoutData", "LocalizedData", "ObjectData", "ShaderData", "SoundData", "StageData", "SystemData"})
        fs::create_directories(qilin::native_path(p.romfs) / name), write(qilin::native_path(p.romfs) / name / "a.szs", "x");
    check(nx::romfs_problem(p.romfs).empty(), "a whole one");
    // A game folder so deep that the RomFS's longest names lie past the 260 characters which Windows opens otherwise.
    {
        const fs::path deep = game / std::string(100, 'd') / std::string(200 - std::min<size_t>(game.native().size() + 102, 190), 'e');
        const fs::path far = qilin::deep_path(deep);
        fs::create_directories(far / "exefs"), fs::create_directories(far / "romfs");
        write(far / "exefs" / "main", "NSO0"), write(far / "exefs" / "sdk", "NSO0");
        const std::string longest = std::string(57, 'n') + ".szs";
        write(far / "romfs" / longest, "x");
        nx::Process d;
        const std::string said = read(deep, "exefs = exefs\nromfs = romfs\n", d);
        check(said.empty() && fs::is_regular_file(qilin::native_path(d.romfs) / longest), "a file far down in a deep RomFS is found: " + said);
        check(nx::romfs_problem(d.romfs).find(qilin::utf8_path(deep / "romfs") + " are not complete") != std::string::npos,
              "a deep folder is named as it was given: " + nx::romfs_problem(d.romfs));
        // The same folder named in the form without that limit, with what lies further down, counted and checked too.
        fs::create_directories(far / "own" / "exefs"), fs::create_directories(far / "own" / "romfs" / "StageData");
        write(far / "own" / "exefs" / "main", "NSO0"), write(far / "own" / "exefs" / "sdk", "NSO0");
        write(far / "own" / "romfs" / "StageData" / longest, "abc");
        const std::string there = read(far, "exefs = own/exefs\nromfs = own/romfs\n", d);
        check(there.empty() && fs::is_regular_file(qilin::native_path(d.exefs) / "main") &&
                  fs::is_regular_file(qilin::native_path(d.romfs) / "StageData" / longest), "a deep folder in its long form: " + there);
        for (const fs::path& romfs : {qilin::native_path(d.romfs), fs::canonical(far / "own" / "romfs")}) {
            const auto all = nx::inventory_layout_root(romfs);
            check(all.problem.empty() && all.files == 1 && all.folders == 1 && all.bytes == 3 && all.redirects == 0, "a deep folder is counted: " + all.problem);
        }
        const auto one = nx::check_layout_resource(qilin::native_path(d.romfs), fs::path("StageData") / longest);
        check(!one.problem && one.bytes == 3, std::string("a file in a deep folder is checked: ") + (one.problem ? one.problem : ""));
        fs::remove_all(qilin::deep_path(game / std::string(100, 'd')));
    }
    // The start's line in the log: each part once, what took nothing left out.
    {
        using namespace std::chrono_literals;
        const nx::StartTimes::Clock::time_point began{};
        nx::StartTimes times(began);
        times.done("settings", began + 4ms), times.done("nothing", began + 4ms), times.done("window", began + 304ms);
        times.done("settings", began + 310ms);
        check(times.line("the game", began + 2310ms) == "2.31 s: settings 10 ms, window 300 ms, the game 2000 ms", "the start's times");
    }
    // What the last session's log says of its end.
    check(nx::stop_said_in("").empty() && nx::stop_said_in("host: closed\nmemory: fine\n").empty(), "a session that ended well");
    check(nx::stop_said_in("a\nFAULT: first\n  build: x\nFATAL: no memory\r\n  build: x\n") == "no memory",
          "the last stop, on its own line, without the line's end");
    check(nx::stop_said_in("said FATAL: in the middle\n FAULT: indented").empty(), "a line that only mentions one isn't a stop");
    check(nx::stop_said_in("FAULT: cut off by the crash") == "cut off by the crash", "a line without its end");
    const std::string long_stop = nx::stop_said_in("FATAL: " + std::string(299, 'x') + "\xC3\xA9" + std::string(50, 'y'));
    check(long_stop == std::string(299, 'x') + "...", "a long one is cut before a letter, not inside it");
    std::error_code ec;
    {  // A function called that the lift left out: noted for the next one, and the build that ran is a finished one no more.
        const fs::path work = game / "work", in = work / "game", note = in / nx::kLiftFull;
        fs::create_directories(in);
        const std::string folder = qilin::utf8_path(in);
        const auto text = [&] {
            std::ifstream file(note, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), {});
        };
        check(!nx::lift_full_next(folder, "main+10") && text() == "main+10\n", "noted; a folder nobody's build is in asks for one by hand");
        for (const char* record : {"built-with.txt", "complete"}) {
            write(work / record, "x");
            check(nx::lift_full_next(folder, record) && !fs::exists(work / record), "a build's record goes");
        }
        check(text() == "main+10\nbuilt-with.txt\ncomplete\n", "each on a line of its own");
        check(!nx::lift_full_next("", "x"), "no game folder");
        write(work / "complete", "x");
        fs::remove(note, ec);
        fs::create_directories(note);  // (it can't be written)
        check(!nx::lift_full_next(folder, "x") && fs::exists(work / "complete"), "without a note the build stays: the next would be as short");
    }
    fs::remove_all(game, ec);
    if (failures) return 1;
    std::puts("layout_test: ok");
    return 0;
}
