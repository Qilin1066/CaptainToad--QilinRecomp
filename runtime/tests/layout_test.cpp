// layout.txt, as players write it by hand (README, "Game files") and qilin extract writes it (runtime/src/game_layout.cpp):
// a byte order mark, Windows line ends, comments and other tools' keys are read past; paths relative to the game
// folder; add-on content by title id; and each mistake named with its line, never a start with half a layout.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <qilin/path.hpp>
#include <qilin/rt/layout_text.hpp>

#include "process.hpp"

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
    check(p.aoc.count(0x01009BF0072D5001ull) && p.aoc[0x01009BF0072D5001ull] == qilin::utf8_path(game / "aoc/01009BF0072D5001"),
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
    std::error_code ec;
    fs::remove_all(game, ec);
    if (failures) return 1;
    std::puts("layout_test: ok");
    return 0;
}
