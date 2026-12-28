// Shared fonts without the game: BFTTF both ways and as the SDK's own decoder reads it, the sfnt check, the search
// order in a folder of made-up fonts, and the image put in guest memory.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "nx/font/shared_font.h"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

using namespace nx::font;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

// A smallest well-formed sfnt: the header, one table record, the table. `marker` tells fonts apart.
static std::vector<uint8_t> tiny_font(uint8_t marker, size_t extra = 0) {
    std::vector<uint8_t> f = {0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,  // 1 table
                              'n',  'a',  'm',  'e',  0,    0,    0,    0,    0,    0,    0,    28,   // offset 28
                              0,    0,    0,    4};                                                  // length 4
    f.insert(f.end(), {marker, 0x5A, 0xA5, 0x3C});
    f.insert(f.end(), extra, 0x77);
    return f;
}

// The SDK's nn::fontll::ScalableFontEngineHelper::Decode as lifted (sdk+0x19da40), instruction for instruction:
// returns the offset of the font in `d` after decoding it in place, or -1.
static long sdk_decode(std::vector<uint8_t>& d) {
    auto ld = [&](size_t o) { uint32_t v; std::memcpy(&v, d.data() + o, 4); return v; };
    auto st = [&](size_t o, uint32_t v) { std::memcpy(d.data() + o, &v, 4); };
    auto rev = [](uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); };
    if (d.size() < 8) return -1;
    const uint32_t w8 = ld(0);
    if (w8 == 0x18029A7Fu) return 8;
    const uint32_t key = w8 == 0x1A879BD9u ? 0xA6018502u : 0x49621806u;
    if ((key ^ rev(w8)) != 0x7F9A0218u) return -1;
    const uint32_t size = rev(ld(4)) ^ key;
    if (size > d.size()) return -1;
    st(0, 0x18029A7Fu);
    const uint32_t words = (size + 3) >> 2;
    for (uint32_t i = 0; i < words; ++i) st(8 + size_t(i) * 4, rev(rev(ld(8 + size_t(i) * 4)) ^ key));
    return 8;
}

// A font whose one table is a character map (format 4 or 12) with the characters given, each its own segment.
static std::vector<uint8_t> font_with(uint8_t marker, std::u32string characters, bool wide) {
    std::vector<uint8_t> f = {0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00};
    const auto put16 = [](std::vector<uint8_t>& to, uint32_t v) { to.push_back(uint8_t(v >> 8)), to.push_back(uint8_t(v)); };
    const auto put32 = [&](std::vector<uint8_t>& to, uint32_t v) { put16(to, v >> 16), put16(to, v & 0xFFFF); };
    std::ranges::sort(characters);
    std::vector<uint8_t> map;
    put16(map, 0), put16(map, 1), put16(map, 3), put16(map, wide ? 10 : 1), put32(map, 12);
    if (wide) {
        put16(map, 12), put16(map, 0), put32(map, uint32_t(16 + 12 * characters.size())), put32(map, 0);
        put32(map, uint32_t(characters.size()));
        uint32_t glyph = 1;
        for (const char32_t c : characters) put32(map, c), put32(map, c), put32(map, glyph++);
    } else {
        characters += char32_t(0xFFFF);
        const auto n = uint32_t(characters.size());
        put16(map, 4), put16(map, 16 + 8 * n), put16(map, 0), put16(map, 2 * n), put16(map, 0), put32(map, 0);
        for (const char32_t c : characters) put16(map, c);
        put16(map, 0);
        for (const char32_t c : characters) put16(map, c);
        uint32_t glyph = 1;
        for (const char32_t c : characters) put16(map, c == 0xFFFF ? 1 : (glyph++ - c) & 0xFFFF);
        for (uint32_t i = 0; i < n; ++i) put16(map, 0);
    }
    const auto record = [&](uint32_t tag, uint32_t at, uint32_t size) { put32(f, tag), put32(f, 0), put32(f, at), put32(f, size); };
    record(0x636D6170, 48, uint32_t(map.size()));  // 'cmap'
    record(0x6E616D65, 44, 4);                     // 'name'
    f.insert(f.end(), {marker, 0x5A, 0xA5, 0x3C});
    f.insert(f.end(), map.begin(), map.end());
    return f;
}

static void write(const std::filesystem::path& p, const std::vector<uint8_t>& d) {
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
}

