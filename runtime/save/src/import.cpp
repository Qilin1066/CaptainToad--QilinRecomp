// Finding the game's save in the Switch emulators' folders and bringing it into this port's data folder
// (import.hpp). The emulators' folders and save layouts searched are adapted from the save import of the
// recompilation named in THIRD-PARTY-NOTICES.md, rewritten here; the save index reading, the save file check and
// the staging are this port's.
#include "nx/save/import.hpp"

#include "nx/save/commit.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "save_tree.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace nx::save {

namespace fs = std::filesystem;

namespace {

std::optional<fs::path> env_path(const char* name) {
    auto path = qilin::rt::environment_path(name);
    if (path.empty()) return std::nullopt;
    return path;
}

std::string utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return {s.begin(), s.end()};
}

bool is_dir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

std::vector<fs::path> subfolders(const fs::path& p) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (it->is_directory(dec) && !dec) out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool equal_nocase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t k = 0; k < a.size(); k++) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
        if (lower(a[k]) != lower(b[k])) return false;
    }
    return true;
}

std::string hex16(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::vector<uint8_t> read_all(const fs::path& p, size_t limit) {
    std::ifstream f(p, std::ios::binary);
    std::vector<uint8_t> out;
    if (!f) return out;
    out.resize(limit + 1);
    f.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()));
    if (f.bad() || (f.fail() && !f.eof())) return {};
    out.resize(size_t(f.gcount()));
    return out;
}

uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t get64(const uint8_t* p) { return uint64_t(get32(p)) | uint64_t(get32(p + 4)) << 32; }

// False for a time the C library can't convert (before 1970 on Windows): strftime must not see the zeroed tm,
// which the Windows C library refuses by ending the program.
bool local_tm(std::time_t t, std::tm& tm) {
#if defined(_WIN32)
    return localtime_s(&tm, &t) == 0;
#else
    return localtime_r(&t, &tm) != nullptr;
#endif
}

// Empty for an unknown time (file_time_type{}, whose epoch differs by library: 1601 with Microsoft's) or one the C
// library can't convert.
std::string time_text(fs::file_time_type t, const char* format) {
    if (t == fs::file_time_type{}) return {};
    // file_clock to system_clock through "now" on both (clock_cast is not everywhere yet).
    const auto sys = std::chrono::system_clock::now() +
                     std::chrono::duration_cast<std::chrono::system_clock::duration>(t - fs::file_time_type::clock::now());
    std::tm tm{};
    if (!local_tm(std::chrono::system_clock::to_time_t(sys), tm)) return {};
    char buf[64];
    return std::strftime(buf, sizeof buf, format, &tm) ? std::string(buf) : std::string();
}

std::string now_text() {
    std::tm tm{};
    if (!local_tm(std::time(nullptr), tm)) return "0";
    char buf[32];
    return std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tm) ? std::string(buf) : std::string("0");
}

// ---- where the emulators keep their saves ----------------------------------------------------------------------

struct Root {
    std::string emulator;
    fs::path folder;  // the emulator's data folder (yuzu family: the one holding nand/, Ryujinx: the one holding bis/)
};

struct YuzuFamily {
    const char* name;
    const char* folder;
};
constexpr std::array<YuzuFamily, 6> kYuzuFamily = {{
    {"Citron", "citron"}, {"Eden", "eden"}, {"Yuzu", "yuzu"}, {"Suyu", "suyu"}, {"Sudachi", "sudachi"},
    {"Torzu", "torzu"},
}};

