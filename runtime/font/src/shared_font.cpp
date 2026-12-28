// Shared fonts from the player's machine (shared_font.h).
#include "nx/font/shared_font.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <fstream>
#include <functional>
#include <string_view>
#include <utility>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace nx::font {

namespace {

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]); }
uint16_t be16(const uint8_t* p) { return uint16_t(uint16_t(p[0]) << 8 | p[1]); }
void put_le32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
void put_be32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i));
}

struct FontHeader {
    uint32_t key, size;
    bool reversed = false;
};

std::optional<FontHeader> bfttf_header(std::span<const uint8_t> d) {
    if (d.size() < 8) return std::nullopt;
    const uint32_t w0 = le32(d.data());
    if (w0 == kBfttfPlainMagic) return FontHeader{0, be32(d.data() + 4)};
    const uint32_t key = w0 == 0x1A879BD9u ? kBfttfKeyAlt : kBfttfKey;
    if ((be32(d.data()) ^ key) == 0x7F9A0218u) return FontHeader{key, be32(d.data() + 4) ^ key};
    const uint32_t reversed_key = w0 ^ 0x7F9A0218u;
    if (reversed_key == kBfttfKey || reversed_key == kBfttfKeyAlt)
        return FontHeader{reversed_key, std::byteswap(le32(d.data() + 4) ^ reversed_key), true};
    return std::nullopt;
}

std::vector<uint8_t> read_file(const std::filesystem::path& p) {
    std::string bytes;  // (waited for, where another program holds the file for a moment)
    // (The largest fonts, collections of every script, have some 120 MB; more than that is another file by a font's name.)
    if (!qilin::rt::read_file(p, bytes, 256u << 20) || bytes.size() < 8) return {};
    return {bytes.begin(), bytes.end()};
}

constexpr const char* kConsoleNames[kSharedFontTypes] = {
    "nintendo_udsg-r_std_003.bfttf",      "nintendo_udsg-r_org_zh-cn_003.bfttf", "nintendo_udsg-r_ext_zh-cn_003.bfttf",
    "nintendo_udjxh-db_zh-tw_003.bfttf",  "nintendo_udsg-r_ko_003.bfttf",        "nintendo_ext_003.bfttf",
};

constexpr const char* kSystemFonts[] = {
#if defined(_WIN32)
    "C:/Windows/Fonts/arialuni.ttf",
    "C:/Windows/Fonts/arial.ttf",
    "C:/Windows/Fonts/segoeui.ttf",
#elif defined(__APPLE__)
    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "/Library/Fonts/Arial Unicode.ttf",
#elif defined(__ANDROID__)
    "/system/fonts/Roboto-Regular.ttf",
    "/system/fonts/DroidSans.ttf",
#else
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf",
#endif
};

