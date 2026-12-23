// identify and extract (game.hpp).
#include "game.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <system_error>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/layout_text.hpp"
#include "switch_fs.hpp"

namespace toad {

namespace fs = std::filesystem;
using nsp::ContentType;

namespace {

constexpr std::string_view kStampVersion = "toad-extract 1";

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string json_string(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (u < 0x20) {
            static constexpr char kHex[] = "0123456789abcdef";
            out += "\\u00";
            out += kHex[u >> 4];
            out += kHex[u & 15];
        } else {
            out += c;
        }
    }
    return out + "\"";
}

Identity answer(int code, std::string message) {
    Identity i;
    i.code = code;
    i.ok = code == 0;
    i.message = std::move(message);
    return i;
}

bool is_dir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}
bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

// The NSPs in the folder and in the folders inside it (one level: a
// download manager's folder per title), sorted, names starting with a dot
// skipped.
std::vector<fs::path> find_nsps(const fs::path& folder) {
    std::vector<fs::path> out;
    auto scan = [&](const fs::path& dir, bool descend) {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path p = it->path();
            const std::string name = qilin::utf8_path(p.filename());
            if (name.empty() || name.front() == '.') continue;
            std::error_code ec2;
            if (it->is_regular_file(ec2) && lower(qilin::utf8_path(p.extension())) == ".nsp") {
                out.push_back(p);
            } else if (descend && it->is_directory(ec2)) {
                std::error_code ec3;
                for (fs::directory_iterator inner(p, ec3), e2; !ec3 && inner != e2; inner.increment(ec3)) {
                    const fs::path q = inner->path();
                    const std::string qn = qilin::utf8_path(q.filename());
                    std::error_code ec4;
                    if (!qn.empty() && qn.front() != '.' && inner->is_regular_file(ec4) && lower(qilin::utf8_path(q.extension())) == ".nsp")
                        out.push_back(q);
                }
            }
        }
    };
    scan(folder, true);
    std::sort(out.begin(), out.end());
    return out;
}

// An NSO's module ID (its header's build ID), as hex without the zero tail.
std::optional<std::string> nso_build_id(const fs::path& file) {
    std::FILE* f = qilin::rt::open_file(file, "rb");
    if (!f) return std::nullopt;
    uint8_t head[0x60];
    const bool read = std::fread(head, 1, sizeof head, f) == sizeof head;
    std::fclose(f);
    if (!read || std::memcmp(head, "NSO0", 4) != 0) return std::nullopt;
    std::string id = nsp::hex(std::span<const uint8_t>(head + 0x40, 0x20));
    while (id.size() > 40 && id.back() == '0') id.pop_back();
    return id;
}

std::optional<uint64_t> parse_title_id(std::string_view s) {
    if (s.size() != 16) return std::nullopt;
    uint64_t v = 0;
    for (char c : s) {
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0) return std::nullopt;
        v = v * 16 + static_cast<uint64_t>(d);
    }
    return v;
}

bool is_our_aoc(uint64_t title_id) { return (title_id & ~uint64_t(0xFFF)) == kBaseTitleId + 0x1000; }

std::string what_for(std::string_view want) {
    return want.empty() ? std::string() : " This download is for " + std::string(kGameTitle) + " with its 1.3.0 update (v196608).";
}