// The NAND folder a yuzu-family emulator's qt-config.ini names (`nand_directory=`), if it moved it.
std::optional<fs::path> configured_nand(const fs::path& ini) {
    std::ifstream f(ini);
    if (!f) return std::nullopt;
    std::string buffer(64u << 10, '\0');
    bool first_line = true;
    while (f) {
        f.getline(buffer.data(), std::streamsize(buffer.size()));
        if (f.bad() || (f.eof() && f.gcount() == 0)) break;
        if (f.fail()) {
            // Continue looking for the path after an oversized setting.
            first_line = false;
            f.clear();
            f.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
            continue;
        }
        std::string_view line(buffer.data(), size_t(f.gcount()) - (f.eof() ? 0u : 1u));
        if (first_line && line.starts_with("\xEF\xBB\xBF")) line.remove_prefix(3);
        first_line = false;
        if (line.ends_with('\r')) line.remove_suffix(1);
        static constexpr std::string_view key = "nand_directory=";
        if (!line.starts_with(key)) continue;
        line.remove_prefix(key.size());
        if (line.size() >= 2 && line.front() == '"' && line.back() == '"') {
            line.remove_prefix(1);
            line.remove_suffix(1);
        }
        if (line.empty() || line.find('\0') != line.npos) return std::nullopt;
        // Not UTF-8: no path. (Windows converts it to UTF-16 and refuses it: Microsoft's library with a
        // std::system_error, LLVM's libc++ with a std::runtime_error, "locale not supported". Both are
        // runtime_errors; anything else, running out of memory say, isn't a bad setting and goes on.)
        try {
            return fs::path(std::u8string(line.begin(), line.end()));
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// (emulator, nand folder) for the yuzu family.
std::vector<Root> yuzu_nands(const Environment& env) {
    std::vector<Root> out;
    for (const auto& [name, folder] : kYuzuFamily) {
        std::vector<fs::path> data, configs;
        switch (env.system) {
        case Environment::System::windows:
            if (!env.appdata.empty()) {
                data.push_back(env.appdata / folder);
                configs.push_back(env.appdata / folder / "config" / "qt-config.ini");
            }
            break;
        case Environment::System::macos:
            if (!env.home.empty()) {
                const fs::path support = env.home / "Library" / "Application Support" / folder;
                data.push_back(support);
                configs.push_back(support / "config" / "qt-config.ini");
                configs.push_back(env.home / ".config" / folder / "qt-config.ini");
            }
            break;
        case Environment::System::linux_like:
            if (!env.xdg_data.empty()) data.push_back(env.xdg_data / folder);
            if (!env.xdg_config.empty()) configs.push_back(env.xdg_config / folder / "qt-config.ini");
            if (!env.home.empty() && std::string_view(folder) == "yuzu") {  // the flatpak
                const fs::path app = env.home / ".var" / "app" / "org.yuzu_emu.yuzu";
                data.push_back(app / "data" / folder);
                configs.push_back(app / "config" / folder / "qt-config.ini");
            }
            break;
        }
        for (const fs::path& d : data) out.push_back({name, d / "nand"});
        for (const fs::path& c : configs)
            if (auto nand = configured_nand(c)) out.push_back({name, *nand});
    }
    return out;
}

std::vector<Root> ryujinx_roots(const Environment& env) {
    std::vector<Root> out;
    for (const char* name : {"Ryujinx", "Ryubing"}) {
        switch (env.system) {
        case Environment::System::windows:
            if (!env.appdata.empty()) out.push_back({name, env.appdata / name});
            break;
        case Environment::System::macos:
            if (!env.home.empty()) out.push_back({name, env.home / "Library" / "Application Support" / name});
            break;
        case Environment::System::linux_like:
            if (!env.xdg_config.empty()) out.push_back({name, env.xdg_config / name});
            break;
        }
    }
    if (env.system == Environment::System::linux_like && !env.home.empty()) {  // the flatpaks
        out.push_back({"Ryujinx", env.home / ".var" / "app" / "org.ryujinx.Ryujinx" / "config" / "Ryujinx"});
        out.push_back({"Ryubing", env.home / ".var" / "app" / "io.github.ryubing.Ryujinx" / "config" / "Ryujinx"});
    }
    return out;
}

Found make_found(std::string emulator, std::string user, const fs::path& folder, bool title_known) {
    Found f;
    f.emulator = std::move(emulator);
    f.user = std::move(user);
    f.folder = folder.lexically_normal();
    f.title_known = title_known;
    const fs::path file = folder / kSaveFile;
    std::error_code ec;
    f.size = fs::file_size(file, ec);
    if (ec) f.size = 0;
    f.modified = fs::last_write_time(file, ec);
    if (ec) f.modified = {};
    f.valid = valid_save_file(file);
    return f;
}

void search_yuzu(const Root& nand, std::vector<Found>& out) {
    const fs::path users = nand.folder / "user" / "save" / "0000000000000000";
    const std::string title = hex16(kTitleId);
    for (const fs::path& user : subfolders(users)) {
        for (const fs::path& t : subfolders(user)) {
            if (!equal_nocase(utf8(t.filename()), title) || !is_file(t / kSaveFile)) continue;
            out.push_back(make_found(nand.emulator, utf8(user.filename()), t, true));
        }
    }
}

// Ryujinx's save index (LibHac's imkvdb): "IMKV", reserved, entry count; each entry "IMEN", key size, value size,
// the key (SaveDataAttribute: program id +0, user id +8, system save id +0x18, type +0x20 (1: account)), the value
// (SaveDataIndexerValue: save id +0). The save ids of this game's account saves, or nothing if it can't be read.
std::optional<std::vector<uint64_t>> ryujinx_save_ids(const fs::path& root) {
    const fs::path index = root / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc";
    constexpr size_t limit = 16u << 20;
    const std::vector<uint8_t> b = read_all(index, limit);
    if (b.size() < 12 || b.size() > limit || std::memcmp(b.data(), "IMKV", 4) != 0) return std::nullopt;
    const uint32_t count = get32(b.data() + 8);
    std::vector<uint64_t> ids;
    size_t at = 12;
    for (uint32_t k = 0; k < count; k++) {
        if (b.size() - at < 12 || std::memcmp(b.data() + at, "IMEN", 4) != 0) return std::nullopt;
        const size_t key_size = get32(b.data() + at + 4), value_size = get32(b.data() + at + 8);
        at += 12;
        if (key_size > b.size() - at || value_size > b.size() - at - key_size) return std::nullopt;
        const uint8_t* key = b.data() + at;
        const uint8_t* value = key + key_size;
        if (key_size >= 0x21 && value_size >= 8 && get64(key) == kTitleId && key[0x20] == 1) ids.push_back(get64(value));
        at += key_size + value_size;
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

// A Ryujinx save folder: <save id>/0 holds what was committed, /1 the working copy.
std::optional<fs::path> ryujinx_slot(const fs::path& save, bool require_valid = false) {
    for (const char* slot : {"0", "1"}) {
        const fs::path file = save / slot / kSaveFile;
        if (is_file(file) && (!require_valid || valid_save_file(file))) return save / slot;
    }
    return std::nullopt;
}

void search_ryujinx(const Root& root, std::vector<Found>& out) {
    const fs::path saves = root.folder / "bis" / "user" / "save";
    if (!is_dir(saves)) return;
    const auto trimmed = [](std::string id) {
        const size_t nz = id.find_first_not_of('0');
        return nz == std::string::npos ? std::string("0") : id.substr(nz);
    };
    if (const auto ids = ryujinx_save_ids(root.folder)) {
        for (const fs::path& save : subfolders(saves)) {
            const std::string name = utf8(save.filename());
            if (name.size() != 16) continue;
            uint64_t id = 0;
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), id, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size() ||
                !std::binary_search(ids->begin(), ids->end(), id)) continue;
            if (auto slot = ryujinx_slot(save)) out.push_back(make_found(root.emulator, "save " + trimmed(name), *slot, true));
        }
        return;
    }
    // No index: any save with a valid GameData.bin (other games on this engine use the same name).
    for (const fs::path& save : subfolders(saves)) {
        if (auto slot = ryujinx_slot(save, true))
            out.push_back(make_found(root.emulator, "save " + trimmed(utf8(save.filename())), *slot, false));
    }
}

bool contains_path(const fs::path& parent, fs::path child) {
    for (;;) {
        std::error_code ec;
        if (child == parent || fs::equivalent(parent, child, ec)) return true;
        const fs::path up = child.parent_path();
        if (up.empty() || up == child) return false;
        child = up;
    }
}

bool empty_dir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec) && fs::directory_iterator(p, ec) == fs::directory_iterator() && !ec;
}

bool prepare_incoming(const fs::path& from, const fs::path& incoming, std::string& error) {
    std::error_code ec;
    const auto source = fs::weakly_canonical(from, ec);
    if (ec) {
        error = "can't locate the import source " + utf8(from) + ": " + ec.message();
        return false;
    }
    const auto staging = fs::weakly_canonical(incoming, ec);
    if (ec) {
        error = "can't locate the import destination " + utf8(incoming) + ": " + ec.message();
        return false;
    }
    if (contains_path(source, staging) || contains_path(staging, source)) {
        error = "the import source and staging folders overlap";
        return false;
    }
    if (!detail::remove_folder(incoming, error)) return false;
    if (detail::copy_tree(from, incoming, true, error) == detail::Copied::ok) {
        if (is_file(incoming / kSaveFile)) return true;
        error = "the copied save does not contain " + std::string(kSaveFile);
    }
    fs::remove_all(incoming, ec);
    return false;
}

fs::path staged_folder(const fs::path& data) { return data / "save-import"; }
fs::path previous_staged_folder(const fs::path& data) { return data / "save-import.previous"; }
fs::path asked_file(const fs::path& data) { return data / "save-import.txt"; }

fs::path pending_staged_folder(const fs::path& data) {
    const auto staged = staged_folder(data);
    if (is_file(staged / kSaveFile)) return staged;
    const auto previous = previous_staged_folder(data);
    return is_file(previous / kSaveFile) ? previous : fs::path{};
}

}  // namespace