// A system font with one of the East Asian scripts: Arial, Segoe UI, Roboto and the like have none, and the game's text
// was empty boxes. `face`: which of a collection's. (macOS's Arial Unicode, first in the list above, has them all.)
struct ScriptFont {
    enum Script : uint8_t { kJapanese = 1, kSimplified = 2, kTraditional = 4, kKorean = 8, kAny = 15 };
    uint8_t scripts;
    const char* file;
    uint32_t face = 0;
};
constexpr ScriptFont kScriptFonts[] = {
#if defined(_WIN32)  // (in the Windows folder's Fonts)
    {ScriptFont::kKorean, "malgun.ttf"},
    {ScriptFont::kJapanese, "YuGothM.ttc"},
    {ScriptFont::kJapanese, "meiryo.ttc"},
    {ScriptFont::kJapanese, "msgothic.ttc"},
    {ScriptFont::kSimplified, "msyh.ttc"},
    {ScriptFont::kSimplified, "simsun.ttc"},
    {ScriptFont::kTraditional, "msjh.ttc"},
    {ScriptFont::kTraditional, "mingliu.ttc"},
#elif defined(__ANDROID__)
    {ScriptFont::kJapanese, "/system/fonts/NotoSansCJK-Regular.ttc", 0},
    {ScriptFont::kKorean, "/system/fonts/NotoSansCJK-Regular.ttc", 1},
    {ScriptFont::kSimplified, "/system/fonts/NotoSansCJK-Regular.ttc", 2},
    {ScriptFont::kTraditional, "/system/fonts/NotoSansCJK-Regular.ttc", 3},
    {ScriptFont::kAny, "/system/fonts/DroidSansFallback.ttf"},
#elif !defined(__APPLE__)
#define TOAD_NOTO_CJK(folder)                                                  \
    {ScriptFont::kJapanese, folder "/NotoSansCJK-Regular.ttc", 0},             \
        {ScriptFont::kKorean, folder "/NotoSansCJK-Regular.ttc", 1},           \
        {ScriptFont::kSimplified, folder "/NotoSansCJK-Regular.ttc", 2}, {     \
        ScriptFont::kTraditional, folder "/NotoSansCJK-Regular.ttc", 3         \
    }
    TOAD_NOTO_CJK("/usr/share/fonts/opentype/noto"),
    TOAD_NOTO_CJK("/usr/share/fonts/noto-cjk"),
    TOAD_NOTO_CJK("/usr/share/fonts/google-noto-cjk"),
#undef TOAD_NOTO_CJK
    {ScriptFont::kAny, "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"},
    {ScriptFont::kAny, "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc"},
    {ScriptFont::kAny, "/usr/share/fonts/wenquanyi/wqy-microhei/wqy-microhei.ttc"},
#else
    {ScriptFont::kAny, "/System/Library/Fonts/Supplemental/Arial Unicode.ttf"},
#endif
};

uint8_t scripts_of(SharedFontType t, bool japanese) {
    switch (t) {
    case SharedFontType::Standard: return japanese ? uint8_t(ScriptFont::kJapanese) : uint8_t(0);
    case SharedFontType::ChineseSimplified:
    case SharedFontType::ChineseSimplifiedExt: return ScriptFont::kSimplified;
    case SharedFontType::ChineseTraditional: return ScriptFont::kTraditional;
    case SharedFontType::Korean: return ScriptFont::kKorean;
    case SharedFontType::NintendoExt: break;
    }
    return 0;
}

// ---- What characters a font has ----
// Read by `Read` (a place in the file, that many bytes; false: not there), so that a folder of fonts can be looked through
// without reading its hundreds of megabytes.
using Read = std::function<bool(uint64_t at, std::span<uint8_t> into)>;
constexpr uint32_t kCollectionTag = 0x74746366u;  // 'ttcf'

uint32_t faces_of(const Read& read) {
    uint8_t head[12];
    if (!read(0, head)) return 0;
    return be32(head) == kCollectionTag ? std::min<uint32_t>(be32(head + 8), 64) : 1;
}

// The character map of a face: format 12 (all of Unicode) or 4, its bytes; empty: none that is known.
std::vector<uint8_t> character_map(const Read& read, uint32_t face) {
    uint8_t head[16];
    uint64_t at = 0;
    if (!read(0, std::span(head).first(12))) return {};
    if (be32(head) == kCollectionTag) {
        if (face >= be32(head + 8) || !read(12 + uint64_t{4} * face, std::span(head).first(4))) return {};
        at = be32(head);
        if (!read(at, std::span(head).first(12))) return {};
    }
    const unsigned tables = be16(head + 4);
    uint64_t cmap = 0;
    uint32_t cmap_size = 0;
    for (unsigned i = 0; i < tables && !cmap; ++i) {
        if (!read(at + 12 + uint64_t{16} * i, head)) return {};
        if (be32(head) == 0x636D6170u) {  // 'cmap'
            cmap = be32(head + 8);
            cmap_size = be32(head + 12);
        }
    }
    if (!cmap || cmap_size < 4 || !read(cmap, std::span(head).first(4))) return {};
    const unsigned maps = be16(head + 2);
    const uint32_t records_end = 4 + 8 * maps;
    if (records_end > cmap_size) return {};
    uint32_t best = 0;
    int best_rank = 0;
    for (unsigned i = 0; i < maps; ++i) {
        if (!read(cmap + 4 + uint64_t{8} * i, std::span(head).first(8))) return {};
        const unsigned platform = be16(head), encoding = be16(head + 2);
        const int rank = platform == 3 && encoding == 10                            ? 4
                         : platform == 0 && (encoding == 4 || encoding == 6)        ? 3
                         : platform == 3 && encoding == 1                           ? 2
                         : platform == 0 && encoding < 4                            ? 1
                                                                                    : 0;
        if (rank > best_rank) best_rank = rank, best = be32(head + 4);
    }
    if (best < records_end || best > cmap_size || cmap_size - best < 8 || !read(cmap + best, std::span(head).first(8)))
        return {};
    const unsigned format = be16(head);
    const uint32_t size = format == 4 ? be16(head + 2) : format == 12 ? be32(head + 4) : 0;
    if (size < 16 || size > (4u << 20) || size > cmap_size - best) return {};
    std::vector<uint8_t> map(size);
    // (Some fonts' format 4 says more than the file holds.)
    if (!read(cmap + best, map)) return {};
    return map;
}