// An already-extracted build: exefs/ (or the ExeFS files themselves) and romfs/.
Identity identify_extracted_build(const fs::path& input, const fs::path& collection, std::string_view want, GameSource* source) {
    fs::path exefs = input / "exefs";
    if (!is_file(exefs / "main")) exefs = input;
    if (!is_file(exefs / "main")) return answer(2, "");  // not this kind of folder: the caller says what's wanted
    const auto id = nso_build_id(exefs / "main");
    if (!id) return answer(2, "The main file in " + qilin::utf8_path(exefs.filename()) + " isn't an NSO module: is this an extracted ExeFS?");
    Identity i;
    i.title = std::string(kGameTitle);
    i.id = nsp::title_id_text(kBaseTitleId);
    if (*id != kMainBuildId) {
        i.code = 3;
        i.message = "This folder's ExeFS isn't the 1.3.0 update's (its main's build ID is " + id->substr(0, 16) +
                    "...). Extract the ExeFS from the 1.3.0 update (v196608), not from the base game or another update." + what_for(want);
        return i;
    }
    i.version = "1.3.0";
    if (!is_file(exefs / "sdk")) {
        i.code = 3;
        i.message = "This folder's ExeFS has main but not sdk: extract the whole ExeFS of the 1.3.0 update." + what_for(want);
        return i;
    }
    fs::path content = input;
    const fs::path normalized = input.lexically_normal();
    const fs::path named = normalized.has_filename() ? normalized : normalized.parent_path();
    if (!is_dir(content / "romfs") && exefs == input && lower(qilin::utf8_path(named.filename())) == "exefs")
        content = named.parent_path();
    const fs::path romfs = content / "romfs";
    if (!is_dir(romfs)) {
        i.code = 3;
        i.message = "This folder has the 1.3.0 ExeFS but no romfs folder beside it: extract the RomFS of the 1.3.0 update applied over the base game's into romfs." + what_for(want);
        return i;
    }
    std::map<uint64_t, fs::path> aoc;
    const auto scan_aoc = [&](const fs::path& folder) {
        std::vector<fs::path> paths;
        std::error_code ec;
        for (fs::directory_iterator it(folder / "aoc", ec), end; !ec && it != end; it.increment(ec)) {
            if (is_dir(it->path())) paths.push_back(it->path());
        }
        std::sort(paths.begin(), paths.end());
        for (const auto& path : paths) {
            const auto tid = parse_title_id(qilin::utf8_path(path.filename()));
            if (!tid || !is_our_aoc(*tid)) continue;
            const fs::path dir = is_dir(path / "romfs") ? path / "romfs" : path;
            aoc.try_emplace(*tid, dir);
        }
    };
    scan_aoc(content);
    if (collection != input && collection != content) scan_aoc(collection);
    i.code = 0;
    i.ok = true;
    i.message = "This is " + std::string(kGameTitle) + " 1.3.0, extracted" +
                (aoc.empty() ? std::string() : " with " + std::to_string(aoc.size()) + " add-on content pack" + (aoc.size() == 1 ? "" : "s")) +
                ": the right files.";
    if (source) {
        source->kind = GameSource::Kind::Extracted;
        source->exefs = exefs;
        source->romfs = romfs;
        source->aoc_folders.assign(aoc.begin(), aoc.end());
    }
    return i;
}

// A collection can contain a base dump and one or more update folders.
// Keep each executable with its own RomFS and require an unambiguous match.
std::optional<Identity> identify_extracted_children(const fs::path& input, std::string_view want, GameSource* source) {
    std::vector<fs::path> folders;
    std::error_code ec;
    for (fs::directory_iterator it(input, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = qilin::utf8_path(it->path().filename());
        if (!name.empty() && !name.starts_with('.') && is_dir(it->path())) folders.push_back(it->path());
    }
    std::sort(folders.begin(), folders.end());
    std::optional<Identity> best;
    GameSource selected;
    fs::path match;
    for (const auto& folder : folders) {
        if (lower(qilin::utf8_path(folder.filename())) == "exefs") continue;
        GameSource candidate;
        Identity found = identify_extracted_build(folder, input, want, &candidate);
        if (!found.ok) continue;
        if (!match.empty())
            return answer(2, "This folder contains more than one extracted 1.3.0 build (" +
                                 qilin::utf8_path(match.filename()) + " and " + qilin::utf8_path(folder.filename()) +
                                 "). Choose the one you want to build from.");
        match = folder;
        best = std::move(found);
        selected = std::move(candidate);
    }
    if (source && best) *source = std::move(selected);
    return best;
}

std::string keys_missing_message(const fs::path& input) {
    std::string where;
    for (const auto& p : nsp::key_search_folders(input)) where += "\n  " + qilin::utf8_path(p);
    return "Your console's keys are needed to read your NSP files, and no prod.keys was found. Put your prod.keys (and title.keys, "
           "for eShop copies) in the folder you chose, or in a folder named keys inside it. These places were looked in:" + where;
}

}  // namespace

