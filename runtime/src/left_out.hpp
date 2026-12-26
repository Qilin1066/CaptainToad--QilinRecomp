// A lift may leave out the functions that nothing seems to reach (recomp/reach.py, --reach short). Should the game call
// one all the same, this session can't go on, but the next build can: it is noted in the game folder, where the lift step
// (qilin lift) finds it and leaves nothing out, and the build that ran is no longer taken for a finished one.
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include <nx/module.h>
#include <qilin/path.hpp>

namespace nx {

inline constexpr const char* kLiftFull = "lift-full.txt";  // (tools/player-kit/qilin/main.cpp reads it by this name)

inline bool is_left_out(const ModuleInfo& module, uint64_t offset) {
    return module.left_out && std::binary_search(module.left_out, module.left_out + module.left_out_count, offset);
}

// Notes `what` in the game folder. True when the launcher or the app will build the game again: it was one of their
// builds, whose record beside the game folder is gone now.
inline bool lift_full_next(const std::string& game, const std::string& what) {
    namespace fs = std::filesystem;
    if (game.empty()) return false;
    const fs::path folder = qilin::native_path(game);
    {
        std::ofstream out(folder / kLiftFull, std::ios::binary | std::ios::app);
        out << what << '\n';
        out.close();
        if (!out) return false;  // (without the note a new build would be as short as this one)
    }
    bool again = false;
    std::error_code ec;
    // RecompLauncher's record, and the Android app's.
    for (const char* record : {"built-with.txt", "complete"}) again |= fs::remove(folder / ".." / record, ec) && !ec;
    return again;
}

// Whether such a note waits for a build that the launcher still has to make: it looks at its record when it is opened, and
// one that stays open goes on offering the old game. (Any other folder's note stops nobody: nothing would build it again.)
inline bool lift_full_waits(const std::string& game) {
    namespace fs = std::filesystem;
    if (game.empty()) return false;
    const fs::path folder = qilin::native_path(game), work = folder / "..";
    std::error_code ec;
    return fs::exists(folder / kLiftFull, ec) && fs::exists(work / "build.log", ec) && !fs::exists(work / "built-with.txt", ec);
}

}  // namespace nx