bool map_has(std::span<const uint8_t> map, char32_t character) {
    if (map.size() < 16) return false;
    const auto c = uint32_t(character);
    if (be16(map.data()) == 12) {
        const uint32_t groups = std::min<uint32_t>(be32(map.data() + 12), uint32_t((map.size() - 16) / 12));
        for (uint32_t i = 0; i < groups; ++i) {
            const uint8_t* const g = map.data() + 16 + size_t{12} * i;
            if (c >= be32(g) && c <= be32(g + 4)) return be32(g + 8) + (c - be32(g)) != 0;
        }
        return false;
    }
    if (be16(map.data()) != 4 || c > 0xFFFF) return false;
    const size_t segments = be16(map.data() + 6) / 2u;
    if (!segments || 16 + segments * 8 > map.size()) return false;
    const uint8_t* const ends = map.data() + 14;
    const uint8_t* const starts = ends + segments * 2 + 2;
    const uint8_t* const deltas = starts + segments * 2;
    const uint8_t* const offsets = deltas + segments * 2;
    for (size_t i = 0; i < segments; ++i) {
        if (c > be16(ends + 2 * i)) continue;
        const uint32_t start = be16(starts + 2 * i);
        if (c < start) return false;
        const uint32_t offset = be16(offsets + 2 * i);
        const uint32_t delta = be16(deltas + 2 * i);
        if (!offset) return uint16_t(c + delta) != 0;
        const size_t place = size_t(offsets - map.data()) + 2 * i + offset + size_t{2} * (c - start);
        if (place + 2 > map.size()) return false;
        const uint32_t glyph = be16(map.data() + place);
        // A zero array entry stays missing. Other entries are adjusted modulo 65536.
        return glyph != 0 && uint16_t(glyph + delta) != 0;
    }
    return false;
}

// A few characters a font for each script must have (those of simplified and of traditional Chinese are written so only
// there).
std::u32string_view needed(uint8_t scripts) {
    switch (scripts) {
    case ScriptFont::kJapanese: return U"\u3042\u30A2\u8AAD\u7D42";
    case ScriptFont::kSimplified: return U"\u8FD9\u8BF4\u9009\u7ED3";
    case ScriptFont::kTraditional: return U"\u9019\u8AAA\u9078\u7D50";
    case ScriptFont::kKorean: return U"\uAC00\uB05D\uD55C";
    default: return U"Aez\u00E9\u0416";
    }
}

// Which of a big collection's faces: Noto Sans CJK's order (Japanese, Korean, simplified, traditional).
uint32_t face_of(uint8_t scripts) {
    return scripts == ScriptFont::kKorean ? 1 : scripts == ScriptFont::kSimplified ? 2 : scripts == ScriptFont::kTraditional ? 3 : 0;
}

// How far a font's file name is from an upright sans serif of an ordinary weight.
int plainness(std::string name) {
    for (char& c : name)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    int away = 0;
    for (const auto& [word, by] : {std::pair{"italic", 8}, {"oblique", 8}, {"serif", 4}, {"ming", 4}, {"song", 4}, {"mono", 4},
                                   {"code", 4}, {"bold", 4}, {"black", 6}, {"heavy", 6}, {"thin", 6}, {"light", 3}, {"medium", 1},
                                   {"condensed", 4}, {"emoji", 20}, {"symbol", 20}, {"icon", 20}})
        if (name.find(word) != name.npos) away += by;
    if (name.find("sans") != name.npos) away -= name.find("serif") == name.npos ? 1 : 5;  // ("sans serif" is one)
    if (name.find("regular") != name.npos) away -= 2;
    if (name.find("cjk") != name.npos) away -= 1;
    return away;
}

