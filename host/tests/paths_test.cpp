// The data folder when its name has characters outside the system's code
// page, as %LOCALAPPDATA% has for a Japanese or accented Windows user name:
// TOAD_SAVE_DIR set to such a folder is the one used, created, and a file
// in it is written and read back. (On Windows a narrow getenv would give the
// name in the ANSI code page, with '?' for what it lacks.)
#include "qilin/host/paths.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>
#if defined(_WIN32)
#include <share.h>
#endif

#include "qilin/host/start_mark.hpp"
#include "qilin/path.hpp"
#include "qilin/program_name.hpp"
#include "qilin/rt/file.hpp"

namespace {
// "move": v0.17.0's folder, shared by the three games, copied to each game's new place once
// (move_old_folder), on folders of its own.
int move_test() {
    namespace fs = std::filesystem;
    fs::path base = fs::temp_directory_path() / u8"qilin-move-ãƒ‡ãƒ¼ã‚¿-";
    base += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(std::random_device{}());
    // (SDL's folder is in the roaming AppData on Windows, the new ones in the local.)
    const fs::path before = base / "Roaming" / "Qilin" / "WiiSports-WiiPlay-QilinComp", qilin = base / "Local" / "qilin";
    const std::vector<std::string> games = {"wiisports", "wiiplay", "wiisportsresort"};
    const char* const titles[] = {"52535045", "52484145", "525a5445"};  // (each game's NAND home, nand.cpp)
    const auto save = [&](const fs::path& folder, size_t game) { return folder / "nand" / "title" / "00010000" / titles[game] / "data" / "save.bin"; };
    const fs::path now = qilin / "wiiplay";
    int failures = 0;
    const auto check = [&](bool ok, const std::string& what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what.c_str());
        if (!ok) ++failures;
    };
    const auto put = [](const fs::path& file, const char* text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << text;
    };
    const auto read = [](const fs::path& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    std::error_code ec;
    // Every order the three games can first start in: each finds its own save (before, the first
    // took the whole folder and the other two started with none), and the old folder goes with the
    // last copy.
    size_t order[] = {0, 1, 2};
    do {
        fs::remove_all(base, ec);
        for (size_t g = 0; g < games.size(); ++g) put(save(before, g), games[g].c_str());
        put(before / "settings.ini", "[display]\n");
        put(before / "wiiplay.lock", "");
        std::string said = "start order";
        for (const size_t g : order) said += " " + games[g];
        bool all = true;
        for (size_t i = 0; i < 3; ++i) {
            const size_t g = order[i];
            const fs::path mine = qilin / games[g];
            all = all && qilin::host::move_old_folder(before, mine, games) == mine && read(save(mine, g)) == games[g] &&
                  read(mine / "settings.ini") == "[display]\n" && !fs::exists(mine / "wiiplay.lock", ec) &&
                  !fs::exists(mine / "copied-to-wiisports", ec) && fs::exists(before, ec) == (i < 2);
            all = all && qilin::host::move_old_folder(before, mine, games) == mine;  // (the next start: nothing more)
        }
        check(all && !fs::exists(before.parent_path(), ec) && std::distance(fs::directory_iterator(qilin), {}) == 3,
              said + ": each game has its saves, and the old folder goes with the last copy");
    } while (std::next_permutation(std::begin(order), std::end(order)));

    fs::remove_all(base, ec);
    put(save(before, 1), "old");
    put(save(now, 1), "saved");
    check(qilin::host::move_old_folder(before, now, games) == now && read(save(before, 1)) == "old" && read(save(now, 1)) == "saved",
          "nothing is copied onto a new folder that is there already");
    const auto nested = before / "new" / "wiiplay";
    check(qilin::host::move_old_folder(before, nested, games) == before && !fs::exists(nested.parent_path()) &&
              read(save(before, 1)) == "old", "an overlapping destination cannot copy the old folder into itself");
    fs::remove_all(base, ec);
    fs::create_directories(before);
    check(qilin::host::move_old_folder(before, before, games) == before && fs::is_directory(before),
          "the same empty source and destination survive");
    check(qilin::host::move_old_folder(before, now, games) == now && !fs::exists(before.parent_path(), ec), "an empty old folder (SDL's making) is removed");
    // A copy cut short (a crash, a power cut) left its staging folder: it goes, and the copy is made.
    fs::remove_all(base, ec);
    put(save(before, 1), "saved");
    put(qilin / "wiiplay.copying-1" / "nand" / "half.bin", "half");
    check(qilin::host::move_old_folder(before, now, games) == now && read(save(now, 1)) == "saved" && !fs::exists(qilin / "wiiplay.copying-1", ec) &&
              !fs::exists(now / "nand" / "half.bin", ec) && fs::exists(before / "copied-to-wiiplay", ec),
          "a copy cut short before is removed, and the copy is made");
#if defined(_WIN32)
    // A file in the old folder held open, unshared, stops the copy (elsewhere nothing does).
    fs::remove_all(base, ec);
    put(save(before, 1), "held");
    {
        FILE* held = _wfsopen(save(before, 1).c_str(), L"rb", _SH_DENYRW);
        check(held && qilin::host::move_old_folder(before, now, games) == before, "a copy refused plays from the old place");
        if (held) std::fclose(held);
    }
    check(read(save(before, 1)) == "held" && !fs::exists(now, ec) && std::distance(fs::directory_iterator(qilin), {}) == 0,
          "with the saves there, and nothing in the new place");
    check(qilin::host::move_old_folder(before, now, games) == now && read(save(now, 1)) == "held", "the next start copies it");
#endif
    fs::remove_all(base, ec);
    return failures ? 1 : 0;
}
}  // namespace

