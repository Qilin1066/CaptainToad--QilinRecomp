// layout.txt, the game folder's index (README, "Game files"): where the extracted ExeFS, RomFS and add-on content are.
// Apart from main.cpp so layout_test reads made-up folders without the game.
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <qilin/path.hpp>
#include <qilin/rt/file.hpp>
#include <qilin/rt/layout_text.hpp>

#include "process.hpp"

namespace nx {

namespace {
constexpr const char* kReach = ". Is its drive connected, and may you read the folder?";

bool holds_game_folders(const std::filesystem::path& folder) {
    std::error_code ec;
    for (const char* name : {"ObjectData", "StageData", "SystemData"})
        if (std::filesystem::is_directory(folder / name, ec)) return true;
    return false;
}

// A layout.txt written by hand often names the folder an extractor made, with the RomFS one deeper ("romfs" in it): that
// one, then.
std::string contents_of(const std::string& named) {
    const std::filesystem::path folder = qilin::native_path(named);
    if (!holds_game_folders(folder) && holds_game_folders(folder / "romfs")) return qilin::utf8_path(folder / "romfs");
    return named;
}
}  // namespace

std::string romfs_problem(const std::string& romfs) {
    std::string missing;
    std::error_code ec;
    const std::filesystem::path plain = qilin::plain_path(qilin::native_path(romfs));
    for (const char* name : {"EffectData", "FontData", "LayoutData", "LocalizedData", "ObjectData", "ShaderData", "SoundData", "StageData", "SystemData"}) {
        const std::filesystem::path folder = qilin::native_path(romfs) / name;
        std::filesystem::directory_iterator it(folder, ec);
        if (ec || it == std::filesystem::directory_iterator{}) missing += (missing.empty() ? "" : ", ") + std::string(name);
    }
    if (missing.empty()) return {};
    return "the game's files in " + qilin::utf8_path(plain) + " are not complete (missing or empty: " + missing + "): extract or copy them again";
}

std::string read_layout(const std::string& game_dir, Process& out) {
    namespace fs = std::filesystem;
    if (game_dir.empty() || game_dir.find('\0') != std::string::npos) return "invalid game folder for layout.txt";
    fs::path dir;
    try {
        dir = qilin::native_path(game_dir);
    } catch (const std::runtime_error&) {
        return "the game folder path is not valid UTF-8";
    }
    std::error_code ec;
    dir = fs::absolute(dir, ec);
    if (ec) return "couldn't resolve the game folder " + game_dir + ": " + ec.message();
    const fs::path file = dir / "layout.txt";
    const auto status = fs::status(file, ec);
    if (ec && ec != std::errc::no_such_file_or_directory)
        return "couldn't inspect layout.txt in " + game_dir + ": " + ec.message() + kReach;
    if (!fs::exists(status))
        return "no layout.txt in " + game_dir +
               ": give --game the folder qilin extract wrote, or one with a layout.txt naming the extracted exefs and "
               "romfs (README, \"Playing\")";
    if (!fs::is_regular_file(status)) return "layout.txt in " + game_dir + " must be a regular file";
    std::string text;
    if (!qilin::rt::read_file(file, text, qilin::rt::kLayoutTextLimit))
        return "couldn't finish reading layout.txt in " + game_dir + " (expected at most 1 MiB)";
    Process parsed;
    const auto resolve = [&](std::string_view value) {
        fs::path path = qilin::native_path(value);
        if (path.has_root_path() && !path.is_absolute())
            throw std::invalid_argument("use a full absolute path or a path relative to the game folder");
        return qilin::utf8_path((path.is_absolute() ? path : dir / path).make_preferred());  // (after \\?\ a / is no separator)
    };
    const auto error = qilin::rt::layout_fields(text, [&](std::string_view key, std::string_view value,
                                                         std::optional<uint64_t> id) -> std::string {
        try {
            if (key == "exefs") {
                parsed.exefs = resolve(value);
            } else if (key == "romfs") {
                parsed.romfs = resolve(value);
            } else if (key == "shaders") {
                parsed.shaders = resolve(value);
            } else {
                parsed.aoc[*id] = resolve(value);
            }
        } catch (const std::invalid_argument& e) {
            return "ambiguous path for " + std::string(key) + ": " + e.what();
        } catch (const std::system_error& e) {
            return "cannot read path for " + std::string(key) + " (" + e.code().message() + ")";
        } catch (const std::runtime_error&) {
            // (LLVM's libc++ on Windows: a path that isn't UTF-8, from an editor saving in the ANSI code page)
            return "the path for " + std::string(key) + " isn't UTF-8 text: save layout.txt as UTF-8";
        }
        return {};
    });
    if (!error.empty()) return error;
    if (parsed.exefs.empty()) return "layout.txt names no exefs";
    if (parsed.romfs.empty()) return "layout.txt names no romfs";
    const fs::path exefs = qilin::native_path(parsed.exefs);
    const bool found_exefs = fs::is_directory(exefs, ec);
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
        return "couldn't inspect ExeFS in " + parsed.exefs + ": " + ec.message() + kReach;
    if (!found_exefs)
        return "no folder " + parsed.exefs + " (layout.txt's exefs): use the folder containing main and sdk, and connect the drive if it is on another";
    for (const char* module : {"main", "sdk"}) {
        const bool found = fs::is_regular_file(exefs / module, ec);
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            return "couldn't inspect " + std::string(module) + " in " + parsed.exefs + ": " + ec.message() + kReach;
        if (!found)
            return "no " + std::string(module) + " in " + parsed.exefs +
                   " (layout.txt's exefs): extract the 1.3.0 update's exefs there (README, \"Game files\")";
    }
    const bool found_romfs = fs::is_directory(qilin::native_path(parsed.romfs), ec);
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
        return "couldn't inspect RomFS in " + parsed.romfs + ": " + ec.message() + kReach;
    if (!found_romfs)
        return "no folder " + parsed.romfs + " (layout.txt's romfs): extract the 1.3.0 update's RomFS there (README), and connect the drive if it is on "
               "another";
    out.game = qilin::utf8_path(dir);
    out.exefs = std::move(parsed.exefs);
    // (Windows: a file in them may lie past what it opens otherwise. The names in the RomFS have up to 61 characters.)
    const auto deep = [](const std::string& folder) {
        return qilin::utf8_path(qilin::deep_path(qilin::native_path(contents_of(folder)), 72));
    };
    out.romfs = deep(parsed.romfs);
    out.shaders = std::move(parsed.shaders);
    out.aoc = std::move(parsed.aoc);
    for (auto& [id, folder] : out.aoc) folder = deep(folder);
    return "";
}

std::filesystem::path find_game_in_documents(const std::filesystem::path& documents, std::string& problem) {
    namespace fs = std::filesystem;
    problem.clear();
    std::error_code ec;
    fs::path complete, incomplete;
    bool several_incomplete = false;
    constexpr const char* several = "more than one game folder in Documents: keep one";
    for (fs::directory_iterator it(documents, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        if (path.filename() == "qilin") continue;
        std::error_code entry_error;
        if (!it->is_directory(entry_error)) continue;
        const auto layout_status = fs::symlink_status(path / "layout.txt", entry_error);
        const bool names_layout = fs::exists(layout_status);
        if (!names_layout && !fs::is_directory(path / "exefs", entry_error)) continue;
        Process layout;
        if (names_layout && read_layout(qilin::utf8_path(path), layout).empty()) {
            if (complete.empty()) complete = path;
            else if (!fs::equivalent(complete, path, entry_error)) {
                problem = several;
                return {};
            }
        } else if (!several_incomplete) {
            if (incomplete.empty()) incomplete = path;
            else several_incomplete = !fs::equivalent(incomplete, path, entry_error);
        }
    }
    if (ec) {
        problem = "can't read the Documents folder: " + ec.message();
        return {};
    }
    if (!complete.empty()) return complete;
    if (several_incomplete) {
        problem = several;
        return {};
    }
    if (incomplete.empty()) problem = "no game folder in Documents: copy the extracted game (exefs, romfs) there";
    return incomplete;
}

std::filesystem::path shader_pack_path(const Process& p) {
    if (!p.shaders.empty()) return qilin::native_path(p.shaders);
    std::filesystem::path exefs = qilin::native_path(p.exefs);
    while ((!exefs.has_filename() || exefs.filename() == ".") && exefs.has_relative_path())
        exefs = exefs.parent_path();
    const std::filesystem::path beside = exefs.parent_path() / "shaders.pack";
    std::error_code ec;
    if (std::filesystem::is_regular_file(beside, ec) || p.game.empty()) return beside;
    const std::filesystem::path in_game = qilin::native_path(p.game) / "shaders.pack";
    return std::filesystem::is_regular_file(in_game, ec) ? in_game : beside;
}

}  // namespace nx