// ---- public ----------------------------------------------------------------------------------------------------

Environment Environment::current() {
    Environment e;
#if defined(_WIN32)
    e.system = System::windows;
    e.appdata = env_path("APPDATA").value_or(fs::path());
    e.home = env_path("USERPROFILE").value_or(fs::path());
#else
#if defined(__APPLE__)
    e.system = System::macos;
#else
    e.system = System::linux_like;
#endif
    e.home = env_path("HOME").value_or(fs::path());
    e.xdg_data = env_path("XDG_DATA_HOME").value_or(e.home.empty() ? fs::path() : e.home / ".local" / "share");
    e.xdg_config = env_path("XDG_CONFIG_HOME").value_or(e.home.empty() ? fs::path() : e.home / ".config");
#endif
    return e;
}

std::string Found::label() const {
    std::string id = user;
    if (id.size() > 12 && id.find(' ') == std::string::npos) id = id.substr(0, 4) + "..." + id.substr(id.size() - 4);
    std::string out = emulator;
    if (!id.empty()) out += ", " + (user.starts_with("save ") ? id : "user " + id);
    const std::string when = time_text(modified, "%Y-%m-%d %H:%M");
    if (!when.empty()) out += ", " + when;
    if (!title_known) out += " (not confirmed to be this game's)";
    else if (!valid) out += " (damaged?)";
    return out;
}