std::string version_text(uint32_t version) {
    if (version == kUpdateVersion) return "1.3.0";
    if (version == 0) return "1.0.0";
    return "v" + std::to_string(version);
}

std::string to_json(const Identity& i) {
    return std::string("{\"ok\": ") + (i.ok ? "true" : "false") + ", \"title\": " + json_string(i.title) + ", \"id\": " + json_string(i.id) +
           ", \"version\": " + json_string(i.version) + ", \"message\": " + json_string(i.message) + "}\n";
}

Identity identify(const fs::path& input, std::string_view want, const Options& options, GameSource* source) {
    if (!want.empty() && want != kBuildName) return answer(2, "This tool knows no build called " + std::string(want) + ".");
    const std::string shown = qilin::utf8_path(input);
    std::error_code ec;
    if (!fs::exists(input, ec)) {
        if (ec && ec != std::errc::no_such_file_or_directory) return answer(2, "Can't reach " + shown + ": " + ec.message() + ".");
        return answer(2, "Can't find " + shown + ".");
    }
    if (!is_dir(input)) {
        const std::string ext = lower(qilin::utf8_path(input.extension()));
        const std::string what = ext == ".nsp" ? " is one NSP file, not a folder." :
                                 ext == ".xci" ? " is a cartridge image (XCI), which this download doesn't read: it reads NSP files." :
                                                 " is a file.";
        return answer(2, shown + what + " Choose the folder that holds your NSP files (the game, its 1.3.0 update and any add-on content), or the folder you extracted them into.");
    }

    Identity extracted = identify_extracted_build(input, input, want, source);
    if (extracted.ok) return extracted;
    if (auto collection = identify_extracted_children(input, want, source)) return std::move(*collection);
    if (!extracted.message.empty()) return extracted;

    const std::vector<fs::path> nsps = find_nsps(input);
    if (nsps.empty()) {
        bool xci = false;
        for (fs::directory_iterator it(input, ec), end; !ec && it != end && !xci; it.increment(ec))
            xci = lower(qilin::utf8_path(it->path().extension())) == ".xci";
        return answer(2, std::string(xci ? "This folder holds a cartridge image (XCI), which this download doesn't read, and no NSP files"
                                         : "This folder holds no NSP files") +
                             " and no extracted game (an exefs folder with romfs beside it). Choose the folder with your " + std::string(kGameTitle) +
                             " NSP files: the game, its 1.3.0 update and any add-on content.");
    }
    const auto key_files = nsp::find_keys(input, options.keys);
    if (!key_files)
        return answer(2, options.keys ? "No prod.keys at " + qilin::utf8_path(*options.keys) +
                                            " (--keys): give it your prod.keys, or the folder that holds it."
                                      : keys_missing_message(input));
    nsp::KeySet keys;
    try {
        keys = nsp::load_keys(*key_files);
    } catch (const nsp::Error& e) {
        return answer(2, e.what());
    }
    if (!keys.has("header_key"))
        return answer(2, "The prod.keys found " + key_files->where + " has no header_key: it isn't a complete key file from your console.");

    std::optional<std::pair<fs::path, uint32_t>> base, update;
    std::vector<std::pair<uint64_t, fs::path>> aoc;
    std::vector<std::string> others, other_versions;
    std::vector<std::pair<uint32_t, fs::path>> other_updates;
    std::string unreadable;
    std::vector<std::string> skipped_aoc;
    for (const fs::path& p : nsps) {
        try {
            const nsp::Nsp file(p, keys);
            const nsp::ContentMeta m = file.meta();
            // The program's content key must be at hand (a ticket or title.keys).
            const bool ours = m.title_id == kBaseTitleId || (m.title_id == kUpdateTitleId && m.version == kUpdateVersion);
            if (ours && file.find(ContentType::Program)) {
                const nsp::Nca& prog = *file.find(ContentType::Program);
                (void)prog.content_key();
                // The key decrypts, not only derives: the ExeFS's PFS0 magic read through it. A wrong title key (one
                // in title.keys wins over the NSP's ticket) or key area key is said here, not as a damaged dump later.
                for (const auto& exefs_sec : prog.sections()) {
                    if (exefs_sec.fs_type != 1 || exefs_sec.index != 0) continue;
                    try {
                        (void)nsp::parse_pfs0(*prog.pfs0_data(exefs_sec));
                    } catch (const nsp::Error&) {
                        return answer(2, qilin::utf8_path(p.filename()) + " doesn't decrypt with your keys: the title key "
                                         "(title.keys or the NSP's ticket) or the key area key in prod.keys isn't this "
                                         "console's, or the NSP is damaged.");
                    }
                }
            }
            if (m.title_id == kBaseTitleId && m.type == 0x80) {
                base = std::make_pair(p, m.version);
            } else if (m.title_id == kUpdateTitleId && m.type == 0x81) {
                if (m.version == kUpdateVersion) update = std::make_pair(p, m.version);
                else other_updates.emplace_back(m.version, p);
            } else if (m.type == 0x82 && is_our_aoc(m.title_id)) {
                // Its data's content key now, not after the 2 GB of the game are extracted: a pack without one (no
                // ticket, not in title.keys) is left out with a note, as add-on content is optional.
                const nsp::Nca* data = file.find(ContentType::Data);
                if (!data) data = file.find(ContentType::PublicData);
                try {
                    if (data) (void)data->content_key();
                    aoc.emplace_back(m.title_id, p);
                } catch (const nsp::Error& e) {
                    skipped_aoc.push_back(qilin::utf8_path(p.filename()) + " (" + e.what() + ")");
                }
            } else {
                others.push_back(nsp::title_id_text(m.title_id));
                other_versions.push_back(version_text(m.version));
            }
        } catch (const nsp::Error& e) {
            if (unreadable.empty()) unreadable = qilin::utf8_path(p.filename()) + ": " + e.what();
        }
    }
    std::sort(aoc.begin(), aoc.end());
    // An NSP that can't be read (another game's, a partial download, one needing newer keys) matters only when the
    // game or its update is missing: it may be that one. A folder of all the player's dumps is chosen too.
    if (!unreadable.empty() && (!base || !update)) return answer(2, "Can't read " + unreadable);

    Identity i;
    i.title = std::string(kGameTitle);
    i.id = nsp::title_id_text(kBaseTitleId);
    if (!base && !update) {
        i.title.clear();
        i.id = others.empty() ? std::string() : others.front();
        i.code = 3;
        i.message = "This folder's NSP files aren't " + std::string(kGameTitle) +
                    (others.empty() ? std::string(".")
                                    : " (they are title " + others.front() + " version " + other_versions.front() + (others.size() > 1 ? " and others)." : ").")) +
                    " Choose the folder with its NSP files: the game (" + nsp::title_id_text(kBaseTitleId) + ") and its 1.3.0 update.";
        return i;
    }
    if (!update) {
        i.code = 3;
        i.version = base ? version_text(base->second) : "";
        i.message = std::string("This folder has the game but not its 1.3.0 update") +
                    (other_updates.empty() ? std::string() : " (only " + version_text(other_updates.front().first) + ")") +
                    ". This download is built from the 1.3.0 update (v196608): put its NSP in the folder too.";
        return i;
    }
    i.version = "1.3.0";
    if (!base) {
        i.code = 3;
        i.message = "This folder has the 1.3.0 update but not the game itself: the update's files are a patch over the game's, so put the game's NSP in the folder too.";
        return i;
    }
    i.code = 0;
    i.ok = true;
    i.message = "This is " + std::string(kGameTitle) + " with its 1.3.0 update" +
                (aoc.empty() ? std::string() : " and " + std::to_string(aoc.size()) + " add-on content pack" + (aoc.size() == 1 ? "" : "s")) +
                ": the right files.";
    for (const std::string& s : skipped_aoc) i.message += " The add-on content " + s + " is left out.";
    if (source) {
        source->kind = GameSource::Kind::Nsps;
        source->base_nsp = base->first;
        source->update_nsp = update->first;
        source->aoc_nsps = aoc;
    }
    return i;
}