bool is_collection(const std::filesystem::path& p) {
    std::FILE* f = qilin::rt::open_held_file(p, "rb", 1000);
    if (!f) return false;
    uint8_t tag[4];
    const bool read = std::fread(tag, 1, sizeof tag, f) == sizeof tag;
    std::fclose(f);
    return read && be32(tag) == kCollectionTag;
}

// A font whose tables aren't all on multiples of four (older and home-made ones), with them put there: the console's font
// engine reads them as words, so it was refused whole.
std::vector<uint8_t> packed_face(std::span<const uint8_t> d, uint64_t at);
std::vector<uint8_t> aligned_font(std::span<const uint8_t> d) {
    if (d.size() < 12) return {};
    const uint32_t tag = be32(d.data());
    if (tag != 0x00010000u && tag != 0x74727565u && tag != 0x4F54544Fu) return {};
    return packed_face(d, 0);
}

// A file's font: sfnt as it is, a collection's face, BFTTF decoded; empty otherwise.
std::vector<uint8_t> font_bytes(const std::filesystem::path& p, uint32_t face) {
    std::vector<uint8_t> d = read_file(p);
    if (d.empty()) return {};
    if (is_sfnt(d)) return d;
    if (auto one = collection_face(d, face); !one.empty()) return one;
    if (auto moved = aligned_font(d); !moved.empty()) return moved;
    if (auto ttf = decode_bfttf(d); ttf && is_sfnt(*ttf)) return std::move(*ttf);
    return {};
}

}  // namespace

const char* console_file_name(SharedFontType t) {
    const auto i = uint32_t(t);
    return i < kSharedFontTypes ? kConsoleNames[i] : "";
}

bool is_bfttf(std::span<const uint8_t> data) { return bfttf_header(data).has_value(); }

std::optional<std::vector<uint8_t>> decode_bfttf(std::span<const uint8_t> d) {
    const auto header = bfttf_header(d);
    if (!header || header->size > d.size() - 8) return std::nullopt;
    const uint32_t key = header->key;
    if (!header->reversed) {
        const auto payload = d.subspan(8, header->size);
        std::vector<uint8_t> out(payload.begin(), payload.end());
        if (key) {
            uint8_t k[4];
            put_be32(k, key);
            for (size_t i = 0; i < out.size(); ++i) out[i] ^= k[i & 3];
        }
        return out;
    }
    // The same words read little endian, each XORed and then byte-swapped (how dumps of the console's archives are
    // read elsewhere); find_font keeps the result only if it is a font.
    const uint64_t padded = (uint64_t{header->size} + 3) & ~uint64_t{3};
    if (padded > d.size() - 8) return std::nullopt;
    std::vector<uint8_t> out(static_cast<size_t>(padded));
    for (size_t i = 0; i < out.size(); i += 4)
        put_le32(out.data() + i, std::byteswap(le32(d.data() + 8 + i) ^ key));
    out.resize(header->size);
    return out;
}

std::vector<uint8_t> encode_bfttf(std::span<const uint8_t> ttf, uint32_t key) {
    if (ttf.size() > UINT32_MAX || (key != 0 && key != kBfttfKey && key != kBfttfKeyAlt)) return {};
    const uint64_t padded = (uint64_t{ttf.size()} + 3) & ~uint64_t{3};
    std::vector<uint8_t> out;
    if (padded + 8 > out.max_size()) return {};
    out.resize(static_cast<size_t>(padded + 8));
    const auto size = uint32_t(ttf.size());
    if (key == 0) {
        put_le32(out.data(), kBfttfPlainMagic);
        put_be32(out.data() + 4, size);
    } else {
        put_be32(out.data(), 0x7F9A0218u ^ key);
        put_be32(out.data() + 4, size ^ key);
    }
    std::copy(ttf.begin(), ttf.end(), out.begin() + 8);
    if (key) {
        uint8_t k[4];
        put_be32(k, key);
        for (size_t i = 8; i < out.size(); ++i) out[i] ^= k[(i - 8) & 3];
    }
    return out;
}

