// nn::fs's pure parts (runtime/src/fs_guest.hpp): what a guest path component may name, and what a write may cover.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "fs_guest.hpp"
#include "player_notices.hpp"
#include "mod_files.hpp"
#include <nx/guest_buffer.hpp>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

bool refused(std::string_view part) { return !nx::fs_guest::component(part).has_value(); }

}  // namespace

int main() {
    using nx::fs_guest::component;
    using nx::fs_guest::read_fits;
    using nx::fs_guest::write_fits;
    namespace stdfs = std::filesystem;

    // Plain names: themselves, one element, under the folder they are added to.
    const auto save = component("GameData.bin");
    check(save && *save == stdfs::path("GameData.bin"), "a file name is itself");
    const auto japanese = component("\xE3\x82\xBB\xE3\x83\xBC\xE3\x83\x96");  // UTF-8
    check(japanese && !japanese->has_parent_path() && !japanese->has_root_path(), "a UTF-8 name is one name");
    check(component("a.b.c").has_value() && component("...").has_value(), "dots inside a name are a name");

    // Nothing that leaves the mount's folder or isn't a name. ("..\\..\\x" and "C:x" climbed out on Windows.)
    check(refused("") && refused(".") && refused(".."), "empty, . and .. are not names");
    check(refused("..\\..\\outside.txt") && refused("a\\b"), "a backslash is refused (a separator on Windows)");
    check(refused("C:") && refused("C:outside.txt") && refused("file:stream"), "a colon is refused (a drive, a stream)");
    const stdfs::path root = stdfs::path("data") / "save.work";
    for (std::string_view bad : {"..\\..\\outside.txt", "C:outside.txt", ".."}) {
        stdfs::path out = root;
        if (const auto name = component(bad)) out /= *name;
        check(out == root, "a refused component leaves the path in the mount");
    }

    // Not UTF-8 (Shift-JIS): no exception, whatever the platform makes of it (Windows: refused).
    bool threw = false;
    std::optional<stdfs::path> sjis;
    try {
        sjis = component("\x83\x5A\x81\x5B\x83\x75");
    } catch (...) {
        threw = true;
    }
    check(!threw, "a name that isn't UTF-8 doesn't throw");
    check(!sjis || (!sjis->has_parent_path() && !sjis->has_root_path()), "and is one name if taken");

    // Writes: inside the file, or past its end with AllowAppend; never a negative offset or an end past 2^63.
    int64_t end = -1;
    check(write_fits(0, 16, 16, false, end) && end == 16, "a write inside the file");
    check(!write_fits(8, 16, 16, false, end), "past the end without AllowAppend");
    check(read_fits(0, 16) && read_fits(16, 16) && read_fits(0, 0), "a read inside the file, or at its end");
    check(!read_fits(17, 16) && !read_fits(-1, 16) && !read_fits(INT64_MIN, 0), "a read past the end or before the start is out of range");
    check(write_fits(8, 16, 16, true, end) && end == 24, "past the end with AllowAppend");
    check(!write_fits(-16, 32, 64, true, end), "a negative offset is out of range (it wrapped to a small end)");
    check(!write_fits(INT64_MAX - 4, 8, 0, true, end), "an end past 2^63 is out of range");
    check(write_fits(int64_t(3) << 31, 4, int64_t(4) << 31, false, end) && end == (int64_t(3) << 31) + 4,
          "an offset past 4 GiB is kept whole");

    check(refused(std::string_view("part\0other", 10)), "a name with an embedded NUL is refused");
    check(!write_fits(0, 1, -1, true, end), "an unknown file size does not allow an append");
    check(nx::guest_buffer_fits(0, 0) && nx::guest_buffer_fits(0x1000, 0x80), "empty and representable buffer ranges are accepted");
    check(!nx::guest_buffer_fits(0, 1) && !nx::guest_buffer_fits(UINTPTR_MAX - 5, 8),
          "nonempty buffers require a representable address range");
    using nx::fs_guest::utf8_prefix;
    const std::string_view name = "a\xE3\x82\xBB";
    check(utf8_prefix(name, 0) == 0 && utf8_prefix(name, 2) == 1 &&
              utf8_prefix(name, 3) == 1 && utf8_prefix(name, 4) == 4,
          "directory names are shortened only at complete UTF-8 characters");

    // The player's mods: laid over each other by name, left out by their name or the settings.
    const stdfs::path mods = stdfs::temp_directory_path() / ("toad_fs_guest_test_" + std::to_string(std::random_device{}()));
    stdfs::remove_all(mods);
    check(nx::fs_guest::read_mods(mods).mods.empty(), "no mods folder: none");
    const auto put = [&](const char* where) {
        stdfs::create_directories((mods / where).parent_path());
        std::ofstream(mods / where) << where;
    };
    put("Alpha/romfs/ObjectData/Player.szs"), put("Beta/ObjectData/Player.szs"), put("Beta/ObjectData/Coin.szs");
    put("Gamma.off/ObjectData/Coin.szs"), put(".hidden/ObjectData/Coin.szs"), put("loose.txt");
    const auto all = nx::fs_guest::read_mods(mods);
    check(all.mods.size() == 2 && all.mods[0] == nx::fs_guest::ModFiles::Mod{"Alpha", 1, 0, false, {"Beta"}} && all.mods[1].shares.front() == "Alpha" && all.mods[1].files == 2,
          "two mods with their files: not the one ending in .off, the hidden one or a loose file");
    const auto* player = all.find("ObjectData/Player.szs");
    check(player && player->path == mods / "Beta/ObjectData/Player.szs" && all.find("ObjectData")->directory && !all.find("Player.szs"),
          "the later name wins, and folders are found too");
    int listed = 0;
    all.each_in("ObjectData", [&](std::string_view, const auto&) { ++listed; });
    check(listed == 2, "a folder lists what all mods have in it");
    const auto some = nx::fs_guest::read_mods(mods, {"Beta"});
    check(some.mods.size() == 1 && some.find("ObjectData/Player.szs")->path == mods / "Alpha/romfs/ObjectData/Player.szs" &&
              !some.find("ObjectData/Coin.szs"), "one left out in the settings");
    // Downloads for the console: the romfs folder deeper in, and what the game has counted.
    put("Zip/atmosphere/contents/0100000000000000/RomFS/ObjectData/Hat.szs"), put("Zip/atmosphere/exefs_patches/x/a.ips");
    put("game/ObjectData/Hat.szs");
    const auto turned = nx::fs_guest::read_mods(mods, {}, {}, {"Gone", "Beta", "Alpha"});
    check(turned.mods.back().name == "Alpha" && turned.find("ObjectData/Player.szs")->path == mods / "Alpha/romfs/ObjectData/Player.szs",
          "the player's own order: the last one named wins");
    check(nx::fs_guest::read_mods(mods, {}, {}, {"Alpha"}).mods.back().name == "Alpha", "one not named comes before those that are");
    const auto packed = nx::fs_guest::read_mods(mods, {"Alpha", "game"}, mods / "game");
    check(packed.mods.size() == 2 && packed.mods[1] == nx::fs_guest::ModFiles::Mod{"Zip", 1, 1, true} && packed.find("ObjectData/Hat.szs"),
          "a mod as a download packs it, and what it can't change");
    check(packed.mods[0].files == 2 && !packed.mods[0].replacing, "a mod with none of the game's files");
#if defined(_WIN32)
    {   // The game's folder named as a very deep one is (qilin::deep_path): its files are found in it too, folders in folders.
        const stdfs::path both = stdfs::temp_directory_path() / ("toad_fs_guest_deep_" + std::to_string(std::random_device{}()));
        for (const char* in : {"mods/One/romfs", "game"}) {
            stdfs::create_directories(both / in / "SystemData" / "Inner");
            std::ofstream(both / in / "SystemData" / "Inner" / "File.szs") << "x";
        }
        const auto deep = nx::fs_guest::read_mods(both / "mods", {}, stdfs::path(L"\\\\?\\" + stdfs::absolute(both / "game").make_preferred().native()));
        check(deep.mods.size() == 1 && deep.mods[0].files == 1 && deep.mods[0].replacing == 1, "a deep game folder's files are known to the mods");
        stdfs::remove_all(both);
    }
#endif
    // As players' systems and downloads leave them: other capitals, an archive's folder in a folder, a Mac's extras, an
    // archive not unpacked, another title's files.
    put("Caps/objectdata/HAT.szs"), put("Double/Double v2/ObjectData/hat.SZS"), put("Double/__MACOSX/romfs/ObjectData/Bad.szs");
    put("Double/Double v2/ObjectData/._hat.SZS"), put("Double/Double v2/Thumbs.db"), put("Later.ZIP"), put("notes.7z.txt");
    put("Course/01009BF0072D5001/romfs/StageData/New.szs"), put("Course/01009BF0072D4000/romfs/ObjectData/Hat.szs");
    const auto left = nx::fs_guest::read_mods(mods, {"Alpha", "Beta", "Zip", "game"}, mods / "game");
    check(left.mods.size() == 3 && left.mods[0] == nx::fs_guest::ModFiles::Mod{"Caps", 1, 1, false, {"Course", "Double"}} &&
              left.mods[1].files == 1 && left.mods[1].replacing == 1 && left.mods[2].files == 1 && left.mods[2].replacing == 1,
          "a file in other capitals is the game's file, a folder in a folder is looked into, and what a Mac adds is none");
    check(left.find("ObjectData/Hat.szs") && left.find("ObjectData/Hat.szs")->path == mods / "Double/Double v2/ObjectData/hat.SZS" &&
              !left.find("StageData/New.szs"), "whatever its capitals the later mod's wins; an add-on's file isn't the game's");
    check(left.packed == std::vector<std::string>{"Later.ZIP"}, "an archive nobody unpacked is known");
    const auto add_on = nx::fs_guest::read_mods(mods, {}, mods / "game", {}, 0x01009BF0072D5001ull);
    check(add_on.mods.size() == 1 && add_on.mods[0].name == "Course" && add_on.find("StageData/New.szs"), "an add-on's own files");
    int hats = 0;
    left.each_in("objectDATA", [&](std::string_view, const auto&) { ++hats; });
    check(hats == 1, "a folder's list whatever its capitals");
    stdfs::remove_all(mods);

    // A name that is no text, in a mod: that file is left out, not every mod.
    put("One/romfs/ObjectData/Hat.szs"), put("Two/romfs/ObjectData/Coin.szs");
#if defined(_WIN32)
    const stdfs::path no_text = std::wstring{L'x', wchar_t(0xD800), L'.', L's', L'z', L's'};
#else
    const stdfs::path no_text = "x\xFF.szs";
#endif
    std::ofstream(mods / "One/romfs/ObjectData" / no_text) << "x";
#if defined(_WIN32)
    check(qilin::utf8_path(no_text) == "x\xEF\xBF\xBD.szs", "its name for a message");
    check(qilin::utf8_path(std::wstring{L'\x00E9', L'\x30AD', wchar_t(0xD83D), wchar_t(0xDE00)}) == "\xC3\xA9\xE3\x82\xAD\xF0\x9F\x98\x80", "other letters as they are");
#endif
    const auto beside = nx::fs_guest::read_mods(mods);
    check(beside.mods.size() == 2 && beside.find("ObjectData/Hat.szs") && beside.find("ObjectData/Coin.szs"), "a file whose name is no text");
    stdfs::remove_all(mods);

    // Random mods over a random game, against a plain search through the files each has, the last mod first.
    std::mt19937 random(25);
    const auto below = [&](uint32_t n) { return std::uniform_int_distribution<uint32_t>(0, n - 1)(random); };
    const auto cased = [&](std::string file) {
        for (char& c : file)
            if (below(6) == 0) c = c >= 'a' && c <= 'z' ? char(c - 32) : c >= 'A' && c <= 'Z' ? char(c + 32) : c;
        return file;
    };
    const auto small = [](std::string file) {
        for (char& c : file) c = nx::fs_guest::small_letter(c);
        return file;
    };
    int differ = 0;
    for (int round = 0; round < 12; ++round) {
        std::vector<std::string> all_names;
        for (const char* folder : {"ObjectData/", "StageData/", "LocalizedData/USen/MessageData/"})
            for (int k = 0; k < 6; ++k) all_names.push_back(folder + std::string("File") + char('a' + k) + ".szs");
        std::vector<std::string> games;
        for (const std::string& each_name : all_names)
            if (below(3)) games.push_back(each_name), put(("game/" + each_name).c_str());
        put("game/ObjectData/Always.szs");
        std::vector<std::map<std::string, std::string>> each;  // by mod: small letters -> the file as it was put
        for (int mod = 0; mod < 4; ++mod) {
            const std::string base = "mods/" + std::string(1, char('a' + mod)) + (mod % 2 ? "/romfs/" : "/");
            auto& files = each.emplace_back();
            put((base + "ObjectData/Of" + char('a' + mod) + ".szs").c_str());
            files["objectdata/of" + std::string(1, char('a' + mod)) + ".szs"] = base + "ObjectData/Of" + char('a' + mod) + ".szs";
            for (const std::string& each_name : all_names)
                if (below(3) == 0) {
                    const std::string file = base + cased(each_name);
                    put(file.c_str());
                    files[small(each_name)] = file;
                }
        }
        const auto laid = nx::fs_guest::read_mods(mods / "mods", {}, mods / "game");
        for (const std::string& wanted : all_names) {
            const std::string* want = nullptr;
            for (const auto& files : each)
                if (const auto at = files.find(small(wanted)); at != files.end()) want = &at->second;
            const auto* got = laid.find(wanted);
            // (Compared without regard to capitals: Windows keeps the folder as the first file made it.)
            const auto shown = [](const stdfs::path& path) { return qilin::utf8_path(path.lexically_normal().make_preferred()); };
            if (!got != !want || (got && !nx::fs_guest::same_name(shown(got->path), shown(mods / *want)))) ++differ;
        }
        for (size_t mod = 0; mod < each.size() && mod < laid.mods.size(); ++mod) {
            size_t replacing = 0;
            for (const auto& [low, file] : each[mod])
                replacing += std::ranges::any_of(games, [&](const std::string& own) { return small(own) == low; });
            differ += laid.mods[mod].files != each[mod].size() || laid.mods[mod].replacing != replacing;
        }
        differ += laid.mods.size() != each.size();
        stdfs::remove_all(mods);
    }
    check(!differ, "random mods: every file found as a plain search finds it, and counted right");

    // What the game's threads leave for the player's screen (player_notices.hpp).
    nx::PlayerNotices notices;
    check(!notices.take(), "nothing said: nothing to show");
    notices.say("first"), notices.say("second {0}", "why");
    const auto told = notices.take();
    check(told && std::string_view(told->text) == "second {0}" && told->value == "why" && !notices.take(), "the last one said, once");

    if (failures) return 1;
    std::puts("fs_guest_test: all passed");
    return 0;
}
