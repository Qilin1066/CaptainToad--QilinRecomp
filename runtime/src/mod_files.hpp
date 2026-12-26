#pragma once
// The player's own replacements for files of the game's RomFS: <data folder>/mods/<name>/romfs/... (or the files right
// in <name>), or as a download for the console's custom firmwares packs them: <name>/<title id>/romfs or
// <name>/atmosphere/contents/<title id>/romfs, a folder more around it or not. Looked through once when the game mounts its RomFS;
// where a mod has a file of that path, it is opened instead. The game's own files are never changed. The add-on
// content's files are replaced from a folder of its own title id (01009BF0072D5001, ...) in the same places.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "qilin/path.hpp"

namespace nx::fs_guest {

constexpr char small_letter(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
inline bool same_name(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) { return small_letter(x) == small_letter(y); });
}
// Names in the order of their letters, capitals or not: "objectdata/player.szs" is the game's ObjectData/Player.szs on
// Linux and a phone too, as it is on Windows. (No two of the game's names differ only so.)
struct NameLess {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const {
        return std::ranges::lexicographical_compare(a, b, [](char x, char y) {
            return static_cast<unsigned char>(small_letter(x)) < static_cast<unsigned char>(small_letter(y));
        });
    }
};

// What systems and archivers leave between a player's files and the game must not see: .DS_Store, "._Player.szs" (a
// Mac's, one beside each file on a stick or a card), Thumbs.db, ... None of the game's names begins with a dot.
inline bool litter(std::string_view name) {
    return name.starts_with('.') || same_name(name, "__MACOSX") || same_name(name, "Thumbs.db") || same_name(name, "desktop.ini");
}

struct ModFiles {
    struct Entry {
        std::filesystem::path path;
        bool directory = false;
    };
    // By the path inside the RomFS ("ObjectData/Player.szs"), folders too. In order: a folder's contents follow it.
    std::map<std::string, Entry, NameLess> entries;
    // The mods found, in the order they are laid over each other (the last one wins).
    struct Mod {
        std::string name;
        size_t files = 0;
        size_t replacing = 0;  // of these, in place of a file the game has (none: laid out wrongly, or for another game)
        bool code = false;     // it changes the game's program too (exefs), which can't be done here
        std::vector<std::string> shares{};  // the other mods that have one of its files too
        bool operator==(const Mod&) const = default;
    };
    std::vector<Mod> mods;
    // Archives lying in the mods folder as they were downloaded: they do nothing until they are unpacked.
    std::vector<std::string> packed;

    // What a mod has at `inside`, or null.
    const Entry* find(std::string_view inside) const {
        const auto it = entries.find(inside);
        return it == entries.end() ? nullptr : &it->second;
    }
    // `fn(name, entry)` for all that is right in the folder `inside` ("" the RomFS itself).
    template <class Fn>
    void each_in(std::string_view inside, Fn&& fn) const {
        const std::string prefix = inside.empty() ? std::string{} : std::string(inside) + "/";
        for (auto it = entries.lower_bound(prefix);
             it != entries.end() && same_name(std::string_view(it->first).substr(0, prefix.size()), prefix); ++it)
            if (const std::string_view name = std::string_view(it->first).substr(prefix.size());
                !name.empty() && name.find('/') == name.npos)
                fn(name, it->second);
    }
};

// The names in the game's folders, each folder listed once: a mod's files are looked for in them whatever their
// capitals, without asking the disk for each.
class GameNames {
public:
    explicit GameNames(std::filesystem::path root) : root_(std::move(root)) {}
    bool has(std::string_view inside) {
        if (root_.empty()) return false;
        const size_t slash = inside.rfind('/');
        const std::string_view folder = slash == inside.npos ? std::string_view{} : inside.substr(0, slash);
        const std::string_view name = slash == inside.npos ? inside : inside.substr(slash + 1);
        return names(folder).contains(name);
    }

private:
    const std::set<std::string, NameLess>& names(std::string_view folder) {
        if (const auto at = folders_.find(folder); at != folders_.end()) return at->second;
        std::set<std::string, NameLess> found;
        if (folder.empty() || has(folder)) {
            std::error_code ec;
            std::filesystem::path path = root_;
            if (!folder.empty()) path /= qilin::native_path(as_the_game_writes_it(folder)).make_preferred();  // (after \\?\ a / is no separator)
            for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
                found.insert(qilin::utf8_path(it->path().filename()));
        }
        return folders_.emplace(std::string(folder), std::move(found)).first->second;
    }
    std::string as_the_game_writes_it(std::string_view folder) {
        const size_t slash = folder.rfind('/');
        const std::string_view above = slash == folder.npos ? std::string_view{} : folder.substr(0, slash);
        const auto& all = names(above);
        const auto at = all.find(slash == folder.npos ? folder : folder.substr(slash + 1));
        const std::string name = at == all.end() ? std::string(folder) : *at;
        return above.empty() ? name : as_the_game_writes_it(above) + "/" + name;
    }
    std::filesystem::path root_;
    std::map<std::string, std::set<std::string, NameLess>, NameLess> folders_;
};

inline std::string title_name(uint64_t title) {
    char text[20];
    std::snprintf(text, sizeof text, "%016llX", static_cast<unsigned long long>(title));
    return text;
}
// The folder of a title's own in a download: 16 hexadecimal digits. An add-on's ends in 1001 and up past the game's.
inline bool add_on_folder(std::string_view name) {
    return name.size() == 16 && same_name(name.substr(0, 13), "01009BF0072D5");
}

// A file's own name; empty, which counts as litter: it can't be written in the game's letters (UTF-8), so the game can't
// ask for it. (Thrown on, one such name in a download cost the player every mod.)
inline std::string name_of(const std::filesystem::path& file) {
    try {
        return qilin::utf8_path(file.filename());
    } catch (const std::exception&) {
        return {};
    }
}