bool is_sfnt(std::span<const uint8_t> d) {
    if (d.size() < 12) return false;
    const uint32_t tag = be32(d.data());
    if (tag != 0x00010000u && tag != 0x74727565u /* true */ && tag != 0x4F54544Fu /* OTTO */) return false;
    const uint16_t tables = be16(d.data() + 4);
    const size_t directory_end = 12 + size_t(tables) * 16;
    if (tables == 0 || directory_end > d.size()) return false;
    for (uint16_t i = 0; i < tables; ++i) {
        const uint8_t* rec = d.data() + 12 + size_t(i) * 16;
        const uint64_t off = be32(rec + 8), len = be32(rec + 12);
        if (off < directory_end || off % 4 != 0 || off + len > d.size()) return false;
    }
    return true;
}

std::vector<uint8_t> collection_face(std::span<const uint8_t> d, uint32_t face) {
    constexpr uint32_t kCollection = 0x74746366u;  // 'ttcf'
    if (d.size() < 16 || be32(d.data()) != kCollection) return {};
    const uint32_t faces = be32(d.data() + 8);
    if (!faces || faces > (d.size() - 12) / 4) return {};
    const uint64_t at = be32(d.data() + 12 + size_t{4} * std::min(face, faces - 1));
    if (at + 12 > d.size()) return {};
    return packed_face(d, at);
}

namespace {
// The font whose directory is at `at` of `d`, by itself.
std::vector<uint8_t> packed_face(std::span<const uint8_t> d, uint64_t at) {
    if (at + 12 > d.size()) return {};
    const uint8_t* const head = d.data() + at;
    const size_t tables = be16(head + 4);
    if (!tables || at + 12 + tables * 16 > d.size()) return {};
    // The face's directory, then its tables one after the other (in the file they are shared between faces, their
    // places counted from the file's start).
    size_t total = 12 + tables * 16;
    for (size_t i = 0; i < tables; ++i) {
        const uint8_t* const record = head + 12 + i * 16;
        const uint64_t offset = be32(record + 8), length = be32(record + 12);
        if (offset + length > d.size()) return {};
        total += (size_t(length) + 3) & ~size_t{3};
    }
    if (total > UINT32_MAX) return {};
    std::vector<uint8_t> out(total);
    std::copy_n(head, 12 + tables * 16, out.begin());
    size_t to = 12 + tables * 16;
    for (size_t i = 0; i < tables; ++i) {
        uint8_t* const record = out.data() + 12 + i * 16;
        const size_t offset = be32(record + 8), length = be32(record + 12);
        std::copy_n(d.begin() + std::ptrdiff_t(offset), length, out.begin() + std::ptrdiff_t(to));
        put_be32(record + 8, uint32_t(to));
        to += (length + 3) & ~size_t{3};
    }
    if (!is_sfnt(out)) out.clear();
    return out;
}
}  // namespace

bool font_has(std::span<const uint8_t> data, char32_t character, uint32_t face) {
    const Read read = [data](uint64_t at, std::span<uint8_t> into) {
        if (at > data.size() || into.size() > data.size() - at) return false;
        std::copy_n(data.begin() + std::ptrdiff_t(at), into.size(), into.begin());
        return true;
    };
    return map_has(character_map(read, face), character);
}

