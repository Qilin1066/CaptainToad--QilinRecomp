// Several players, each with a save of their own (players.hpp).
#include "nx/save/players.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <system_error>

#include "nx/save/import.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/text.hpp"
#include "save_tree.hpp"

namespace nx::save {

namespace fs = std::filesystem;

namespace {

fs::path players_folder(const fs::path& data) { return data / "players"; }
fs::path own_folder(const fs::path& data, int number) { return players_folder(data) / std::to_string(number); }
fs::path chosen_file(const fs::path& data) { return players_folder(data) / "chosen.txt"; }

bool exists(const fs::path& data, int number) {
    if (number == 1) return true;
    std::error_code ec;
    return number > 1 && number <= kMostPlayers && fs::is_directory(own_folder(data, number), ec);
}

std::string first_line(const fs::path& file) {
    std::string text;
    if (!qilin::rt::read_file(file, text, 4096)) return {};
    text = qilin::rt::player_text(text);
    return text.substr(0, text.find_first_of("\r\n"));
}

// As it is kept and shown: one line, whole characters.
std::string tidy(std::string_view name) {
    std::string out;
    const std::string text = qilin::rt::player_text(name);
    for (const char c : text)
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) out += c;
    if (out.size() > kLongestPlayerName) {
        size_t end = kLongestPlayerName;
        while (end > 0 && (static_cast<unsigned char>(out[end]) & 0xc0) == 0x80) --end;
        out.resize(end);
    }
    const size_t first = out.find_first_not_of(' ');
    if (first == out.npos) return {};
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

bool write(const fs::path& file, std::string_view text, std::string& error) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (!ec && qilin::rt::write_file_atomically(file, text, &ec)) return true;
    error = ec.message();
    return false;
}

}  // namespace

fs::path player_folder(const fs::path& data, int number) { return number <= 1 ? data : own_folder(data, number); }

int chosen_player(const fs::path& data) {
    const std::string line = first_line(chosen_file(data));
    const auto number = qilin::rt::parse_integer<int>(line);
    if (number && exists(data, *number)) return *number;
    std::error_code ec;
    if (fs::exists(chosen_file(data), ec) || ec)
        std::fprintf(stderr, "save: who plays couldn't be read from %s (\"%s\"): the first player\n", qilin::utf8_path(chosen_file(data)).c_str(), line.c_str());
    return 1;
}

std::vector<Player> players(const fs::path& data) {
    std::vector<Player> list;
    for (int n = 1; n <= kMostPlayers; ++n)
        if (exists(data, n))
            list.push_back({n, tidy(first_line(own_folder(data, n) / "name.txt")), current_save_time(player_folder(data, n))});
    return list;
}

bool choose_player(const fs::path& data, int number, std::string& error) {
    if (!exists(data, number)) {
        error = "there is no player " + std::to_string(number);
        return false;
    }
    return chosen_player(data) == number || write(chosen_file(data), std::to_string(number) + "\n", error);
}

bool name_player(const fs::path& data, int number, std::string_view name, std::string& error) {
    if (!exists(data, number)) {
        error = "there is no player " + std::to_string(number);
        return false;
    }
    return write(own_folder(data, number) / "name.txt", tidy(name) + "\n", error);
}

std::optional<int> add_player(const fs::path& data, std::string& error, int copy_of) {
    error.clear();
    const auto fail = [&](const std::string& why) {
        error = why;
        return std::nullopt;
    };
    if (copy_of && !exists(data, copy_of)) return fail("there is no player " + std::to_string(copy_of));
    int number = 2;
    while (number <= kMostPlayers && exists(data, number)) ++number;
    if (number > kMostPlayers) return fail("there are " + std::to_string(kMostPlayers) + " players already");
    std::error_code ec;
    fs::create_directories(players_folder(data), ec);
    if (ec) return fail(ec.message());
    // Made whole beside the others, then given its number: one cut short is no player.
    const fs::path incoming = players_folder(data) / "new.tmp";
    if (!detail::remove_folder(incoming, error)) return std::nullopt;
    const auto drop = [&] {
        std::string ignored;
        detail::remove_folder(incoming, ignored);
    };
    fs::create_directories(incoming, ec);
    if (ec) return fail(ec.message());
    // The first start's offer of a save from an emulator is the first player's.
    if (!write(incoming / "save-import.txt", "A player added in the settings: not asked for a save from an emulator.\n", error)) {
        drop();
        return std::nullopt;
    }
    if (copy_of) {
        const fs::path source = committed_folder(player_folder(data, copy_of));
        if (fs::is_regular_file(source / kSaveFile, ec) &&
            detail::copy_tree(source, incoming / "save", true, error) != detail::Copied::ok) {
            drop();
            return std::nullopt;
        }
    }
    if (!detail::move_folder(incoming, own_folder(data, number), error)) {
        drop();
        return std::nullopt;
    }
    return number;
}

bool remove_player(const fs::path& data, int number, std::string& error) {
    if (number <= 1 || !exists(data, number)) {
        error = number == 1 ? "the first player stays" : "there is no player " + std::to_string(number);
        return false;
    }
    const bool selected = chosen_player(data) == number;
    const fs::path profile = own_folder(data, number);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string base = "removed-" + std::to_string(number) + "-" + std::to_string(now);
    fs::path kept = players_folder(data) / base;
    std::error_code ec;
    for (int again = 2; fs::exists(fs::symlink_status(kept, ec)); ++again) kept = players_folder(data) / (base + "-" + std::to_string(again));
    // Clear the selection before freeing a slot that a new player may later reuse. If the folder could not move,
    // put the selection back while the original profile is still there.
    if (selected && !choose_player(data, 1, error)) return false;
    if (detail::move_folder(profile, kept, error)) return true;
    std::string selection_error;
    if (selected && !choose_player(data, number, selection_error))
        error += " (could not restore the selected player: " + selection_error + ")";
    return false;
}

}  // namespace nx::save
