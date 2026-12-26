// The player's console keys (switch_keys.hpp).
#include "switch_keys.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <system_error>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "switch_fs.hpp"

namespace toad::nsp {

namespace fs = std::filesystem;

namespace {

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::optional<std::vector<uint8_t>> parse_hex(std::string_view text) {
    if (text.empty() || text.size() % 2) return std::nullopt;
    std::vector<uint8_t> out(text.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = hex_digit(text[2 * i]), lo = hex_digit(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<uint8_t>(hi * 16 + lo);
    }
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

// Calls `line(name, value)` for each `name = hex` line of a key file (at
// most 4 MiB: a key file is a few KiB).
template <typename F>
void read_key_file(const fs::path& file, const char* what, F&& line) {
    std::FILE* f = qilin::rt::open_file(file, "rb");
    if (!f) throw Error(std::string("Can't read your ") + what + ".");
    std::string text;
    char buf[4096];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) {
        text.append(buf, n);
        if (text.size() > (size_t(4) << 20)) {
            std::fclose(f);
            throw Error(std::string("Your ") + what + " is too large to be a key file.");
        }
    }
    std::fclose(f);
    if (text.starts_with("\xFF\xFE") || text.starts_with("\xFE\xFF")) {  // Notepad's "Unicode": the plain letters of its UTF-16
        text.erase(0, 2);
        std::erase(text, '\0');
    }
    std::string_view rest(text);
    if (rest.starts_with("\xEF\xBB\xBF")) rest.remove_prefix(3);  // Notepad's "UTF-8 with BOM": not part of the first name
    while (!rest.empty()) {
        const size_t end = rest.find('\n');
        std::string_view l = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
        if (const size_t hash = l.find('#'); hash != std::string_view::npos) l = l.substr(0, hash);
        const size_t eq = l.find('=');
        if (eq == std::string_view::npos) continue;
        std::string name(trim(l.substr(0, eq)));
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        auto value = parse_hex(trim(l.substr(eq + 1)));
        if (name.empty() || !value) continue;
        line(name, std::move(*value));
    }
}

}  // namespace

void KeySet::load_prod(const fs::path& file) {
    read_key_file(file, "prod.keys", [&](const std::string& name, std::vector<uint8_t> value) { named_[name] = std::move(value); });
}

void KeySet::load_title(const fs::path& file) {
    read_key_file(file, "title.keys", [&](const std::string& name, std::vector<uint8_t> value) {
        auto rights = parse_hex(name);
        if (!rights || rights->size() != 16 || value.size() != 16) return;
        RightsId r{};
        Key16 k{};
        std::copy(rights->begin(), rights->end(), r.begin());
        std::copy(value.begin(), value.end(), k.begin());
        titles_[r] = k;
    });
}

void KeySet::set(std::string_view name, std::vector<uint8_t> value) { named_[std::string(name)] = std::move(value); }
void KeySet::set_title(const RightsId& rights, const Key16& key) { titles_[rights] = key; }

bool KeySet::has(std::string_view name) const { return named_.find(name) != named_.end(); }

Key16 KeySet::key16(std::string_view name) const {
    const auto it = named_.find(name);
    if (it == named_.end() || it->second.size() != 16)
        throw Error(std::string(name) + " is not in your prod.keys (or isn't 16 bytes): your keys may be from an older console firmware than this dump needs.");
    Key16 k{};
    std::copy(it->second.begin(), it->second.end(), k.begin());
    return k;
}

Key32 KeySet::key32(std::string_view name) const {
    const auto it = named_.find(name);
    if (it == named_.end() || it->second.size() != 32) throw Error(std::string(name) + " is not in your prod.keys (or isn't 32 bytes).");
    Key32 k{};
    std::copy(it->second.begin(), it->second.end(), k.begin());
    return k;
}

std::optional<Key16> KeySet::title_key(const RightsId& rights) const {
    const auto it = titles_.find(rights);
    if (it == titles_.end()) return std::nullopt;
    return it->second;
}

namespace {

std::optional<fs::path> env_path(const char* name) {
#if defined(_WIN32)
    // The UTF-16 environment: a folder named outside the ANSI code page.
    std::wstring wide(name, name + std::char_traits<char>::length(name));
    const wchar_t* v = _wgetenv(wide.c_str());
    if (!v || !*v) return std::nullopt;
    return fs::path(v);
#else
    const char* v = std::getenv(name);
    if (!v || !*v) return std::nullopt;
    return fs::path(v);
#endif
}

bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

std::optional<fs::path> named_file(const fs::path& folder, std::initializer_list<const char*> names) {
    for (const char* n : names) {
        const fs::path p = folder / n;
        if (is_file(p)) return p;
    }
    return std::nullopt;
}

// A prod.keys file, or a folder holding one, with title.keys beside it.
std::optional<KeyFiles> keys_at(const fs::path& where, std::string phrase) {
    std::error_code ec;
    fs::path folder = where;
    std::optional<fs::path> prod;
    if (is_file(where)) {
        prod = where;
        folder = where.parent_path();
    } else if (fs::is_directory(where, ec)) {
        prod = named_file(where, {"prod.keys", "prod.keys.txt", "keys.txt", "keys.ini"});
    }
    if (!prod) return std::nullopt;
    KeyFiles k;
    k.prod = *prod;
    k.title = named_file(folder, {"title.keys", "title.keys.txt"});
    k.where = std::move(phrase);
    return k;
}

std::vector<std::pair<fs::path, std::string>> standard_folders() {
    std::vector<std::pair<fs::path, std::string>> out;
    const char* emulators[] = {"yuzu", "suyu", "sudachi", "citron", "eden", "torzu"};
#if defined(_WIN32)
    if (auto home = env_path("USERPROFILE")) out.emplace_back(*home / ".switch", "in .switch in your user folder");
    if (auto appdata = env_path("APPDATA")) {
        for (const char* e : emulators) out.emplace_back(*appdata / e / "keys", std::string("in ") + e + "'s keys folder");
        out.emplace_back(*appdata / "Ryujinx" / "system", "in Ryujinx's system folder");
    }
#else
    if (auto home = env_path("HOME")) {
        out.emplace_back(*home / ".switch", "in ~/.switch");
#if defined(__APPLE__)
        const fs::path support = *home / "Library" / "Application Support";
        for (const char* e : emulators) out.emplace_back(support / e / "keys", std::string("in ") + e + "'s keys folder");
        out.emplace_back(support / "Ryujinx" / "system", "in Ryujinx's system folder");
#else
        const fs::path data = env_path("XDG_DATA_HOME").value_or(*home / ".local" / "share");
        const fs::path config = env_path("XDG_CONFIG_HOME").value_or(*home / ".config");
        for (const char* e : emulators) out.emplace_back(data / e / "keys", std::string("in ") + e + "'s keys folder");
        out.emplace_back(config / "Ryujinx" / "system", "in Ryujinx's system folder");
        // The emulators installed as Flatpaks (a Steam Deck's Discover has no others) keep a home of their own.
        const fs::path apps = *home / ".var" / "app";
        out.emplace_back(apps / "org.yuzu_emu.yuzu" / "data" / "yuzu" / "keys", "in yuzu's keys folder");
        for (const char* id : {"org.ryujinx.Ryujinx", "io.github.ryubing.Ryujinx"})
            out.emplace_back(apps / id / "config" / "Ryujinx" / "system", "in Ryujinx's system folder");
#endif
    }
#endif
    return out;
}

}  // namespace

namespace {

std::optional<KeyFiles> find_prod_keys(const fs::path& input_folder, const std::optional<fs::path>& explicit_path) {
    // Named by hand (--keys): those keys or none, never keys found somewhere else instead.
    if (explicit_path) return keys_at(*explicit_path, "where --keys points");
    if (auto env = env_path("QILIN_SWITCH_KEYS"))
        if (auto k = keys_at(*env, "where QILIN_SWITCH_KEYS points")) return k;
    if (!input_folder.empty()) {
        if (auto k = keys_at(input_folder, "in the folder you chose")) return k;
        if (auto k = keys_at(input_folder / "keys", "in the keys folder inside the folder you chose")) return k;
    }
    for (const auto& [folder, phrase] : standard_folders())
        if (auto k = keys_at(folder, phrase)) return k;
    return std::nullopt;
}

}  // namespace

std::optional<KeyFiles> find_keys(const fs::path& input_folder, const std::optional<fs::path>& explicit_path) {
    std::optional<KeyFiles> k = find_prod_keys(input_folder, explicit_path);
    if (!k || k->title) return k;
    // title.keys kept apart from prod.keys (prod.keys in an emulator's folder, title.keys with the NSP files, or one
    // in the folder and the other in its keys folder): looked for in the same places.
    std::vector<fs::path> folders;
    if (!input_folder.empty()) {
        folders.push_back(input_folder);
        folders.push_back(input_folder / "keys");
    }
    for (const auto& entry : standard_folders()) folders.push_back(entry.first);
    for (const fs::path& folder : folders)
        if ((k->title = named_file(folder, {"title.keys", "title.keys.txt"}))) break;
    return k;
}

std::vector<fs::path> key_search_folders(const fs::path& input_folder) {
    std::vector<fs::path> out;
    if (!input_folder.empty()) {
        out.push_back(input_folder);
        out.push_back(input_folder / "keys");
    }
    for (const auto& [folder, phrase] : standard_folders()) out.push_back(folder);
    return out;
}

KeySet load_keys(const KeyFiles& files) {
    KeySet keys;
    keys.load_prod(files.prod);
    if (files.title) keys.load_title(*files.title);
    return keys;
}

}  // namespace toad::nsp