FoundFont search_fonts(std::span<const std::filesystem::path> folders, SharedFontType t, bool japanese) {
    namespace fs = std::filesystem;
    const uint8_t scripts = scripts_of(t, japanese);
    std::vector<std::pair<int, fs::path>> files;
    for (const fs::path& folder : folders) {
        std::error_code ec;
        fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec);
        for (; !ec && it != fs::recursive_directory_iterator() && files.size() < 20000; it.increment(ec)) {
            std::string extension = qilin::utf8_path(it->path().extension());
            for (char& c : extension) c = c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
            std::error_code file_error;
            if ((extension == ".ttf" || extension == ".otf" || extension == ".ttc" || extension == ".otc") &&
                it->is_regular_file(file_error))
                files.emplace_back(plainness(qilin::utf8_path(it->path().filename())), it->path());
        }
    }
    std::ranges::sort(files);  // (the plainest first, then by name: the same one each time)
    const std::u32string_view characters = needed(scripts);
    for (const auto& [away, file] : files) {
        std::ifstream f(file, std::ios::binary);
        const Read read = [&f](uint64_t at, std::span<uint8_t> into) {
            f.clear();
            return f.seekg(std::streamoff(at)) && f.read(reinterpret_cast<char*>(into.data()), std::streamsize(into.size()));
        };
        const uint32_t faces = f ? faces_of(read) : 0;
        const uint32_t first = faces >= 4 ? face_of(scripts) : 0;
        for (uint32_t k = 0; k < faces; ++k) {
            const uint32_t face = (first + k) % faces;
            const auto map = character_map(read, face);
            if (std::ranges::all_of(characters, [&](char32_t c) { return map_has(map, c); })) return {file, face};
        }
    }
    return {};
}

std::vector<std::filesystem::path> system_font_folders() {
    std::vector<std::filesystem::path> out;
    [[maybe_unused]] const auto below = [&](const char* variable, const char* folder) {  // (not on Android)
        if (auto p = qilin::rt::environment_path(variable); !p.empty()) out.push_back(p / folder);
    };
#if defined(_WIN32)
    below("WINDIR", "Fonts");
    below("LOCALAPPDATA", "Microsoft/Windows/Fonts");
#elif defined(__APPLE__)
    out = {"/System/Library/Fonts", "/Library/Fonts"};
    below("HOME", "Library/Fonts");
#elif defined(__ANDROID__)
    out = {"/system/fonts", "/product/fonts"};
#else
    // (The last ones: NixOS, and the host's from inside a Flatpak.)
    out = {"/usr/share/fonts", "/usr/local/share/fonts"};
    below("XDG_DATA_HOME", "fonts");
    below("HOME", ".local/share/fonts");
    below("HOME", ".fonts");
    out.insert(out.end(), {"/run/current-system/sw/share/X11/fonts", "/run/host/fonts", "/run/host/user-fonts"});
#endif
    return out;
}

std::array<bool, kSharedFontTypes> fonts_needed(const std::filesystem::path& romfs, const std::filesystem::path& mods) {
    std::array<bool, kSharedFontTypes> needed;
    needed.fill(true);
    std::error_code ec;
    const auto texts = romfs / "LocalizedData";
    if (romfs.empty() || !std::filesystem::is_directory(texts, ec)) return needed;
    if (!mods.empty() && std::filesystem::exists(mods, ec)) {
        size_t looked = 0;  // (a link in a mod may lead anywhere, back to the mods or to a whole drive: not all day)
        // mods/<name>/[romfs/]LocalizedData, a level or two more for one packed with folders around it.
        std::filesystem::recursive_directory_iterator it(mods, std::filesystem::directory_options::follow_directory_symlink, ec), end;
        while (!ec && it != end) {
            std::error_code entry;
            if (it->is_directory(entry)) {
                std::string name = qilin::utf8_path(it->path().filename());
                std::ranges::transform(name, name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; });
                if (name == "localizeddata") return needed;
            }
            if (++looked > 20000) return needed;
            if (it.depth() >= 6) it.disable_recursion_pending();
            it.increment(ec);
        }
        if (ec) return needed;
    }
    const auto has = [&](const char* folder) {
        std::error_code missing;
        const bool there = std::filesystem::exists(texts / folder, missing);
        return there || (missing && missing != std::errc::no_such_file_or_directory);
    };
    needed[size_t(SharedFontType::ChineseSimplified)] = needed[size_t(SharedFontType::ChineseSimplifiedExt)] = has("CNzh");
    needed[size_t(SharedFontType::ChineseTraditional)] = has("TWzh");
    needed[size_t(SharedFontType::Korean)] = has("KRko");
    return needed;
}

