// Finding the game's save in the Switch emulators' folders and bringing it into this port's data folder
// (import.hpp). The emulators' folders and save layouts searched are adapted from the save import of the
// recompilation named in THIRD-PARTY-NOTICES.md, rewritten here; the save index reading, the save file check and
// the staging are this port's.
#include "nx/save/import.hpp"

#include "nx/save/commit.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/text.hpp"
#include "save_tree.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <tuple>

namespace nx::save {

namespace fs = std::filesystem;

namespace {

std::optional<fs::path> env_path(const char* name) {
    auto path = qilin::rt::environment_path(name);
    if (path.empty()) return std::nullopt;
    return path;
}

std::string utf8(const fs::path& p) { return qilin::utf8_path(p); }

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
    // file_clock to system_clock through "now" on both (clock_cast is not everywhere yet). Every library's file clock
    // begins a whole number of days from 1970: rounded to that, the moment between the two readings, which made a whole
    // minute the one before, and a clock set meanwhile don't count.
    using Clock = std::chrono::system_clock;
    using Seconds = std::chrono::duration<long double>;
    const auto epoch = std::chrono::round<std::chrono::days>(Seconds(Clock::now().time_since_epoch()) -
                                                            Seconds(fs::file_time_type::clock::now().time_since_epoch()));
    const auto seconds = Seconds(epoch) + Seconds(t.time_since_epoch());
    if (seconds <= Seconds(Clock::duration::min()) || seconds >= Seconds(Clock::duration::max())) return {};
    const Clock::time_point sys(std::chrono::duration_cast<Clock::duration>(seconds));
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

std::string_view trim_setting(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

// The NAND folder a yuzu-family emulator's qt-config.ini names (`nand_directory=`), if it moved it.
std::optional<fs::path> configured_nand(const fs::path& ini) {
    if (!is_file(ini)) return std::nullopt;
    std::string text;  // (waited for: the emulator may be writing it just now, and its saves elsewhere weren't found)
    if (!qilin::rt::read_file(ini, text)) return std::nullopt;
    std::istringstream f(std::move(text));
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
        if (first_line) qilin::rt::skip_utf8_bom(line);
        first_line = false;
        const auto equal = line.find('=');
        if (equal == line.npos || !equal_nocase(trim_setting(line.substr(0, equal)), "nand_directory")) continue;
        line = trim_setting(line.substr(equal + 1));
        if (line.empty()) continue;
        if (line.front() == '"' || line.back() == '"') {
            if (line.size() < 2 || line.front() != '"' || line.back() != '"') continue;
            line.remove_prefix(1);
            line.remove_suffix(1);
        }
        if (line.empty() || line.find('\0') != line.npos) continue;
        // Not UTF-8: no path. (Windows converts it to UTF-16 and refuses it: Microsoft's library with a
        // std::system_error, LLVM's libc++ with a std::runtime_error, "locale not supported". Both are
        // runtime_errors; anything else, running out of memory say, isn't a bad setting and goes on.)
        try {
            const auto folder = qilin::native_path(line);
            auto candidate = folder.is_absolute() ? folder : ini.parent_path() / folder;
            candidate.make_preferred();  // (written with /, which is no separator after \\?\)
            if (is_dir(candidate)) return candidate;
        } catch (const std::runtime_error&) {
            continue;
        }
    }
    return std::nullopt;
}

// The home folders of the installed Flatpaks, whatever their names: each has its own data/ and config/.
std::vector<fs::path> flatpaks(const Environment& env) {
    if (env.system != Environment::System::linux_like || env.home.empty()) return {};
    return subfolders(env.home / ".var" / "app");
}

// (emulator, nand folder) for the yuzu family.
std::vector<Root> yuzu_nands(const Environment& env) {
    std::vector<Root> out;
    const auto apps = flatpaks(env);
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
            for (const fs::path& app : apps) {
                if (is_dir(app / "data" / folder)) data.push_back(app / "data" / folder);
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
    for (const fs::path& app : flatpaks(env)) {
        const bool ryubing = utf8(app.filename()).find("ryubing") != std::string::npos;
        for (const char* name : {"Ryujinx", "Ryubing"}) {
            const fs::path folder = app / "config" / name;
            if (is_dir(folder)) out.push_back({ryubing ? "Ryubing" : name, folder});
        }
    }
    return out;
}

Found make_found(std::string emulator, std::string user, const fs::path& folder, bool title_known) {
    Found f;
    f.emulator = std::move(emulator);
    f.user = std::move(user);
    f.folder = qilin::normal_path(folder);
    f.title_known = title_known;
    const fs::path file = folder / kSaveFile;
    std::error_code ec;
    const auto checked = check_save_file(file);
    f.size = checked.stored_size.value_or(0);
    f.modified = fs::last_write_time(file, ec);
    if (ec) f.modified = {};
    f.valid = checked.ok();
    f.issue = checked.issue;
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
    std::string bytes;
    if (!is_file(index) || !qilin::rt::read_file(index, bytes, limit) ||
        bytes.size() < 12 || !bytes.starts_with("IMKV")) return std::nullopt;
    const auto* b = reinterpret_cast<const uint8_t*>(bytes.data());
    const size_t size = bytes.size();
    const uint32_t count = get32(b + 8);
    if (count > (size - 12) / 12) return std::nullopt;
    std::vector<uint64_t> ids;
    size_t at = 12;
    for (uint32_t k = 0; k < count; k++) {
        if (size - at < 12 || std::memcmp(b + at, "IMEN", 4) != 0) return std::nullopt;
        const size_t key_size = get32(b + at + 4), value_size = get32(b + at + 8);
        at += 12;
        if (key_size > size - at || value_size > size - at - key_size) return std::nullopt;
        const uint8_t* key = b + at;
        const uint8_t* value = key + key_size;
        if (key_size >= 0x21 && value_size >= 8 && get64(key) == kTitleId && key[0x20] == 1) ids.push_back(get64(value));
        at += key_size + value_size;
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

// A Ryujinx save folder: <save id>/0 holds what was committed, /1 the working copy.
std::optional<Found> ryujinx_slot(const Root& root, const std::string& user, const fs::path& save, bool title_known) {
    std::optional<Found> damaged;
    for (const char* slot : {"0", "1"}) {
        const fs::path folder = save / slot;
        if (!is_file(folder / kSaveFile)) continue;
        Found candidate = make_found(root.emulator, user, folder, title_known);
        if (candidate.valid) return candidate;
        if (title_known && !damaged) damaged = std::move(candidate);
    }
    return damaged;
}

void search_ryujinx(const Root& root, std::vector<Found>& out) {
    const fs::path saves = root.folder / "bis" / "user" / "save";
    if (!is_dir(saves)) return;
    const auto trimmed = [](std::string id) {
        const size_t nz = id.find_first_not_of('0');
        return nz == std::string::npos ? std::string("0") : id.substr(nz);
    };
    if (const auto ids = ryujinx_save_ids(root.folder)) {
        if (ids->empty()) return;
        for (const fs::path& save : subfolders(saves)) {
            const std::string name = utf8(save.filename());
            if (name.size() != 16) continue;
            uint64_t id = 0;
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), id, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size() ||
                !std::binary_search(ids->begin(), ids->end(), id)) continue;
            if (auto slot = ryujinx_slot(root, "save " + trimmed(name), save, true)) out.push_back(std::move(*slot));
        }
        return;
    }
    // No index: any save with a valid GameData.bin (other games on this engine use the same name).
    for (const fs::path& save : subfolders(saves)) {
        if (auto slot = ryujinx_slot(root, "save " + trimmed(utf8(save.filename())), save, false))
            out.push_back(std::move(*slot));
    }
}

bool empty_dir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec) && fs::directory_iterator(p, ec) == fs::directory_iterator() && !ec;
}

bool prepare_incoming(const Found& from, const fs::path& incoming, std::string& error) {
    std::error_code ec;
    const auto source = fs::weakly_canonical(from.folder, ec);
    if (ec) {
        error = "can't locate the import source " + utf8(from.folder) + ": " + ec.message();
        return false;
    }
    const auto staging = fs::weakly_canonical(incoming, ec);
    if (ec) {
        error = "can't locate the import destination " + utf8(incoming) + ": " + ec.message();
        return false;
    }
    if (qilin::path_within(source, staging) || qilin::path_within(staging, source)) {
        error = "the import source and staging folders overlap";
        return false;
    }
    if (!detail::remove_folder(incoming, error)) return false;
    if (detail::copy_tree(from.folder, incoming, true, error) == detail::Copied::ok) {
        const fs::path copied = incoming / kSaveFile;
        if (!is_file(copied)) error = "the copied save does not contain " + std::string(kSaveFile);
        else if (!valid_save_file(copied)) error = "the copied save is damaged or unreadable";
        else return true;
    }
    fs::remove_all(incoming, ec);
    return false;
}

fs::path staged_folder(const fs::path& data) { return data / "save-import"; }
fs::path previous_staged_folder(const fs::path& data) { return data / "save-import.previous"; }
fs::path asked_file(const fs::path& data) { return data / "save-import.txt"; }

fs::path incoming_staged_folder(const fs::path& data) { return data / "save-import.incoming"; }

// The queued save that is in place already though its folder couldn't be removed: another start would put it over
// everything played since.
fs::path imported_file(const fs::path& data) { return data / "save-import.done"; }

std::string save_mark(const fs::path& folder) {
    std::string bytes;
    if (!qilin::rt::read_file(folder / kSaveFile, bytes, kSaveReadLimit)) return {};
    return std::to_string(bytes.size()) + " " + std::to_string(crc32(bytes.data(), bytes.size()));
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

std::string current_save_time(const fs::path& data) {
    std::error_code ec;
    const auto written = fs::last_write_time(committed_folder(data) / kSaveFile, ec);
    return ec ? std::string{} : time_text(written, "%Y-%m-%d %H:%M");
}

std::string Found::label(const char* (*say)(const char* text)) const {
    const auto word = [&](const char* text) { return std::string(say ? say(text) : text); };
    std::string id = user;
    if (id.size() > 12 && id.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
        id = id.substr(0, 4) + "..." + id.substr(id.size() - 4);
    std::string out = word(emulator.c_str());  // (an emulator's name is the same everywhere; "Local backup" isn't)
    if (!backup_label.empty()) out += " (" + backup_label + ")";
    if (!id.empty()) out += ", " + (user.starts_with("save ") ? id : word("user") + " " + id);
    const std::string when = time_text(modified, "%Y-%m-%d %H:%M");
    if (!when.empty()) out += ", " + when;
    if (!title_known) out += " (" + word("not confirmed to be this game's") + ")";
    else if (!valid) out += " (" + word("damaged?") + ")";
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

std::string_view save_issue_code(SaveIssue issue) {
    switch (issue) {
    case SaveIssue::none: return "valid";
    case SaveIssue::missing: return "missing";
    case SaveIssue::not_file: return "not_file";
    case SaveIssue::unreadable: return "unreadable";
    case SaveIssue::too_large: return "too_large";
    case SaveIssue::short_header: return "short_header";
    case SaveIssue::invalid_size: return "invalid_size";
    case SaveIssue::truncated: return "truncated";
    case SaveIssue::checksum: return "checksum_mismatch";
    }
    return "unreadable";
}

std::string_view save_issue_text(SaveIssue issue) {
    switch (issue) {
    case SaveIssue::none: return "save file is valid";
    case SaveIssue::missing: return "save file is missing";
    case SaveIssue::not_file: return "save path is not a regular file";
    case SaveIssue::unreadable: return "save file could not be read";
    case SaveIssue::too_large: return "save file exceeds the read limit";
    case SaveIssue::short_header: return "save header is incomplete";
    case SaveIssue::invalid_size: return "declared save size is smaller than its header";
    case SaveIssue::truncated: return "declared save data extends beyond the file";
    case SaveIssue::checksum: return "save checksum does not match its declared data";
    }
    return "save file could not be read";
}

static SaveFileCheck inspect_save_bytes(std::string_view bytes) {
    SaveFileCheck check{SaveIssue::none, {}, bytes.size()};
    if (bytes.size() < 12 || bytes.size() > kSaveReadLimit) {
        check.issue = bytes.size() < 12 ? SaveIssue::short_header : SaveIssue::too_large;
        return check;
    }
    const auto* b = reinterpret_cast<const uint8_t*>(bytes.data());
    const uint32_t size = get32(b + 8);
    check.header = SaveInfo{get32(b + 4), size, bytes.size()};
    if (size < 12) check.issue = SaveIssue::invalid_size;
    else if (size > bytes.size()) check.issue = SaveIssue::truncated;
    // The game reads GameData.bin through a buffer of kMaxSaveSize: more declared than that isn't a save of this game,
    // and put in place it would be read past the game's buffer.
    else if (size > kMaxSaveSize) check.issue = SaveIssue::too_large;
    else if (get32(b) != crc32(b + 4, size - 4)) check.issue = SaveIssue::checksum;
    return check;
}

static SaveFileCheck read_save_info(const fs::path& file, std::string& bytes) {
    if (!qilin::rt::valid_file_path(file)) return {SaveIssue::unreadable, {}, {}};
    std::error_code ec;
    const auto status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory) {
        const bool dangling_link = fs::is_symlink(fs::symlink_status(file, ec));
        return {dangling_link ? SaveIssue::unreadable : SaveIssue::missing, {}, {}};
    }
    if (ec) return {SaveIssue::unreadable, {}, {}};
    if (!fs::is_regular_file(status)) return {SaveIssue::not_file, {}, {}};
    const auto size = fs::file_size(file, ec);
    if (ec) return {SaveIssue::unreadable, {}, {}};
    if (size > kSaveReadLimit) return {SaveIssue::too_large, {}, size};
    if (!qilin::rt::read_file(file, bytes, kSaveReadLimit)) return {SaveIssue::unreadable, {}, size};
    return inspect_save_bytes(bytes);
}

SaveFileCheck check_save_file(const fs::path& file) {
    std::string bytes;
    return read_save_info(file, bytes);
}

std::optional<SaveInfo> inspect_save_file(const fs::path& file) {
    const auto check = check_save_file(file);
    return check.ok() ? check.header : std::nullopt;
}

bool valid_save_file(const fs::path& file) { return check_save_file(file).ok(); }

SaveComparison compare_save_files(const fs::path& left, const fs::path& right, size_t range_limit) {
    using ComparisonResult = SaveComparison::Result;
    std::string a, b;
    const auto left_check = read_save_info(left, a);
    if (!left_check.ok()) return {.result = ComparisonResult::bad_left, .invalid_file = left_check};
    const auto right_check = read_save_info(right, b);
    if (!right_check.ok()) return {.result = ComparisonResult::bad_right, .invalid_file = right_check};
    const auto& a_info = left_check.header;
    const auto& b_info = right_check.header;
    SaveComparison result{ComparisonResult::same_file_bytes, 0, *a_info, *b_info};
    if (a == b) return result;
    const std::string_view a_data(a.data() + 4, a_info->data_size - 4);
    const std::string_view b_data(b.data() + 4, b_info->data_size - 4);
    if (a_data == b_data) {
        result.result = ComparisonResult::same_data;
        return result;
    }
    result.result = ComparisonResult::different_data;
    const size_t common = std::min(a_info->data_size, b_info->data_size);
    const size_t last = std::max(a_info->data_size, b_info->data_size);
    size_t range = 0;
    const auto add_range = [&](size_t end) {
        ++result.changed_ranges;
        if (result.ranges.size() < range_limit) result.ranges.push_back({range, end - range});
        range = 0;
    };
    for (size_t at = 4; at < last; ++at) {
        if (at < common && a[at] == b[at]) {
            if (range) add_range(at);
            continue;
        }
        if (!result.changed_bytes) result.first_difference = at;
        if (!range) range = at;
        ++result.changed_bytes;
        if (at < 12) ++result.header_changes;
    }
    if (range) add_range(last);
    return result;
}

std::vector<Found> find_emulator_saves(const Environment& env) {
    std::vector<Found> out;
    const auto scan = [&](const std::vector<Root>& roots, auto search) {
        std::vector<fs::path> visited;
        for (const Root& root : roots) {
            if (!is_dir(root.folder) || std::ranges::any_of(visited, [&](const auto& path) {
                    std::error_code ec;
                    return path == root.folder || fs::equivalent(path, root.folder, ec);
                })) continue;
            visited.push_back(root.folder);
            search(root, out);
        }
    };
    scan(yuzu_nands(env), search_yuzu);
    scan(ryujinx_roots(env), search_ryujinx);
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

static std::pair<std::string, unsigned> backup_order(std::string_view name) {
    name.remove_prefix(sizeof("save-backup-") - 1);
    auto stem = name.substr(0, name.find("--"));
    // Native backup names start with YYYYMMDD-HHMMSS. A numeric suffix after that is the copy number.
    if (stem.size() >= 15 && stem[8] == '-' &&
        std::ranges::all_of(stem.substr(0, 8), [](char c) { return c >= '0' && c <= '9'; }) &&
        std::ranges::all_of(stem.substr(9, 6), [](char c) { return c >= '0' && c <= '9'; })) {
        if (stem.size() == 15) return {std::string(stem), 1};
        if (stem[15] == '-') {
            const auto number = qilin::rt::parse_integer<unsigned>(stem.substr(16));
            if (number) return {std::string(stem.substr(0, 15)), *number};
        }
    }
    return {std::string(stem), 0};
}

// Backups in the order they were made, which their names' times don't tell where the computer's clock was set back (or
// was ahead, or an hour came twice in autumn): a copy made when a "later" one is there already is numbered from kSequence
// on, past every other so numbered, and those come after all the rest.
constexpr unsigned kSequence = 1000;
using BackupOrder = std::tuple<unsigned, std::string, unsigned>;
static BackupOrder made_order(const std::string& name, const std::string& folder_time) {
    auto [time, number] = backup_order(name);
    if (!number) time = folder_time;  // (renamed by hand)
    return {number >= kSequence ? number : 0, std::move(time), number};
}
static BackupOrder made_order(const fs::path& backup) {
    std::error_code ec;
    const auto time = fs::last_write_time(backup, ec);
    return made_order(utf8(backup.filename()), ec ? std::string{} : time_text(time, "%Y%m%d-%H%M%S"));
}

// The next backup's folder, not made yet; empty: none can be, with `error`.
fs::path detail::next_backup(const fs::path& data, std::string& error, std::string_view label) {
    std::error_code ec;
    const fs::path base = data / ("save-backup-" + now_text());
    fs::path suffix;
    try {
        if (!label.empty()) suffix = qilin::native_path("--" + std::string(label));
    } catch (const std::runtime_error&) {
        error = "the backup label is not a valid native filename";
        return {};
    }
    // Numbered past every other of the same second, also of another label: the number of one cleared away, given again,
    // would put the new one among the older.
    unsigned n = 1;
    const std::string stem = utf8(base.filename());
    for (fs::directory_iterator it(data, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utf8(it->path().filename());
        if (name.starts_with(stem)) n = std::max(n, backup_order(name).second + 1);
    }
    ec.clear();
    if (const auto there = list_save_backups(data, ec); !ec && !there.empty()) {
        const auto newest = made_order(there.front());
        if (made_order(stem + (n > 1 ? "-" + std::to_string(n) : ""), {}) <= newest)
            n = std::max(n, std::max(kSequence, std::get<0>(newest) + 1));
    }
    ec.clear();
    fs::path backup = base;
    if (n > 1) backup += "-" + std::to_string(n);
    backup += suffix;
    while (fs::exists(fs::symlink_status(backup, ec))) {
        ++n;
        backup = base;
        backup += "-" + std::to_string(n);
        backup += suffix;
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "can't choose a name for the save backup: " + ec.message();
        return {};
    }
    return backup;
}

bool detail::set_aside(const fs::path& data, const fs::path& folder, std::string& error, fs::path* backup) {
    const fs::path to = next_backup(data, error);
    if (to.empty() || !move_folder(folder, to, error)) return false;
    if (backup) *backup = to;
    return true;
}

static fs::path copy_save_to_backup(const fs::path& data, const fs::path& source, std::string& error,
                                   std::string_view label = {}) {
    const fs::path backup = detail::next_backup(data, error, label);
    if (backup.empty()) return {};
    std::error_code ec;
    const fs::path incoming = data / "save-backup.incoming";
    if (!detail::remove_folder(incoming, error)) return {};
    if (detail::copy_tree(source, incoming, true, error) != detail::Copied::ok ||
        !detail::move_folder(incoming, backup, error)) {
        fs::remove_all(incoming, ec);
        return {};
    }
    return backup;
}

static Result backup_save(const fs::path& data, std::string_view label, bool in_use) {
    Result r;
    if (!label.empty() && (label.size() > 64 || label.front() == ' ' || label.back() == ' ' || label.back() == '.' ||
        label.find_first_of("\\/:*?\"<>|") != label.npos ||
        std::ranges::any_of(label, [](unsigned char c) { return c < 0x20 || c == 0x7f; }))) {
        r.message = "the backup label must be at most 64 bytes and use filename-safe text";
        return r;
    }
    if (!in_use && !recover(data, r.message)) return r;
    const auto source = committed_folder(data);
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(source / kSaveFile, ec))) {
        r.message = "no committed save to back up";
        return r;
    }
    r.backup = copy_save_to_backup(data, source, r.message, label);
    r.ok = !r.backup.empty();
    if (r.ok) r.message = "Save backed up to " + utf8(r.backup);
    return r;
}

Result backup_current_save(const fs::path& data, std::string_view label) { return backup_save(data, label, false); }
Result backup_save_in_use(const fs::path& data, std::string_view label) { return backup_save(data, label, true); }

Result export_current_save(const fs::path& data, const fs::path& destination) {
    Result result;
    std::string bytes;
    if (const auto checked = read_save_info(committed_folder(data) / kSaveFile, bytes); !checked.ok()) {
        result.message = "cannot export the committed save (" + std::string(save_issue_text(checked.issue)) + ")";
        return result;
    }
    std::error_code error;
    result.ok = qilin::rt::write_new_file_atomically(destination, bytes, &error);
    if (result.ok) result.message = "Save exported to " + utf8(destination);
    else if (error == std::errc::file_exists) result.message = "the export already exists at " + utf8(destination);
    else result.message = "could not export the save to " + utf8(destination) + " (" + error.message() + ")";
    return result;
}

// Newest first, by their names (made_order): the folders' own times are those of the last copy of the data folder (to
// another computer, out of a backup), and the oldest copy could then count as the newest and the newest be cleared away.
std::vector<fs::path> list_save_backups(const fs::path& data, std::error_code& error) {
    std::vector<std::tuple<BackupOrder, fs::file_time_type, fs::path>> ordered;
    for (fs::directory_iterator it(data, error), end; !error && it != end; it.increment(error)) {
        std::error_code entry_error;
        const auto& path = it->path();
        const auto name = utf8(path.filename());
        if (!name.starts_with("save-backup-") || !fs::is_directory(it->symlink_status(entry_error)) ||
            !fs::is_regular_file(fs::symlink_status(path / kSaveFile, entry_error))) continue;
        auto time = fs::last_write_time(path, entry_error);
        if (entry_error) time = fs::file_time_type::min();
        ordered.emplace_back(made_order(path), time, path);
    }
    std::ranges::sort(ordered, std::ranges::greater{});
    std::vector<fs::path> backups;
    backups.reserve(ordered.size());
    for (auto& entry : ordered) backups.push_back(std::move(std::get<2>(entry)));
    return backups;
}

std::vector<Found> find_save_backups(const fs::path& data, std::error_code& error) {
    const auto paths = list_save_backups(data, error);
    std::vector<Found> backups;
    backups.reserve(paths.size());
    for (const auto& path : paths) {
        const auto name = utf8(path.filename());
        const auto suffix = name.find("--");
        auto backup = make_found("Local backup", {}, path, true);
        if (suffix != name.npos) backup.backup_label = name.substr(suffix + 2);
        backups.push_back(std::move(backup));
    }
    return backups;
}

Result keep_start_backup(const fs::path& data, size_t keep, size_t older_days) {
    constexpr std::string_view label = "auto";
    Result r;
    r.ok = true;
    if (!valid_save_file(save_folder(data) / kSaveFile)) return r;
    std::error_code error;
    const auto before = list_save_backups(data, error);
    if (error) return {false, "could not list the save backups: " + error.message(), {}};
    if (!before.empty() && detail::equal_trees(before.front(), save_folder(data))) return r;
    r = backup_current_save(data, label);
    if (!r.ok) return r;
    // The newest ones, and the last of each of the days before: ten starts in one evening don't push out the copy of
    // last week that has what was lost since.
    size_t kept = 0;
    std::vector<std::string> days;
    for (const fs::path& backup : list_save_backups(data, error)) {
        const std::string name = utf8(backup.filename());
        const size_t suffix = name.find("--");
        if (suffix == name.npos || std::string_view(name).substr(suffix + 2) != label) continue;
        const std::string day = backup_order(name).first.substr(0, 8);
        const bool new_day = std::ranges::find(days, day) == days.end();
        if (++kept <= keep) {
            if (new_day) days.push_back(day);
            continue;
        }
        if (new_day && older_days) {
            days.push_back(day), --older_days;
            continue;
        }
        if (backup == r.backup) continue;  // (the computer's clock set back: the copy just made isn't the oldest)
        std::string ignored;
        detail::remove_folder(backup, ignored);
    }
    return r;
}

// The committed save is there but broken (a failing disk, a power cut, a half-synced folder): the game would start from
// nothing and save over it. The newest whole backup takes its place; the broken one is kept as a backup itself.
static std::optional<Result> restore_damaged(const fs::path& data) {
    if (!unread(data).apart.empty()) return std::nullopt;  // (the save is another folder, and whole)
    const fs::path committed = save_folder(data);
    const auto checked = check_save_file(committed / kSaveFile);
    // The save a commit had just replaced when the computer went down is newer than any backup (recover leaves it). With
    // it there, a save that is missing was lost, not removed by the player.
    const bool before = valid_save_file(data / "save.old" / kSaveFile);
    if (checked.issue != SaveIssue::short_header && checked.issue != SaveIssue::invalid_size &&
        checked.issue != SaveIssue::truncated && checked.issue != SaveIssue::checksum &&
        !(before && checked.issue == SaveIssue::missing)) return std::nullopt;
    // A file as long as the game's own whose header declares less: the game reads it without looking at the checksum
    // (al::SaveDataSequenceRead), so to the player it is a good save (one another program wrote). It stays.
    if (checked.header && checked.header->stored_size >= kMaxSaveSize && checked.header->data_size >= 4 &&
        checked.header->data_size < kMaxSaveSize) return std::nullopt;
    if (before) {  // (put in place by renaming alone: a full disk doesn't stop it)
        Result r;
        r.ok = (empty_dir(committed) ? detail::remove_folder(committed, r.message) : detail::set_aside(data, committed, r.message, &r.backup)) &&
               recover(data, r.message);
        tell(r.ok ? Trouble::restored : Trouble::not_restored);
        r.message = "the save was damaged (" + std::string(save_issue_text(checked.issue)) + "): " +
                    (r.ok ? "the one before is in its place" : r.message);
        return r;
    }
    std::error_code error;
    for (const Found& backup : find_save_backups(data, error)) {
        if (!backup.valid) continue;
        Result r = import_save(backup, data);
        tell(r.ok ? Trouble::restored : Trouble::not_restored);
        r.message = "the save was damaged (" + std::string(save_issue_text(checked.issue)) + "): " + r.message;
        return r;
    }
    return std::nullopt;
}

Result import_save(const Found& from, const fs::path& data) {
    Result r;
    if (!is_file(from.folder / kSaveFile)) {
        r.message = "no " + std::string(kSaveFile) + " in " + utf8(from.folder);
        return r;
    }
    std::error_code ec;
    const fs::path target = save_folder(data), incoming = data / "save.incoming";
    if (!prepare_incoming(from, incoming, r.message)) return r;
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
        r.backup = copy_save_to_backup(data, target, r.message);
        if (r.backup.empty()) {
            fs::remove_all(incoming, ec);
            return r;
        }
    }
    forget_apart(data);  // (it stays among the backups, and doesn't come back over this one)
    r.ok = detail::publish_prepared(data, incoming, r.message);
    if (!r.ok) return r;
    if (r.message.empty()) r.message = "brought in the save from " + from.label();
    if (!r.backup.empty()) r.message += "; the one before is in " + utf8(r.backup);
    return r;
}

static Result enqueue_prepared_save(const fs::path& data, const fs::path& incoming, std::string_view label) {
    Result r;
    std::error_code ec;
    const fs::path staged = staged_folder(data);
    const fs::path previous = previous_staged_folder(data);
    const bool had_staged = fs::exists(staged, ec);
    if (ec) {
        r.message = "can't inspect the queued save import: " + ec.message();
        fs::remove_all(incoming, ec);
        return r;
    }
    if (had_staged && !valid_save_file(staged / kSaveFile) && !valid_save_file(previous / kSaveFile)) {
        // Nothing usable is queued (a copy cut short, a failing disk): the new choice simply takes its place. It was
        // refused, though the start's message says to choose a new save.
        if (!detail::remove_folder(staged, r.message)) {
            fs::remove_all(incoming, ec);
            return r;
        }
    } else if (had_staged) {
        if (!valid_save_file(staged / kSaveFile)) {
            r.message = "the queued save import is damaged or incomplete";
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
    fs::remove(imported_file(data), ec);  // (chosen anew: it counts, whichever it is)
    r.ok = true;
    r.message = "the save from " + std::string(label) + " takes the place of this one at the next start";
    return r;
}

Result stage_import(const Found& from, const fs::path& data) {
    Result r;
    if (!is_file(from.folder / kSaveFile)) {
        r.message = "no " + std::string(kSaveFile) + " in " + utf8(from.folder);
        return r;
    }
    const fs::path incoming = incoming_staged_folder(data);
    if (!prepare_incoming(from, incoming, r.message)) return r;
    return enqueue_prepared_save(data, incoming, from.label());
}

Result stage_save_file(const fs::path& file, const fs::path& data) {
    if (!is_file(file)) return {false, "no readable save file at " + utf8(file), {}};
    std::error_code ec;
    const auto source = fs::canonical(file, ec);
    if (ec) return {false, "can't locate the selected save file: " + ec.message(), {}};
    const auto incoming = fs::weakly_canonical(incoming_staged_folder(data), ec);
    if (ec) return {false, "can't locate the import destination: " + ec.message(), {}};
    if (qilin::path_within(incoming, source))
        return {false, "the selected file is inside the import staging folder", {}};
    std::string bytes;
    if (!qilin::rt::read_file(file, bytes, kSaveReadLimit))  // (not `source`: resolved, a deep folder has lost what lets Windows open it)
        return {false, "can't read the complete save file at " + utf8(file), {}};
    return stage_save_contents(bytes, utf8(file.filename()), data);
}

Result stage_save_contents(std::string_view bytes, std::string_view label, const fs::path& data) {
    if (const auto checked = inspect_save_bytes(bytes); !checked.ok())
        return {false, "cannot queue the selected save (" + std::string(save_issue_text(checked.issue)) + ")", {}};
    Result r;
    const fs::path incoming = incoming_staged_folder(data);
    if (!detail::remove_folder(incoming, r.message)) return r;
    std::error_code ec;
    fs::create_directories(incoming, ec);
    if (ec || !qilin::rt::write_file_atomically(incoming / kSaveFile, bytes, &ec)) {
        r.message = "can't stage the selected save: " + ec.message();
        fs::remove_all(incoming, ec);
        return r;
    }
    return enqueue_prepared_save(data, incoming, label);
}

ImportQueueInfo inspect_import_queue(const fs::path& data) {
    ImportQueueInfo info;
    const std::array folders{staged_folder(data), previous_staged_folder(data), incoming_staged_folder(data)};
    for (size_t i = 0; i < folders.size(); ++i) {
        auto& candidate = info.candidates[i];
        candidate.folder = folders[i];
        std::error_code ec;
        const auto status = fs::symlink_status(candidate.folder, ec);
        if (ec == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found) continue;
        if (info.state == ImportQueue::empty) info.state = ImportQueue::incomplete;
        if (ec) candidate.entry = ImportEntry::unreadable;
        else if (fs::is_symlink(status)) candidate.entry = ImportEntry::redirected;
        else if (!fs::is_directory(status)) candidate.entry = ImportEntry::obstructed;
        else {
            candidate.entry = ImportEntry::directory;
            const auto file = candidate.folder / kSaveFile;
            if (fs::is_symlink(fs::symlink_status(file, ec)))
                candidate.save = SaveFileCheck{SaveIssue::unreadable, {}, {}};
            else
                candidate.save = check_save_file(file);
            if (i < 2 && info.selected.empty() && candidate.save->ok()) {
                info.selected = candidate.folder;
                info.state = ImportQueue::ready;
            }
        }
    }
    return info;
}

ImportQueue import_queue(const fs::path& data) { return inspect_import_queue(data).state; }

bool import_staged(const fs::path& data) { return import_queue(data) == ImportQueue::ready; }

void cancel_staged(const fs::path& data) {
    std::string ignored;
    cancel_staged(data, ignored);
}

bool cancel_staged(const fs::path& data, std::string& error) {
    error.clear();
    return detail::remove_folder(previous_staged_folder(data), error) &&
           detail::remove_folder(staged_folder(data), error) &&
           detail::remove_folder(incoming_staged_folder(data), error);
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
    // The last save of the run before, which its disk had no room for.
    if (std::string error; !keep_due(data, error)) std::fprintf(stderr, "save: the last one still can't be kept: %s\n", error.c_str());
    // A commit cut short by a crash: finished or dropped (commit.hpp) before anything looks for the save.
    if (std::string error; !recover(data, error)) {
        r.ok = false;
        r.message = error;
        return r;
    }
    // Only the unfinished copy of a choice (the game was closed or fell while it was made): nothing was queued yet, so
    // it is dropped. Every start said the queue was incomplete, and offered no emulator's save, until it was cleared.
    if (const auto left = inspect_import_queue(data); left.state == ImportQueue::incomplete &&
        left.candidates[0].entry == ImportEntry::missing && left.candidates[1].entry == ImportEntry::missing) {
        std::string ignored;
        detail::remove_folder(incoming_staged_folder(data), ignored);
    }
    auto pending = inspect_import_queue(data);
    if (std::string done; pending.state == ImportQueue::ready && qilin::rt::read_file(imported_file(data), done, 64) &&
                          !done.empty() && done == save_mark(pending.selected)) {
        std::string error;
        if (cancel_staged(data, error)) fs::remove(imported_file(data), ec);
        else std::fprintf(stderr, "save: the import already in place still can't be cleared: %s\n", error.c_str());
        pending = {};
    }
    if (pending.state == ImportQueue::incomplete) {
        const std::string incomplete = "The queued import is incomplete. Open Settings > Console to clear it or choose a new save.";
        if (auto restored = restore_damaged(data)) {  // (told of first; the queue is still there at the next start)
            r = *restored;
            r.message += ". " + incomplete;
        } else {
            tell(Trouble::not_imported);
            r.message = incomplete;
        }
        r.ok = false;
        return r;
    }
    if (pending.state == ImportQueue::ready) {
        Found staged;
        staged.emulator = "the queued import";
        staged.folder = pending.selected;
        staged.valid = true;  // (ready: it was read and is whole)
        staged.modified = fs::last_write_time(staged.folder / kSaveFile, ec);
        if (ec) staged.modified = {};
        const std::string mark = save_mark(staged.folder);
        r = import_save(staged, data);
        if (!r.ok) tell(Trouble::not_imported);
        std::string cleanup_error;
        if (r.ok && !cancel_staged(data, cleanup_error)) {
            r.message += "; couldn't clear the import queue: " + cleanup_error;
            if (!qilin::rt::write_file_atomically(imported_file(data), mark, &ec)) r.message += "; couldn't note it as done: " + ec.message();
        }
        return r;
    }
    if (auto restored = restore_damaged(data)) return *restored;
    if (has_save(data) || is_file(asked_file(data))) return r;
    if (const char* v = std::getenv("TOAD_IMPORT_SAVE"); v && std::string_view(v) == "0") return r;
    std::vector<Found> found = find_emulator_saves(env);
    std::erase_if(found, [](const Found& f) { return !f.title_known || !f.valid; });
    if (found.empty() || !choose) return r;
    const std::optional<size_t> pick = choose(found);
    // Nobody was asked: the next start asks (recording "no" here turned the offer off for good unanswered).
    if (pick == kNotAsked || (pick && *pick >= found.size())) {
        r.message = std::to_string(found.size()) + " emulator save(s) found; not asked this time";
        return r;
    }
    const bool accepted = pick.has_value();
    if (accepted) {
        r = import_save(found[*pick], data);
        if (!r.ok) return r;
    } else {
        r.message = std::to_string(found.size()) + " emulator save(s) found; none brought in";
    }
    fs::create_directories(data, ec);
    const std::string asked = "Asked at the first start whether to bring in a save from an emulator (" + now_text() + "): " +
        (accepted ? "yes" : "no") + ". Use \"Import save\" in settings to select a save later.\n";
    if (ec || !qilin::rt::write_file_atomically(asked_file(data), asked, &ec)) {
        r.message += "; can't record the import answer: " + ec.message();
    }
    return r;
}

}  // namespace nx::save
