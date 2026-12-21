// Shared fonts without the game: BFTTF both ways and as the SDK's own decoder reads it, the sfnt check, the search
// order in a folder of made-up fonts, and the image put in guest memory.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <vector>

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
    f = find_font(SharedFontType::ChineseTraditional, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 8, "system font lookup uses the actual Windows directory");
    write(windows / "Fonts" / "malgun.ttf", tiny_font(5));
    f = find_font(SharedFontType::Korean, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 5, "Korean: Malgun Gothic first (Hangul)");
    f = find_font(SharedFontType::Standard, {}, nullptr, true);
    check(!f.ttf.empty() && f.ttf[28] == 8, "only for Korean");
    _wputenv_s(L"WINDIR", original_windir.c_str());
#endif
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