// ---- layout.txt ----

namespace {

bool write_text(const fs::path& file, const std::string& text) {
    fs::path part = file;  // (not file.string(): on Windows that is the ANSI code page, which a user name may not fit)
    part += ".part";
    std::FILE* f = qilin::rt::open_file(part, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if (std::fclose(f) != 0 || !ok) return false;
    std::error_code ec;
    fs::rename(part, file, ec);
    return !ec;
}

std::string read_text(const fs::path& file) {
    std::FILE* f = qilin::rt::open_file(file, "rb");
    if (!f) return {};
    std::string text;
    char buf[4096];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < (size_t(1) << 20)) text.append(buf, n);
    std::fclose(f);
    return text;
}

std::string layout_text(const Layout& l) {
    std::string t = "# Written by qilin extract: where the game's files are (docs/runtime-interfaces.md, section 6).\n";
    t += "exefs = " + qilin::utf8_path(l.exefs) + "\n";
    t += "romfs = " + qilin::utf8_path(l.romfs) + "\n";
    for (const auto& [tid, dir] : l.aoc) t += "aoc." + nsp::title_id_text(tid) + " = " + qilin::utf8_path(dir) + "\n";
    return t;
}

// What the NSPs were, for skipping an extraction already done: each one's
// path, size and modification time. (Nothing of the keys.)
std::string stamp_text(const GameSource& s) {
    std::string t = std::string(kStampVersion) + "\n";
    auto add = [&](std::string_view role, const fs::path& p) {
        std::error_code ec;
        const auto size = fs::file_size(p, ec);
        const auto time = fs::last_write_time(p, ec);
        t += std::string(role) + " " + std::to_string(static_cast<unsigned long long>(size)) + " " + std::to_string(static_cast<long long>(time.time_since_epoch().count())) + " " + qilin::utf8_path(p) + "\n";
    };
    add("base", s.base_nsp);
    add("update", s.update_nsp);
    for (const auto& [tid, p] : s.aoc_nsps) add("aoc." + nsp::title_id_text(tid), p);
    return t;
}

// The RomFS files under `root`, with progress through `say` every few percent.
void write_romfs(const nsp::Storage& romfs, const fs::path& root, const std::string& what, const std::function<void(const std::string&)>& say) {
    const auto files = nsp::romfs_files(romfs);
    uint64_t total = 0;
    for (const auto& f : files) total += f.size;
    uint64_t done = 0;
    int shown = -1;
    for (const auto& f : files) {
        nsp::copy_to_file(romfs, f.offset, f.size, root / qilin::native_path(f.path.substr(1)), [&](uint64_t) {});
        done += f.size;
        const int percent = total ? static_cast<int>(done * 100 / total) : 100;
        if (percent / 5 != shown / 5) {
            shown = percent;
            say(what + ": " + std::to_string(percent) + "% (" + std::to_string(done >> 20) + " of " + std::to_string(total >> 20) + " MB)");
        }
    }
    say(what + ": " + std::to_string(files.size()) + " files");
}

void remove_all_quiet(const fs::path& p) {
    std::error_code ec;
    fs::remove_all(p, ec);
}

}  // namespace

