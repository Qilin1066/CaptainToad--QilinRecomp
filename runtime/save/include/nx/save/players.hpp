// Several players on one computer, each with a save of their own.
//
// The first player's save is the data folder's own (save/, save-backup-*, save-import...: import.hpp, commit.hpp), as it
// was before there were others, and stays readable as it is. Each other player has a folder in <data>/players/, "2" to
// "8", laid out as a data folder is, so everything that takes a data folder for its save takes theirs:
//   players/chosen.txt     whose save the next start plays (none: the first's)
//   players/<n>/name.txt   the name the player gave (players/1 holds only that)
//   players/<n>/save/ ...  the save, its working copy, its backups, its queued import
//   players/removed-<n>-<time>/   a player taken off the list: nothing is deleted
//
// Runtime code: no std::format.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nx::save {

inline constexpr int kMostPlayers = 8;
inline constexpr size_t kLongestPlayerName = 48;  // bytes of UTF-8

struct Player {
    int number = 1;
    std::string name;   // empty: none given ("Player 2" in the program's words)
    std::string saved;  // when the save was last written, as current_save_time; empty: no save yet
};

// The first player, then the others by number.
std::vector<Player> players(const std::filesystem::path& data);
// Whose save the next start plays: the first's when nobody is chosen or the chosen one is gone.
int chosen_player(const std::filesystem::path& data);
// Where a player's save lives: the folder to give import.hpp and commit.hpp.
std::filesystem::path player_folder(const std::filesystem::path& data, int number);

bool choose_player(const std::filesystem::path& data, int number, std::string& error);
// An empty name takes the name away. Control characters are left out, spaces around too, and what is too long.
bool name_player(const std::filesystem::path& data, int number, std::string_view name, std::string& error);
// A new player, with an empty save, or a copy of player `copy_of`'s committed one. The caller keeps the game from
// committing meanwhile (runtime/src's fs_add_player). Nothing: `error` says why.
std::optional<int> add_player(const std::filesystem::path& data, std::string& error, int copy_of = 0);
// Taken off the list, its folder kept as players/removed-<n>-<time>. Not the first, and not while it plays: the
// caller sees to that. The choice of a removed player goes back to the first.
bool remove_player(const std::filesystem::path& data, int number, std::string& error);

}  // namespace nx::save
