// The data folder's lock (from Mario Kart: Double Dash!!) (host/include/qilin/host/paths.hpp): taken once, refused to a second
// taker while held (the second open of the lock file is what another copy of the game would
// make), given up for a restart and taken again.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>

#include "qilin/host/paths.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
}  // namespace

int main() {
    qilin::host::set_app("wiiplay", "Wii Play");  // (the lock is named for the game: wiiplay.lock)
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "wiiplay_folder_lock_test";
    dir += "-" + std::to_string(std::random_device{}());  // this run's own: runs at once can't share it
    std::filesystem::remove_all(dir);
    const std::string value = dir.string();
#if defined(_WIN32)
    _putenv_s("TOAD_SAVE_DIR", value.c_str());
#else
    setenv("TOAD_SAVE_DIR", value.c_str(), 1);
#endif
    check(qilin::host::user_folder() == dir, "the folder is TOAD_SAVE_DIR's");
    check(qilin::host::lock_user_folder(0), "the first taker gets the lock");
    check(std::filesystem::exists(dir / "wiiplay.lock"), "the lock is wiiplay.lock in the folder");
    bool obstructed = true;
    check(!qilin::host::lock_user_folder(0, &obstructed) && !obstructed, "a second taker is refused while it's held");
    check(!qilin::host::lock_user_folder(200), "and still refused after waiting");
    qilin::host::unlock_user_folder();
#if defined(_WIN32)
    check(!std::filesystem::exists(dir / "wiiplay.lock"), "let go, wiiplay.lock is gone (none left behind after a run)");
#endif
    check(qilin::host::lock_user_folder(0), "once let go (a restart), it can be taken again");
    qilin::host::unlock_user_folder();
    std::error_code ec;
    const auto obstruction = dir / "wiiplay.lock";
    std::filesystem::remove(obstruction, ec);
    check(std::filesystem::create_directory(obstruction), "put a directory at the lock path");
    bool in_the_way = false;
    check(!qilin::host::lock_user_folder(0, &in_the_way) && in_the_way && std::filesystem::is_directory(obstruction),
          "a directory in place of the lock is preserved and prevents startup");
    std::filesystem::remove(obstruction, ec);
    check(qilin::host::lock_user_folder(0), "the lock can be acquired after the obstruction is removed");
    qilin::host::unlock_user_folder();
    std::filesystem::remove_all(dir, ec);
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
