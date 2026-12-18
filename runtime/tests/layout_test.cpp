// layout.txt, as players write it by hand (README, "Game files") and qilin extract writes it (runtime/src/game_layout.cpp):
// a byte order mark, Windows line ends, comments and other tools' keys are read past; paths relative to the game
// folder; add-on content by title id; and each mistake named with its line, never a start with half a layout.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <qilin/path.hpp>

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
    const fs::path game = fs::temp_directory_path() / ("toad_layout_test_" + std::to_string(stamp));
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

    // A path in quotes, as for a command line.
    e = read(game, "exefs = \"exefs\"\nromfs = 'romfs'\n", p);
    check(e.empty() && p.exefs == qilin::utf8_path(game / "exefs") && p.romfs == qilin::utf8_path(game / "romfs"),
          "paths in quotes: " + e);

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

    std::error_code ec;
    fs::remove_all(game, ec);
    if (failures) return 1;
    std::puts("layout_test: ok");
    return 0;
}
