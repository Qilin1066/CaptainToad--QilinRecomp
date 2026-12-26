#pragma once
// What the player's chosen folder holds, for the launcher's identify
// contract (tools/player-kit/launcher/ADOPTING.md) and for extraction:
//   - their NSP dumps (the base game, its 1.3.0 update, any add-on
//     content), read with their own keys; or
//   - a folder they extracted already: exefs/ (main, sdk, ...) and romfs/
//     (the update's, applied over the base game's), with add-on content in
//     aoc/<title id>/ (its RomFS, or a romfs folder inside). A collection
//     can hold the extracted 1.3.0 build one folder down and share its aoc/.
// Extraction writes <out>/layout.txt for the game (docs/runtime-interfaces.md,
// section 6): `exefs = <dir>`, `romfs = <dir>`, `aoc.<title id> = <dir>`.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace toad {

// The supported build.
inline constexpr std::string_view kGameTitle = "Captain Toad: Treasure Tracker";
inline constexpr std::string_view kBuildName = "Captain Toad: Treasure Tracker 1.3.0";
inline constexpr uint64_t kBaseTitleId = 0x01009BF0072D4000ull;
inline constexpr uint64_t kUpdateTitleId = 0x01009BF0072D4800ull;
inline constexpr uint32_t kUpdateVersion = 196608;  // v196608, shown as 1.3.0
// The 1.3.0 update's main (NSO module ID, the GNU build ID's first 20 bytes).
inline constexpr std::string_view kMainBuildId = "8f75c9b8b7ff69d96d6fbd6533a5930120985b2d";

struct Identity {
    int code = 2;  // 0 the supported build, 3 readable but not it, 2 unreadable
    bool ok = false;
    std::string title, id, version, message;
};

struct Options {
    std::optional<std::filesystem::path> keys;  // --keys: a prod.keys file or its folder
    uint64_t room = 0;  // --room: bytes to leave free after the extraction, for the build that follows it
};

// What was found, for extraction.
struct GameSource {
    enum class Kind { Nsps, Extracted } kind = Kind::Nsps;
    std::filesystem::path base_nsp, update_nsp;
    std::vector<std::pair<uint64_t, std::filesystem::path>> aoc_nsps;
    std::filesystem::path exefs, romfs;  // Extracted
    std::vector<std::pair<uint64_t, std::filesystem::path>> aoc_folders;
};

// identify: quick, writes nothing. `want` is game.txt's build ("" for any).
Identity identify(const std::filesystem::path& input, std::string_view want, const Options& options,
                  GameSource* source = nullptr);
std::string to_json(const Identity& i);

// extract: identify, then the NSPs' ExeFS, RomFS (the update's patch over the
// base game's) and add-on RomFS into `out` (or, for an extracted folder,
// layout.txt naming the player's folders). Skipped when `out` already holds
// what these same files gave (extract-stamp.txt). Progress lines go to
// `say`. Returns 0, or the identify code with its message in `error`.
int extract(const std::filesystem::path& input, const std::filesystem::path& out, const Options& options,
            const std::function<void(const std::string&)>& say, std::string& error);

// The layout.txt lines written into `out` (read by `qilin lift` and the game).
struct Layout {
    std::filesystem::path exefs, romfs;
    std::vector<std::pair<uint64_t, std::filesystem::path>> aoc;
};
std::optional<Layout> read_layout(const std::filesystem::path& folder, std::string& error);

std::string version_text(uint32_t version);  // 196608 -> "1.3.0"; else "v<N>"

}  // namespace toad