uint32_t crc32(const void* data, size_t size) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

bool valid_save_file(const fs::path& file) {
    const std::vector<uint8_t> b = read_all(file, 1u << 20);
    if (b.size() < 12 || b.size() > (1u << 20)) return false;
    const uint32_t size = get32(b.data() + 8);
    if (size < 12 || size > b.size()) return false;
    return get32(b.data()) == crc32(b.data() + 4, size - 4);
}

std::vector<Found> find_emulator_saves(const Environment& env) {
    std::vector<Found> out;
    for (const Root& nand : yuzu_nands(env)) search_yuzu(nand, out);
    for (const Root& root : ryujinx_roots(env)) search_ryujinx(root, out);
    // The same folder reached twice (a configured NAND folder that is the default one): once.
    std::vector<Found> unique;
    for (Found& f : out) {
        std::error_code ec;
        const bool seen = std::any_of(unique.begin(), unique.end(), [&](const Found& u) {
            return u.folder == f.folder || fs::equivalent(u.folder, f.folder, ec);
        });
        if (!seen) unique.push_back(std::move(f));
    }
    std::stable_sort(unique.begin(), unique.end(), [](const Found& a, const Found& b) {
        if (a.title_known != b.title_known) return a.title_known;
        if (a.valid != b.valid) return a.valid;
        return a.modified > b.modified;
    });
    return unique;
}

fs::path save_folder(const fs::path& data) { return data / "save"; }

bool has_save(const fs::path& data) { return is_file(save_folder(data) / kSaveFile); }

Result import_save(const Found& from, const fs::path& data) {
    Result r;
    if (!is_file(from.folder / kSaveFile)) {
        r.message = "no " + std::string(kSaveFile) + " in " + utf8(from.folder);
        return r;
    }
    std::error_code ec;
    const fs::path target = save_folder(data), incoming = data / "save.incoming";
    if (!prepare_incoming(from.folder, incoming, r.message)) return r;
    if (!recover(data, r.message)) {
        fs::remove_all(incoming, ec);
        return r;
    }
    const bool target_exists = fs::exists(target, ec);
    if (ec) {
        r.message = "can't inspect the save there now: " + ec.message();
        fs::remove_all(incoming, ec);
        return r;
    }
    if (target_exists && detail::equal_trees(incoming, target)) {
        r.ok = detail::remove_folder(incoming, r.message);
        if (r.ok) r.message = "this save from " + from.label() + " is already in place";
        return r;
    }
    if (target_exists && !empty_dir(target)) {
        const std::string stamp = now_text();
        r.backup = data / ("save-backup-" + stamp);
        for (int n = 2; fs::exists(r.backup, ec); n++) r.backup = data / ("save-backup-" + stamp + "-" + std::to_string(n));
        if (ec) {
            r.message = "can't choose a name for the save backup: " + ec.message();
            r.backup.clear();
            fs::remove_all(incoming, ec);
            return r;
        }
        const fs::path backup_tmp = data / "save-backup.incoming";
        if (!detail::remove_folder(backup_tmp, r.message) ||
            detail::copy_tree(target, backup_tmp, true, r.message) != detail::Copied::ok ||
            !detail::move_folder(backup_tmp, r.backup, r.message)) {
            r.backup.clear();
            fs::remove_all(backup_tmp, ec);
            fs::remove_all(incoming, ec);
            return r;
        }
    }
    r.ok = detail::publish_prepared(data, incoming, r.message);
    if (!r.ok) return r;
    if (r.message.empty()) r.message = "brought in the save from " + from.label();
    if (!r.backup.empty()) r.message += "; the one before is in " + utf8(r.backup);
    return r;
}