// With "move", move_test.
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc > 1 && std::string(argv[1]) == "move") return move_test();
    fs::path want = fs::canonical(fs::temp_directory_path()) / u8"qilin-paths-データ-Ærøskøbing-";
    want += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(std::random_device{}());
    const bool launcher = argc > 1 && std::string(argv[1]) == "launcher";
    const bool explicit_path = argc > 1 && std::string(argv[1]) == "override";
    const bool relative = (argc > 1 && std::string(argv[1]) == "relative") || explicit_path;
    const auto initial = fs::current_path();
    if (relative) fs::current_path(want.parent_path());
    const auto configured = relative ? want.filename() : want;
    fs::path other = want;
    other += "-not-this-one";
#if defined(_WIN32)
    if (_wputenv_s(L"TOAD_SAVE_DIR", launcher ? L"" : explicit_path ? other.c_str() : configured.c_str()) != 0) return 2;
    if (_wputenv_s(L"QILIN_SAVE_DIR", launcher ? want.c_str() : other.c_str()) != 0) return 2;
#else
    if ((launcher ? unsetenv("TOAD_SAVE_DIR") : setenv("TOAD_SAVE_DIR", explicit_path ? other.c_str() : configured.c_str(), 1)) != 0) return 2;
    if (setenv("QILIN_SAVE_DIR", launcher ? want.c_str() : other.c_str(), 1) != 0) return 2;
#endif
    if (explicit_path) qilin::host::set_user_folder_override(configured);
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const fs::path got = qilin::host::user_folder();
    if (relative) {
        fs::current_path(initial);
        check(got.is_absolute() && qilin::host::user_folder() == want, "relative overrides stay anchored after a directory change");
    }
    check(got == want, explicit_path ? "a relative explicit path overrides both environment variables"
                                : launcher ? "the data folder is the one QILIN_SAVE_DIR names, TOAD_SAVE_DIR unset"
                                : "the data folder is the one TOAD_SAVE_DIR names, over QILIN_SAVE_DIR");
    std::error_code ec;
    check(!fs::exists(other, ec), "the other folder isn't made");
    check(fs::is_directory(want, ec), "and it is created");
    const fs::path file = got / u8"セーブ.bin";
    if (FILE* f = qilin::rt::open_file(file, "wb")) {
#if !defined(_WIN32)
        check((fcntl(fileno(f), F_GETFD) & FD_CLOEXEC) != 0, "a file opened isn't kept across an exec (a reset)");
#endif
        std::fputs("saved", f);
        check(std::fclose(f) == 0, "a file in it is written");
    } else {
        check(false, "a file in it is written");
    }
    std::ifstream in(want / u8"セーブ.bin", std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(in), {}) == "saved", "and read back");
    {
        const auto count = [&] { return std::distance(fs::directory_iterator(want), {}); };
        const auto before = count();
        const auto well = qilin::host::folder_trouble(want, 1);
        const auto full = qilin::host::folder_trouble(want, UINTMAX_MAX);
        const auto gone = qilin::host::folder_trouble(want / "no" / "such", 1);
        check(!well && count() == before, "a folder that can be written is tried without a trace");
        check(full.nearly_full && !full.refused && full.left > 0, "a disk with less than asked for left says how much");
        check(gone.refused && !gone.why.empty(), "a folder that isn't there says why");
    }
    if (std::getenv("QILIN_VULKAN_LAYERS") == nullptr) {  // a start that never came to its first picture
        const auto mark = want / (std::string(qilin::g_program_name) + ".starting");
        check(qilin::host::begin_start(want).empty() && fs::is_regular_file(mark), "a start is marked while it is under way");
        qilin::host::start_done();
        check(!fs::exists(mark), "the player's own Quit takes the mark away");
        const auto first = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        (void)qilin::host::begin_start(want);
        qilin::host::start_shows(first);
        qilin::host::start_shows(first + std::chrono::seconds(59));
        check(fs::is_regular_file(mark), "a window closed within a minute may have been black: its mark stays");
        qilin::host::start_shows(first + std::chrono::seconds(60));
        check(!fs::exists(mark), "pictures for a minute take it away");
        check(qilin::host::begin_start(want).empty(), "the start after a good one leaves nothing out");
        check(!qilin::host::begin_start(want).empty(), "the one after a start cut short leaves other programs' overlays out");
        qilin::host::start_done();
        std::ofstream(mark) << "somebody's";
        qilin::host::start_done();
        check(fs::exists(mark), "done is done once: a mark made since is another's");
        check(qilin::host::begin_start(want / "no" / "such").empty(), "a folder that can't be written doesn't stop a start");
    }
    in.close();
    std::printf("data folder: %s\n", qilin::utf8_path(got).c_str());
    fs::remove_all(want, ec);
    return failures ? 1 : 0;
}