std::optional<Layout> read_layout(const fs::path& folder, std::string& error) {
    std::error_code ec;
    const fs::path base = fs::absolute(folder, ec);
    if (ec) {
        error = "Can't resolve the layout.txt folder " + qilin::utf8_path(folder) + ": " + ec.message();
        return std::nullopt;
    }
    std::string text;
    const auto file = base / "layout.txt";
    if (!is_file(file) || !qilin::rt::read_file(file, text, qilin::rt::kLayoutTextLimit)) {
        error = "Can't read a complete layout.txt in " + qilin::utf8_path(folder) + ".";
        return std::nullopt;
    }
    Layout l;
    error = qilin::rt::layout_fields(text, [&](std::string_view key, std::string_view path,
                                                std::optional<uint64_t> tid) -> std::string {
        if (key == "shaders") return {};  // The game resolves its own optional shader pack path.
        fs::path value;
        try {
            value = qilin::native_path(path);
            if (value.is_relative()) value = base / value;
        } catch (const std::runtime_error& e) {
            return "cannot read path for " + std::string(key) + " (" + e.what() + ")";
        }
        if (key == "exefs") l.exefs = value;
        else if (key == "romfs") l.romfs = value;
        else {
            const auto existing = std::find_if(l.aoc.begin(), l.aoc.end(), [&](const auto& entry) {
                return entry.first == *tid;
            });
            if (existing == l.aoc.end()) l.aoc.emplace_back(*tid, value);
            else existing->second = value;
        }
        return {};
    });
    if (!error.empty()) return std::nullopt;
    if (l.exefs.empty() || l.romfs.empty()) {
        error = "layout.txt in " + qilin::utf8_path(folder) + " names no exefs or romfs.";
        return std::nullopt;
    }
    return l;
}