Result stage_import(const Found& from, const fs::path& data) {
    Result r;
    if (!is_file(from.folder / kSaveFile)) {
        r.message = "no " + std::string(kSaveFile) + " in " + utf8(from.folder);
        return r;
    }
    std::error_code ec;
    const fs::path staged = staged_folder(data), incoming = data / "save-import.incoming";
    if (!prepare_incoming(from.folder, incoming, r.message)) return r;
    const fs::path previous = previous_staged_folder(data);
    const bool had_staged = fs::exists(staged, ec);
    if (ec) {
        r.message = "can't inspect the queued save import: " + ec.message();
        fs::remove_all(incoming, ec);
        return r;
    }
    if (had_staged) {
        if (!is_file(staged / kSaveFile)) {
            r.message = "the queued save import folder has no " + std::string(kSaveFile);
            fs::remove_all(incoming, ec);
            return r;
        }
        if (!detail::remove_folder(previous, r.message) || !detail::move_folder(staged, previous, r.message)) {
            fs::remove_all(incoming, ec);
            return r;
        }
    }
    if (!detail::move_folder(incoming, staged, r.message)) {
        std::string ignored;
        if (had_staged) detail::move_folder(previous, staged, ignored);
        fs::remove_all(incoming, ec);
        return r;
    }
    fs::remove_all(previous, ec);
    r.ok = true;
    r.message = "the save from " + from.label() + " takes the place of this one at the next start";
    return r;
}

bool import_staged(const fs::path& data) { return !pending_staged_folder(data).empty(); }

void cancel_staged(const fs::path& data) {
    std::error_code ec;
    fs::remove_all(previous_staged_folder(data), ec);
    if (!ec) fs::remove_all(staged_folder(data), ec);
}

std::optional<size_t> choose_from_environment(const std::vector<Found>& found) {
    const char* v = std::getenv("TOAD_IMPORT_SAVE");
    if (!v || !*v || found.empty()) return kNotAsked;
    if (std::string_view(v) == "yes") return 0;
    const auto n = qilin::rt::parse_integer<size_t>(v);
    if (n && *n == 0) return std::nullopt;
    if (!n || *n > found.size()) return kNotAsked;
    return *n - 1;
}

Result at_startup(const fs::path& data, const Environment& env, const Chooser& choose) {
    Result r;
    r.ok = true;
    std::error_code ec;
    // A commit cut short by a crash: finished or dropped (commit.hpp) before anything looks for the save.
    if (std::string error; !recover(data, error)) {
        r.ok = false;
        r.message = error;
        return r;
    }
    if (const fs::path folder = pending_staged_folder(data); !folder.empty()) {
        Found staged;
        staged.emulator = "the settings menu's import";
        staged.folder = folder;
        staged.modified = fs::last_write_time(staged.folder / kSaveFile, ec);
        if (ec) staged.modified = {};
        r = import_save(staged, data);
        if (r.ok) cancel_staged(data);
        return r;
    }
    if (has_save(data) || is_file(asked_file(data))) return r;
    if (const char* v = std::getenv("TOAD_IMPORT_SAVE"); v && std::string_view(v) == "0") return r;
    std::vector<Found> found = find_emulator_saves(env);
    std::erase_if(found, [](const Found& f) { return !f.title_known; });
    if (found.empty() || !choose) return r;
    const std::optional<size_t> pick = choose(found);
    // Nobody was asked: the next start asks (recording "no" here turned the offer off for good unanswered).
    if (pick == kNotAsked) {
        r.message = std::to_string(found.size()) + " emulator save(s) found; not asked this time";
        return r;
    }
    const bool accepted = pick && *pick < found.size();
    if (accepted) {
        r = import_save(found[*pick], data);
        if (!r.ok) return r;
    } else {
        r.message = std::to_string(found.size()) + " emulator save(s) found; none brought in";
    }
    fs::create_directories(data, ec);
    const std::string asked = "Asked at the first start whether to bring in a save from an emulator (" + now_text() + "): " +
        (accepted ? "yes" : "no") + ". The settings menu's \"Import save from emulator\" does it at any time.\n";
    if (ec || !qilin::rt::write_file_atomically(asked_file(data), asked, &ec)) {
        r.message += "; can't record the import answer: " + ec.message();
    }
    return r;
}

}  // namespace nx::save
