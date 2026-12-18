// layout.txt, the game folder's index (README, "Game files"): where the extracted ExeFS, RomFS and add-on content are.
// Apart from main.cpp so layout_test reads made-up folders without the game.
#include <filesystem>
#include <stdexcept>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

#include <qilin/path.hpp>
#include <qilin/rt/options.hpp>

#include "process.hpp"

namespace nx {

std::string read_layout(const std::string& game_dir, Process& out) {
    const std::filesystem::path dir = qilin::native_path(game_dir);
    std::ifstream f(dir / "layout.txt");
    out.game = game_dir;
    if (!f)
        return "no layout.txt in " + game_dir +
               ": give --game the folder qilin extract wrote, or one with a layout.txt naming the extracted exefs and "
               "romfs (README, \"Playing\")";
    auto resolve = [&](const std::string& v) {
        std::filesystem::path p = qilin::native_path(v);
        return qilin::utf8_path(p.is_absolute() ? p : dir / p);
    };
    std::string line;
    int number = 0;
    while (std::getline(f, line)) {
        number++;
        if (number == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        const std::string prefix = "layout.txt line " + std::to_string(number) + ": ";
        if (line.find('\0') != std::string::npos) return prefix + "embedded NUL byte";
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return prefix + "no '='";
        auto trim = [](std::string s) {
            const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        };
        const std::string key = trim(line.substr(0, eq));
        std::string value = trim(line.substr(eq + 1));
        // A path written in quotes (as for a command line: "C:/My Games/exefs") is the path inside them.
        if (value.size() >= 2 && value.front() == value.back() && (value.front() == '"' || value.front() == '\''))
            value = trim(value.substr(1, value.size() - 2));
        if (key != "exefs" && key != "romfs" && !key.starts_with("aoc.")) continue;  // for other tools
        if (value.empty()) return prefix + "missing path for " + key;
        try {
            if (key == "exefs") {
                out.exefs = resolve(value);
            } else if (key == "romfs") {
                out.romfs = resolve(value);
            } else {
                std::string_view title = qilin::rt::trim_number(std::string_view(key).substr(4));
                if (title.starts_with("0x") || title.starts_with("0X")) title.remove_prefix(2);
                const auto id = qilin::rt::parse_integer<uint64_t>(title, 16);
                if (!id || *id == 0) return prefix + "bad title id";
                out.aoc[*id] = resolve(value);
            }
        } catch (const std::system_error& e) {
            return prefix + "cannot read path for " + key + " (" + e.code().message() + ")";
        } catch (const std::runtime_error&) {
            // (LLVM's libc++ on Windows: a path that isn't UTF-8, from an editor saving in the ANSI code page)
            return prefix + "the path for " + key + " isn't UTF-8 text: save layout.txt as UTF-8";
        }
    }
    if (!f.eof() || f.bad()) return "couldn't finish reading layout.txt in " + game_dir;
    if (out.exefs.empty()) return "layout.txt names no exefs";
    if (out.romfs.empty()) return "layout.txt names no romfs";
    std::error_code ec;
    for (const char* module : {"main", "sdk"})
        if (!std::filesystem::is_regular_file(qilin::native_path(out.exefs) / module, ec))
            return "no " + std::string(module) + " in " + out.exefs +
                   " (layout.txt's exefs): extract the 1.3.0 update's exefs there (README, \"Game files\")";
    if (!std::filesystem::is_directory(qilin::native_path(out.romfs), ec))
        return "no folder " + out.romfs + " (layout.txt's romfs): extract the 1.3.0 update's RomFS there (README)";
    return "";
}

std::filesystem::path shader_pack_path(const Process& p) {
    std::filesystem::path exefs = qilin::native_path(p.exefs);
    if (!exefs.has_filename()) exefs = exefs.parent_path();  // a trailing separator
    const std::filesystem::path beside = exefs.parent_path() / "shaders.pack";
    std::error_code ec;
    if (std::filesystem::is_regular_file(beside, ec) || p.game.empty()) return beside;
    const std::filesystem::path in_game = qilin::native_path(p.game) / "shaders.pack";
    return std::filesystem::is_regular_file(in_game, ec) ? in_game : beside;
}

}  // namespace nx