int extract(const fs::path& input, const fs::path& out, const Options& options, const std::function<void(const std::string&)>& say,
            std::string& error) {
    GameSource source;
    const Identity id = identify(input, "", options, &source);
    if (!id.ok) {
        error = id.message;
        return id.code;
    }
    std::error_code ec;
    fs::create_directories(out, ec);
    if (ec) {
        error = "Can't make " + qilin::utf8_path(out) + ": " + ec.message() + ".";
        return 2;
    }
    if (source.kind == GameSource::Kind::Extracted) {
        // An earlier extraction's stamp would let a later choice of those NSP files skip extracting them, with
        // layout.txt naming this folder instead.
        remove_all_quiet(out / "extract-stamp.txt");
        Layout l{fs::absolute(source.exefs, ec), fs::absolute(source.romfs, ec), {}};
        for (const auto& [tid, dir] : source.aoc_folders) l.aoc.emplace_back(tid, fs::absolute(dir, ec));
        if (!write_text(out / "layout.txt", layout_text(l))) {
            error = "Can't write layout.txt in " + qilin::utf8_path(out) + ".";
            return 2;
        }
        say("Using the extracted files in " + qilin::utf8_path(input));
        return 0;
    }

    const std::string stamp = stamp_text(source);
    // Done already: the stamp matches and what it made is still there (a folder deleted or a file a virus scanner
    // took away is extracted again, not reported as done to a game that then can't start).
    const auto still_there = [&] {
        std::error_code e;
        if (!is_file(out / "layout.txt") || !is_file(out / "exefs" / "main") || !is_file(out / "exefs" / "sdk") ||
            !fs::is_directory(out / "romfs", e))
            return false;
        for (const auto& entry : source.aoc_nsps)
            if (!fs::is_directory(out / "aoc" / nsp::title_id_text(entry.first), e)) return false;
        return true;
    };
    if (read_text(out / "extract-stamp.txt") == stamp && still_there()) {
        say("The game's files were extracted already from these NSP files");
        return 0;
    }
    remove_all_quiet(out / "extract-stamp.txt");  // half-done from here until the end
    remove_all_quiet(out / "layout.txt");  // (it would name folders about to be replaced: "no main" instead of this)
    const auto key_files = nsp::find_keys(input, options.keys);
    if (!key_files) {
        error = "Your keys went missing during extraction.";
        return 2;
    }
    say("Reading your keys " + key_files->where);
    const fs::path part = out / "extract.part";
    // An extraction that stops part way (a full drive above all) doesn't leave its gigabytes behind in the work
    // folder until the next attempt: the drive gets its room back with the message.
    struct RemoveUnlessDone {
        const fs::path& folder;
        bool done = false;
        ~RemoveUnlessDone() {
            if (!done) remove_all_quiet(folder);
        }
    } cleanup{part, false};
    try {
        const nsp::KeySet keys = nsp::load_keys(*key_files);
        remove_all_quiet(part);
        const nsp::Nsp base(source.base_nsp, keys);
        const nsp::Nsp update(source.update_nsp, keys);
        const nsp::Nca* program = update.find(ContentType::Program);
        const nsp::Nca* base_program = base.find(ContentType::Program);
        if (!program || !base_program) throw nsp::Error("the game or its update has no program content");

        // ExeFS: the update's program (main, sdk, rtld, main.npdm).
        const nsp::NcaSection* exefs_sec = nullptr;
        for (const auto& s : program->sections())
            if (s.fs_type == 1 && s.index == 0) exefs_sec = &s;
        if (!exefs_sec) throw nsp::Error("the update's program has no ExeFS");
        const nsp::StoragePtr exefs = program->pfs0_data(*exefs_sec);
        for (const auto& e : nsp::parse_pfs0(*exefs)) {
            if (!nsp::plain_entry_name(e.name))
                throw nsp::Error("an ExeFS file with a name that isn't plain");
            nsp::copy_to_file(*exefs, e.offset, e.size, part / "exefs" / qilin::native_path(e.name));
        }
        say("ExeFS extracted");

        // RomFS: the update's patch over the game's (or the game's alone).
        const nsp::NcaSection* romfs_sec = program->first_section(0);
        nsp::StoragePtr romfs = romfs_sec ? program->romfs_data(*romfs_sec, base_program) : nullptr;
        if (!romfs) {
            const nsp::NcaSection* b = base_program->first_section(0);
            if (!b) throw nsp::Error("the game has no RomFS");
            romfs = base_program->romfs_data(*b, nullptr);
        }
        write_romfs(*romfs, part / "romfs", "RomFS", say);

        // Add-on content: each pack's data RomFS.
        Layout l;
        for (const auto& [tid, path] : source.aoc_nsps) {
            const nsp::Nsp pack(path, keys);
            const nsp::Nca* data = pack.find(ContentType::Data);
            if (!data) data = pack.find(ContentType::PublicData);
            const nsp::NcaSection* s = data ? data->first_section(0) : nullptr;
            if (!s) throw nsp::Error(qilin::utf8_path(path.filename()) + " has no add-on RomFS");
            const fs::path dir = part / "aoc" / nsp::title_id_text(tid);
            write_romfs(*data->romfs_data(*s, nullptr), dir, "Add-on content " + nsp::title_id_text(tid), say);
            l.aoc.emplace_back(tid, fs::absolute(out / "aoc" / nsp::title_id_text(tid), ec));
        }

        // Swap the finished extraction in, then say where it is, then the stamp.
        // The earlier extraction is moved aside first and deleted only once every new folder is in place: a rename
        // refused part way (a folder held open by a virus scanner, say) puts the earlier one back instead of
        // leaving neither.
        const fs::path old = out / "extract.old";
        remove_all_quiet(old);
        std::vector<std::string> moved_aside, moved_in;
        const auto put_back = [&] {
            std::error_code e2;
            for (const auto& name : moved_in) fs::remove_all(out / name, e2);
            for (const auto& name : moved_aside) fs::rename(old / name, out / name, e2);
            remove_all_quiet(old);
        };
        for (const char* name : {"exefs", "romfs", "aoc"}) {
            if (!fs::exists(out / name, ec)) continue;
            fs::create_directories(old, ec);
            fs::rename(out / name, old / name, ec);
            if (ec) {
                put_back();
                throw nsp::Error("Can't move the earlier " + std::string(name) + " aside: " + ec.message() + ".");
            }
            moved_aside.emplace_back(name);
        }
        for (const char* name : {"exefs", "romfs", "aoc"}) {
            if (!fs::exists(part / name, ec)) continue;
            fs::rename(part / name, out / name, ec);
            if (ec) {
                const std::string why = ec.message();
                put_back();
                throw nsp::Error("Can't move the extracted " + std::string(name) + " into place: " + why + ".");
            }
            moved_in.emplace_back(name);
        }
        remove_all_quiet(old);
        remove_all_quiet(part);
        cleanup.done = true;
        l.exefs = fs::absolute(out / "exefs", ec);
        l.romfs = fs::absolute(out / "romfs", ec);
        if (!write_text(out / "layout.txt", layout_text(l)) || !write_text(out / "extract-stamp.txt", stamp))
            throw nsp::Error("Can't write layout.txt in " + qilin::utf8_path(out) + ".");
    } catch (const nsp::Error& e) {
        error = e.what();
        return 2;
    } catch (const std::bad_alloc&) {
        error = "Out of memory while extracting.";
        return 2;
    }
    say("Extracted");
    return 0;
}

}  // namespace toad