std::span<const char* const> system_font_candidates() { return kSystemFonts; }

FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs, const char* env_font, bool system,
                   bool japanese) {
    return find_font(t, dirs, env_font ? qilin::native_path(env_font) : std::filesystem::path{}, system, japanese);
}

FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs,
                   const std::filesystem::path& env_font, bool system, bool japanese,
                   std::span<const std::string> had) {
    FontFile f;
    const uint8_t scripts = scripts_of(t, japanese);
    // (A collection of the player's own: Noto Sans CJK's order of faces, the first where there is only one.)
    const uint32_t own_face = face_of(scripts);
    auto take = [&](const std::filesystem::path& p, uint32_t face = 0) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) return false;
        std::string source = qilin::utf8_path(p);
        // (Whatever it is called: under another name than .ttc every type got the face of the first one asked for.)
        if (face && is_collection(p)) source += " (face " + std::to_string(face) + ")";
        if (std::ranges::find(had, source) != had.end()) {
            f.source = std::move(source);
            return true;
        }
        f.ttf = font_bytes(p, face);
        if (f.ttf.empty()) {
            std::fprintf(stderr, "font: %s is not a TrueType, OpenType or BFTTF font\n", qilin::utf8_path(p).c_str());
            f.rejected.push_back(qilin::utf8_path(p));
            return false;
        }
        f.source = std::move(source);
        return true;
    };
    const std::string n = std::to_string(uint32_t(t));
    for (const std::filesystem::path& dir : dirs)
        if (take(dir / ("shared_" + n + ".ttf"), own_face) || take(dir / ("shared_" + n + ".otf"), own_face) ||
            take(dir / ("shared_" + n + ".ttc"), own_face) || take(dir / console_file_name(t)))
            return f;
    for (const std::filesystem::path& dir : dirs)
        if (take(dir / "shared.ttf", own_face) || take(dir / "shared.otf", own_face) || take(dir / "shared.ttc", own_face)) return f;
    if (!env_font.empty() && take(env_font, own_face)) return f;
    if (system) {
#if defined(_WIN32)
        if (const auto windows = qilin::rt::environment_path("WINDIR"); !windows.empty()) {
            for (const ScriptFont& s : kScriptFonts)
                if ((s.scripts & scripts) && take(windows / "Fonts" / s.file, s.face)) return f;
        }
#else
        for (const ScriptFont& s : kScriptFonts)
            if ((s.scripts & scripts) && take(std::filesystem::path(s.file), s.face)) return f;
#endif
        // None of those known by name: any other with the script's characters, before one without them (a page of boxes).
        if (scripts) {
            const FoundFont other = search_fonts(system_font_folders(), t, japanese);
            if (!other.file.empty() && take(other.file, other.face)) return f;
        }
#if defined(_WIN32)
        if (const auto windows = qilin::rt::environment_path("WINDIR"); !windows.empty())
            for (const char* p : system_font_candidates())
                if (take(windows / "Fonts" / std::filesystem::path(p).filename())) return f;
#endif
        for (const char* p : system_font_candidates())
            if (take(std::filesystem::path(p))) return f;
        if (!scripts) {
            const FoundFont other = search_fonts(system_font_folders(), t, japanese);
            if (!other.file.empty() && take(other.file, other.face)) return f;
        }
    }
    return f;  // (no font: its ttf is empty, with what was skipped)
}

std::array<uint8_t, kGuestHeader> guest_header(size_t font_size) {
    std::array<uint8_t, kGuestHeader> h{};
    put_le32(h.data(), kBfttfPlainMagic);
    put_be32(h.data() + 4, uint32_t(font_size));
    return h;
}

std::vector<uint8_t> guest_image(std::span<const uint8_t> ttf) {
    std::vector<uint8_t> out;
    if (ttf.size() > UINT32_MAX || ttf.size() > out.max_size() - kGuestHeader) return out;
    out.resize(kGuestHeader + ttf.size());
    const auto header = guest_header(ttf.size());
    std::copy(header.begin(), header.end(), out.begin());
    std::copy(ttf.begin(), ttf.end(), out.begin() + kGuestHeader);
    return out;
}

}  // namespace nx::font
