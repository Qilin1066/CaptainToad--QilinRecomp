#pragma once
// The player's console keys: prod.keys (named keys) and title.keys (rights
// ID = title key), read from where the player keeps them each time a
// command runs. They live only in this process's memory: nothing here
// prints, logs or writes a key, and errors name a key by its name only.
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace toad::nsp {

using Key16 = std::array<uint8_t, 16>;
using Key32 = std::array<uint8_t, 32>;
using RightsId = std::array<uint8_t, 16>;

class KeySet {
public:
    // Reads `name = hex` lines (`#` comments, any case, spaces around `=`);
    // a line that isn't one is skipped. Throws nsp::Error when the file
    // can't be read.
    void load_prod(const std::filesystem::path& file);
    void load_title(const std::filesystem::path& file);
    // For the tests: a key from bytes.
    void set(std::string_view name, std::vector<uint8_t> value);
    void set_title(const RightsId& rights, const Key16& key);

    [[nodiscard]] bool has(std::string_view name) const;
    // Throws nsp::Error naming the missing key ("header_key is not in your prod.keys").
    [[nodiscard]] Key16 key16(std::string_view name) const;
    [[nodiscard]] Key32 key32(std::string_view name) const;
    [[nodiscard]] std::optional<Key16> title_key(const RightsId& rights) const;
    [[nodiscard]] bool empty() const { return named_.empty(); }

private:
    std::map<std::string, std::vector<uint8_t>, std::less<>> named_;
    std::map<RightsId, Key16> titles_;
};

// Where the player's keys are: prod.keys (required) and title.keys (optional).
struct KeyFiles {
    std::filesystem::path prod;
    std::optional<std::filesystem::path> title;
    std::string where;  // a phrase for messages: "in the folder you chose", "in ~/.switch"
};

// The places looked in, in order (the first holding prod.keys wins):
//   1. `explicit_path` (--keys): a prod.keys file or a folder holding one; given, it is the only place looked in;
//   2. $QILIN_SWITCH_KEYS: the same;
//   3. the input folder itself, and its `keys` subfolder;
//   4. ~/.switch (the usual place for the dumping tools);
//   5. the emulators' key folders, where a player may already keep them.
// A key file may also be named keys.txt or prod.keys.txt (Windows hides
// extensions); title.keys likewise, beside prod.keys or else in the places 3 to 5.
std::optional<KeyFiles> find_keys(const std::filesystem::path& input_folder, const std::optional<std::filesystem::path>& explicit_path);
// The folders searched, for the message when none holds prod.keys.
std::vector<std::filesystem::path> key_search_folders(const std::filesystem::path& input_folder);
// Loads what find_keys found.
KeySet load_keys(const KeyFiles& files);

}  // namespace toad::nsp