int main() {
    const std::vector<uint8_t> font = tiny_font(1, 5);  // 37 bytes: not a whole number of words
    check(is_sfnt(font), "a font is an sfnt");
    check(!is_sfnt(std::vector<uint8_t>(40, 0)), "zeros are not");
    std::vector<uint8_t> broken = font;
    broken[27] = 200;  // the table runs past the end
    check(!is_sfnt(broken), "a table past the end is not");
    broken = font;
    broken[23] = 24;
    check(!is_sfnt(broken), "a table cannot start inside the directory");
    broken[23] = 29;
    check(!is_sfnt(broken), "an unaligned top-level table is invalid");
    constexpr uint32_t table_count = 65, directory_size = 12 + 16 * table_count;
    std::vector<uint8_t> large_directory(directory_size + table_count * 4, 0);
    large_directory[1] = 1;
    large_directory[5] = table_count;
    large_directory[6] = 4, large_directory[9] = 6, large_directory[11] = 16;
    for (uint32_t i = 0; i < table_count; ++i) {
        const size_t record = 12 + 16 * i;
        const uint32_t offset = directory_size + 4 * i;
        large_directory[record] = uint8_t('A' + i / 26), large_directory[record + 1] = uint8_t('A' + i % 26);
        large_directory[record + 2] = 'A', large_directory[record + 3] = 'A';
        large_directory[record + 10] = uint8_t(offset >> 8), large_directory[record + 11] = uint8_t(offset);
        large_directory[record + 15] = 4;
    }
    check(is_sfnt(large_directory), "a complete directory can contain more than 64 tables");

    for (uint32_t key : {kBfttfKey, kBfttfKeyAlt, 0u}) {
        const std::vector<uint8_t> b = encode_bfttf(font, key);
        check(is_bfttf(b), "encoded is BFTTF");
        const auto back = decode_bfttf(b);
        check(back && *back == font, "BFTTF round trip");
        std::vector<uint8_t> sdk = b;
        const long at = sdk_decode(sdk);
        check(at == 8 && std::memcmp(sdk.data() + 8, font.data(), font.size()) == 0,
              "the SDK's decoder reads what encode_bfttf writes");
    }
    const std::vector<uint8_t> enc = encode_bfttf(font);
    check(encode_bfttf(font, 1).empty(), "the writer refuses an unsupported encoding key");
    check(enc[0] == 0x36 && enc[1] == 0xF8 && enc[2] == 0x1A && enc[3] == 0x1E, "the header of the usual key");
    check(!decode_bfttf(font), "a plain font is not BFTTF");
    std::vector<uint8_t> short_one = enc;
    short_one.resize(20);
    check(!decode_bfttf(short_one), "a BFTTF shorter than its size is refused");

    // The other word order: each little-endian word XORed with the key, then byte-swapped.
    {
        std::vector<uint8_t> swapped(8 + ((font.size() + 3) & ~size_t(3)), 0);
        auto put = [&](size_t o, uint32_t v) { std::memcpy(swapped.data() + o, &v, 4); };
        auto rev = [](uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); };
        put(0, 0x7F9A0218u ^ kBfttfKey);
        put(4, rev(uint32_t(font.size())) ^ kBfttfKey);
        std::vector<uint8_t> padded = font;
        padded.resize(swapped.size() - 8, 0);
        for (size_t i = 0; i < padded.size(); i += 4) {
            uint32_t w;
            std::memcpy(&w, padded.data() + i, 4);
            put(8 + i, rev(w) ^ kBfttfKey);
        }
        const auto back = decode_bfttf(swapped);
        check(is_bfttf(swapped) && back && *back == font, "the byte-swapped word order is recognized and decoded");
        swapped.resize(8 + font.size());
        check(!decode_bfttf(swapped), "the last reversed word must be complete");
    }

    const std::vector<uint8_t> img = guest_image(font);
    check(img.size() == font.size() + kGuestHeader, "guest image: header and font");
    check(std::memcmp(img.data() + kGuestHeader, font.data(), font.size()) == 0, "guest image: the font after it");
    std::vector<uint8_t> img_sdk = img;
    check(sdk_decode(img_sdk) == 8, "guest image: the SDK's decoder sees it as plain");

    // A collection of two faces sharing no table: each comes out as a font of its own.
    std::vector<uint8_t> collection = {'t', 't', 'c', 'f', 0, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 20, 0, 0, 0, 52};
    for (const uint8_t marker : {uint8_t(11), uint8_t(12)}) {
        std::vector<uint8_t> one = tiny_font(marker);
        one[23] = uint8_t(collection.size() + 28);  // (its table's place counts from the file's start)
        collection.insert(collection.end(), one.begin(), one.end());
    }
    check(!is_sfnt(collection), "a collection is not a font itself");
    check(collection_face(collection, 0) == tiny_font(11) && collection_face(collection, 1) == tiny_font(12) &&
              collection_face(collection, 9) == tiny_font(12), "a collection's faces, the last for one it lacks");
    check(collection_face(font, 0).empty(), "a font is not a collection");
    for (size_t cut = 0; cut < 52; ++cut)
        check(collection_face(std::span(collection).first(cut), 0).empty(), "a cut collection is refused");
    auto wild = collection;
    wild[12] = 0xFF;
    check(collection_face(wild, 0).empty(), "a face past the end is refused");
    wild = collection;
    wild[8] = 0xFF;
    check(collection_face(wild, 0).empty(), "more faces than there is room for are refused");

    // Search order in a folder.
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("toad_font_test-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path dirs[] = {dir};
    check(find_font(SharedFontType::Korean, dirs, nullptr, false).ttf.empty(), "an empty folder has nothing");
    write(dir / "shared.ttf", tiny_font(9));
    FontFile f = find_font(SharedFontType::Korean, dirs, nullptr, false);
    check(!f.ttf.empty() && f.ttf[28] == 9, "shared.ttf for every type");
    write(dir / console_file_name(SharedFontType::Korean), encode_bfttf(tiny_font(4)));
    f = find_font(SharedFontType::Korean, dirs, nullptr, false);
    check(!f.ttf.empty() && f.ttf[28] == 4, "the console's own file, decoded, before shared.ttf");
    write(dir / "shared_4.ttf", tiny_font(44));
    f = find_font(SharedFontType::Korean, dirs, nullptr, false);
    check(!f.ttf.empty() && f.ttf[28] == 44, "shared_4.ttf first");
    const std::string had[] = {f.source};
    const FontFile again = find_font(SharedFontType::Korean, dirs, std::filesystem::path{}, false, false, had);
    check(again.source == f.source && again.ttf.empty(), "a file the caller has already is named, not read again");
    write(dir / "shared_0.ttf", std::vector<uint8_t>(64, 0xEE));
    f = find_font(SharedFontType::Standard, dirs, nullptr, false);
    check(!f.ttf.empty() && f.ttf[28] == 9, "a file that is not a font is passed over");
    check(f.rejected.size() == 1 && f.rejected[0] == qilin::utf8_path(dir / "shared_0.ttf"),
          "and named, for the log");
    const std::filesystem::path env = dir / "env.ttf";
    write(env, tiny_font(7));
    std::filesystem::remove(dir / "shared.ttf");
    f = find_font(SharedFontType::ChineseTraditional, dirs, env.string().c_str(), false);
    check(!f.ttf.empty() && f.ttf[28] == 7, "TOAD_SHARED_FONT after the folder");
    const auto unicode = dir / u8"\u65e5\u672c\u8a9e.ttf";
    write(unicode, tiny_font(6));
    const std::string utf8 = qilin::utf8_path(unicode);
    f = find_font(SharedFontType::ChineseTraditional, dirs, utf8.c_str(), false);
    check(!f.ttf.empty() && f.ttf[28] == 6 && f.source == utf8, "a UTF-8 font path and source name round trip");
#if defined(_WIN32)
    const auto original_font = qilin::rt::environment_path("TOAD_SHARED_FONT");
    _wputenv_s(L"TOAD_SHARED_FONT", unicode.c_str());
    f = find_font(SharedFontType::ChineseTraditional, dirs, qilin::rt::environment_path("TOAD_SHARED_FONT"), false);
    check(!f.ttf.empty() && f.ttf[28] == 6 && f.source == utf8, "native Windows environment font paths keep Unicode");
    _wputenv_s(L"TOAD_SHARED_FONT", original_font.c_str());

    const auto original_windir = qilin::rt::environment_path("WINDIR");
    const auto windows = dir / "Alternate Windows";
    std::filesystem::create_directories(windows / "Fonts");
    write(windows / "Fonts" / "arialuni.ttf", tiny_font(8));
    _wputenv_s(L"WINDIR", windows.c_str());
    const auto original_local = qilin::rt::environment_path("LOCALAPPDATA");  // (the player's own fonts)
    _wputenv_s(L"LOCALAPPDATA", windows.c_str());
    f = find_font(SharedFontType::ChineseTraditional, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 8, "system font lookup uses the actual Windows directory");
    write(windows / "Fonts" / "malgun.ttf", tiny_font(5));
    f = find_font(SharedFontType::Korean, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 5, "Korean: Malgun Gothic first (Hangul)");
    f = find_font(SharedFontType::Standard, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 8, "only for Korean");
    write(windows / "Fonts" / "msyh.ttc", collection);
    write(windows / "Fonts" / "YuGothM.ttc", collection);
    f = find_font(SharedFontType::ChineseSimplified, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 11, "simplified Chinese: YaHei's first face");
    f = find_font(SharedFontType::Standard, {}, nullptr, true, true);
    check(!f.ttf.empty() && f.ttf[28] == 11, "a Japanese console's standard font has kana");
    _wputenv_s(L"WINDIR", original_windir.c_str());
    _wputenv_s(L"LOCALAPPDATA", original_local.c_str());
#endif
    {
        // The characters a font has, and a folder of fonts looked through for them.
        const std::u32string korean = U"\uAC00\uB05D\uD55C", kana = U"\u3042\u30A2\u8AAD\u7D42";
        for (const bool wide : {false, true}) {
            const auto one = font_with(1, korean, wide);
            check(is_sfnt(one) && font_has(one, 0xAC00) && font_has(one, 0xD55C) && !font_has(one, 0xAC01) &&
                      !font_has(one, 'A') && !font_has(one, 0x10FFFF), "a font's character map is read");
            auto short_table = one;
            --short_table[27];  // Shorten the cmap table directory entry, leaving the trailing file bytes intact.
            check(is_sfnt(short_table) && !font_has(short_table, 0xD55C),
                  "character maps cannot borrow bytes beyond the table's declared length");
            short_table[27] = 4;  // Header only. The encoding record now sits outside the cmap table.
            check(!font_has(short_table, 0xAC00), "encoding records must fit inside the cmap table");
            for (size_t cut = 0; cut < one.size(); ++cut) (void)font_has(std::span(one).first(cut), 0xD55C);
        }
        auto indexed = font_with(1, U"A", false);
        constexpr size_t format4 = 48 + 12;
        indexed[format4 + 3] += 6;
        indexed[27] += 6;                         // the cmap table length
        indexed[format4 + 15] = 'C';              // the first segment covers A through C
        indexed[format4 + 24] = 0xff;
        indexed[format4 + 25] = 0xff;             // idDelta = -1
        indexed[format4 + 29] = 4;                // idRangeOffset points to the appended glyph array
        indexed.insert(indexed.end(), {0, 1, 0, 2, 0, 0});
        check(is_sfnt(indexed) && !font_has(indexed, 'A') && font_has(indexed, 'B') && !font_has(indexed, 'C'),
              "format 4 counts a glyph only after applying idDelta and leaves zero entries missing");
        check(!font_has(tiny_font(1), 'A'), "a font without a map has no characters");
        const auto fonts = dir / "Some System" / "fonts";
        std::filesystem::create_directories(fonts / "deep" / "er");
        write(fonts / "A Hangul Bold Italic.TTF", font_with(21, korean, false));
        write(fonts / "deep" / "er" / "z-hangul-regular.otf", font_with(22, korean, true));
        write(fonts / "Plain Regular.ttf", font_with(23, U"Aez\u00E9\u0416", false));
        write(fonts / "broken.ttf", std::vector<uint8_t>(500, 0xFF));
        const std::filesystem::path folders[] = {dir / "not there", fonts};
        check(search_fonts(folders, SharedFontType::Korean).file.filename() == "z-hangul-regular.otf",
              "a Korean font is found by its characters, the plain one first");
        check(search_fonts(folders, SharedFontType::Standard).file.filename() == "Plain Regular.ttf", "and a western one");
        check(search_fonts(folders, SharedFontType::Standard, true).file.empty(), "none with kana: none named");
        write(fonts / "kana.ttf", font_with(24, kana, false));
        check(search_fonts(folders, SharedFontType::Standard, true).file.filename() == "kana.ttf", "one with kana");
    }
    {
        // Chinese and Korean fonts only where there is such text.
        const auto romfs = dir / "romfs", mods = dir / "mods";
        const auto all = std::array{true, true, true, true, true, true};
        check(fonts_needed(romfs, mods) == all && fonts_needed({}, {}) == all, "an unknown RomFS: every font");
        std::filesystem::create_directories(romfs / "LocalizedData" / "USen");
        check(fonts_needed(romfs, mods) == std::array{true, false, false, false, false, true}, "a western RomFS: no CJK font");
        std::filesystem::create_directories(romfs / "LocalizedData" / "KRko");
        check(fonts_needed(romfs, mods) == std::array{true, false, false, false, true, true}, "one with Korean");
        std::filesystem::create_directories(mods / "Skin" / "romfs" / "ObjectData");
        check(!fonts_needed(romfs, mods)[1], "a mod without texts changes nothing");
        std::filesystem::create_directories(mods / "Language" / "romfs" / "localizeddata" / "USen");
        check(fonts_needed(romfs, mods) == all, "one with texts: every font");
        // As a download for the console's custom firmware has it, a folder more around it or not.
        for (const char* packed : {"atmosphere", "Language v2/atmosphere"}) {
            std::filesystem::remove_all(mods / "Language");
            check(fonts_needed(romfs, mods) != all, "without it");
            std::filesystem::create_directories(mods / "Language" / packed / "contents" / "01009BF0072D4000" / "romfs" / "LocalizedData");
            check(fonts_needed(romfs, mods) == all, "one with texts, deep in its folders");
        }
    }
    {
        // A font with a table on an odd place is put in order, not refused.
        auto odd = tiny_font(31);
        odd.insert(odd.begin() + 28, 0x00);
        odd[23] = 29;
        check(!is_sfnt(odd), "a table on an odd place");
        const auto odd_file = dir / "odd.ttf";
        write(odd_file, odd);
        const auto packed = find_font(SharedFontType::Standard, {}, odd_file, false);
        check(is_sfnt(packed.ttf) && packed.ttf[28] == 31, "is moved to an even one");
    }
    {
        // A collection under a font's name: each type gets its own face of it, not all of them the first's.
        const auto named = dir / "collection.ttf";
        write(named, collection);
        const auto first = find_font(SharedFontType::Standard, {}, named, false);
        const std::string seen[] = {first.source};
        const auto second = find_font(SharedFontType::Korean, {}, named, false, false, seen);
        check(!first.ttf.empty() && !second.ttf.empty() && second.source != first.source && second.ttf[28] != first.ttf[28],
              "a collection by another name gives each type its face");
#if defined(_WIN32)
        const HANDLE held = CreateFileW(named.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold the player's font");
        std::thread letting_go([held] { Sleep(150), CloseHandle(held); });
        const auto waited = find_font(SharedFontType::Korean, {}, named, false, false, seen);
        letting_go.join();
        check(waited.source == second.source && waited.ttf == second.ttf, "a font held for a moment is waited for, not passed over");
#endif
    }
    {
        const std::filesystem::path shared[] = {dir / "shared-collection"};
        std::filesystem::create_directory(shared[0]);
        for (const char* name : {"shared.ttf", "shared.otf", "shared_4.ttf", "shared_4.otf"}) {
            const auto path = shared[0] / name;
            write(path, collection);
            const std::string first_face[] = {qilin::utf8_path(path)};
            const FontFile korean = find_font(SharedFontType::Korean, shared, std::filesystem::path{}, false, false, first_face);
            check(korean.ttf == tiny_font(12) && korean.source != first_face[0],
                  "a shared collection named .ttf or .otf picks the script's face even if the first face is cached");
            const std::string cached[] = {korean.source};
            const FontFile reused = find_font(SharedFontType::Korean, shared, std::filesystem::path{}, false, false, cached);
            check(!reused.source.empty() && reused.source == korean.source && reused.ttf.empty(),
                  "the same shared collection face can be reused by its source name");
            std::filesystem::remove(path);
        }
    }
    std::filesystem::remove_all(dir);

    check(std::strcmp(console_file_name(SharedFontType::Standard), "nintendo_udsg-r_std_003.bfttf") == 0,
          "console file names");
    check(!system_font_candidates().empty(), "a host font to fall back to");

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("font_test: ok\n");
    return 0;
}