// The folder in a mod that stands for the RomFS: a "romfs" in it, however deep a download packs it; else the one that has
// one of the game's own folders in it (an archive's folder within the folder it was unpacked to); else the mod itself.
// `add_on`: the one for that add-on content instead; nothing when the mod has none for it.
inline std::optional<std::filesystem::path> mod_root(const std::filesystem::path& mod, bool& code, GameNames& game, uint64_t add_on = 0) {
    namespace fs = std::filesystem;
    const std::string wanted = add_on ? title_name(add_on) : std::string{};
    std::vector<fs::path> level{mod};
    std::optional<fs::path> holds;
    for (int depth = 0; depth < 5 && !level.empty(); ++depth) {
        std::vector<fs::path> next;
        for (const fs::path& folder : level) {
            std::error_code ec, entry;
            for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
                if (!it->is_directory(entry)) continue;
                const std::string name = name_of(it->path());
                if (name.empty() || litter(name)) continue;
                if (add_on) {
                    if (same_name(name, wanted)) {
                        for (fs::directory_iterator own(it->path(), ec), last; !ec && own != last; own.increment(ec))
                            if (own->is_directory(entry) && same_name(name_of(own->path()), "romfs")) return own->path();
                        return it->path();
                    }
                } else if (add_on_folder(name)) {
                    continue;  // (its files are the add-on's, not the game's)
                }
                if (same_name(name, "exefs") || same_name(name, "exefs_patches")) code = true;
                else next.push_back(it->path());
                if (!holds && !add_on && game.has(name)) holds = folder;
            }
        }
        std::ranges::sort(next);
        if (!add_on)
            for (const fs::path& folder : next)
                if (same_name(name_of(folder), "romfs")) return folder;
        level = std::move(next);
        if (level.size() > 64) break;  // (the game's own folders, not a download's)
    }
    if (add_on) return std::nullopt;
    return holds ? *holds : mod;
}

// The mods in `folder`, by name in the order of their letters. One whose name starts with a dot or ends in ".off" is
// left out: how a player turns one off without deleting it. So are those named in `off` (the settings' mods_off).
// `game`: the game's own RomFS folder, to count what each replaces. `order`: those named come last, in that order.
// `add_on`: what they have for that add-on content (`game` its folder) instead; only the mods that have some.
// No folder: nothing.
inline ModFiles read_mods(const std::filesystem::path& folder, const std::vector<std::string>& off = {},
                          const std::filesystem::path& game = {}, const std::vector<std::string>& order = {}, uint64_t add_on = 0) {
    namespace fs = std::filesystem;
    ModFiles out;
    std::error_code ec;
    std::vector<std::pair<std::string, fs::path>> found;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry;
        std::string name = name_of(it->path());
        if (name.empty() || litter(name)) continue;
        if (!it->is_directory(entry)) {
            const std::string kind = name_of(it->path().extension());
            for (const char* archive : {".zip", ".7z", ".rar"})
                if (same_name(kind, archive)) out.packed.push_back(name);
            continue;
        }
        if (!name.ends_with(".off") && std::ranges::find(off, name) == off.end()) found.emplace_back(std::move(name), it->path());
    }
    std::ranges::sort(out.packed);
    const auto place = [&](const std::string& name) {
        const auto at = std::ranges::find(order, name);
        return at == order.end() ? ptrdiff_t(-1) : at - order.begin();
    };
    std::ranges::sort(found, [&](const auto& a, const auto& b) {
        const auto left = place(a.first), right = place(b.first);
        return left != right ? left < right : a < b;
    });
    GameNames names(game);
    std::map<std::string, std::vector<size_t>, NameLess> owners;  // by file: the mods that have it
    for (auto& [name, folder_of_it] : found) {
        std::error_code entry, walk;
        ModFiles::Mod mod{std::move(name)};
        const std::optional<fs::path> root = mod_root(folder_of_it, mod.code, names, add_on);
        if (!root) continue;
        for (fs::recursive_directory_iterator it(*root, fs::directory_options::skip_permission_denied, walk), end;
             !walk && it != end; it.increment(walk)) {
            const bool directory = it->is_directory(entry);
            const std::string own = name_of(it->path());
            if (own.empty() || litter(own) || (!add_on && directory && add_on_folder(own))) {
                if (directory) it.disable_recursion_pending();
                continue;
            }
            if (directory || !it->is_regular_file(entry)) continue;
            std::string inside = qilin::utf8_path(it->path().lexically_relative(*root));
            std::ranges::replace(inside, '\\', '/');
            ++mod.files;
            mod.replacing += names.has(inside);
            if (found.size() > 1) owners[inside].push_back(out.mods.size());
            // The folders it is in, too (one with nothing in it for the game isn't shown to it).
            fs::path above = it->path().parent_path();
            for (size_t slash = inside.rfind('/'); slash != inside.npos && slash; slash = inside.rfind('/', slash - 1), above = above.parent_path())
                if (!out.entries.try_emplace(inside.substr(0, slash), ModFiles::Entry{above, true}).second) break;
            out.entries.insert_or_assign(std::move(inside), ModFiles::Entry{it->path(), false});
        }
        out.mods.push_back(std::move(mod));
    }
    for (const auto& [file, mods] : owners)
        for (const size_t one : mods)
            for (const size_t other : mods)
                if (auto& shares = out.mods[one].shares; one != other && std::ranges::find(shares, out.mods[other].name) == shares.end())
                    shares.push_back(out.mods[other].name);
    return out;
}

}  // namespace nx::fs_guest
