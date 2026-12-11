// Shared fonts from the player's machine (shared_font.h).
#include "nx/font/shared_font.h"

#include <array>
#include <bit>
#include <cstdio>
#include <fstream>
#include <iterator>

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

// Which key a header's first word was made with; 0 when it is plain; nullopt when it is not a BFTTF.
std::optional<uint32_t> bfttf_key(std::span<const uint8_t> d) {
    if (d.size() < 8) return std::nullopt;
    const uint32_t w0 = le32(d.data());
    if (w0 == kBfttfPlainMagic) return 0u;
    const uint32_t key = w0 == 0x1A879BD9u ? kBfttfKeyAlt : kBfttfKey;
    if ((be32(d.data()) ^ key) != 0x7F9A0218u) return std::nullopt;
    return key;
}

std::vector<uint8_t> read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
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

// A file's font: sfnt as it is, BFTTF decoded; empty otherwise.
std::vector<uint8_t> font_bytes(const std::filesystem::path& p) {
    std::vector<uint8_t> d = read_file(p);
    if (d.empty()) return {};
    if (is_sfnt(d)) return d;
    if (auto ttf = decode_bfttf(d); ttf && is_sfnt(*ttf)) return std::move(*ttf);
    return {};
}

}  // namespace

const char* console_file_name(SharedFontType t) {
    const auto i = uint32_t(t);
    return i < kSharedFontTypes ? kConsoleNames[i] : "";
}

bool is_bfttf(std::span<const uint8_t> data) { return bfttf_key(data).has_value(); }

std::optional<std::vector<uint8_t>> decode_bfttf(std::span<const uint8_t> d) {
    const std::optional<uint32_t> key = bfttf_key(d);
    if (key) {  // the SDK's own reading
        const uint32_t size = *key ? be32(d.data() + 4) ^ *key : be32(d.data() + 4);
        if (size > d.size() - 8) return std::nullopt;
        std::vector<uint8_t> out(d.begin() + 8, d.begin() + 8 + std::ptrdiff_t(size));
        if (*key) {
            uint8_t k[4];
            put_be32(k, *key);
            for (size_t i = 0; i < out.size(); ++i) out[i] ^= k[i & 3];
        }
        return out;
    }
    // The same words read little endian, each XORed and then byte-swapped (how dumps of the console's archives are
    // read elsewhere); find_font keeps the result only if it is a font.
    if (d.size() < 8) return std::nullopt;
    const uint32_t k = le32(d.data()) ^ 0x7F9A0218u;
    if (k != kBfttfKey && k != kBfttfKeyAlt) return std::nullopt;
    const uint32_t size = std::byteswap(le32(d.data() + 4) ^ k);
    if (size > d.size() - 8) return std::nullopt;
    std::vector<uint8_t> out(((size_t(size) + 3) & ~size_t(3)), 0);
    for (size_t i = 0; i + 4 <= out.size() && 8 + i + 4 <= d.size(); i += 4)
        put_le32(out.data() + i, std::byteswap(le32(d.data() + 8 + i) ^ k));
    out.resize(size);
    return out;
}

std::vector<uint8_t> encode_bfttf(std::span<const uint8_t> ttf, uint32_t key) {
    std::vector<uint8_t> out(8 + ((ttf.size() + 3) & ~size_t(3)), 0);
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
    if (tables == 0 || tables > 64 || 12 + size_t(tables) * 16 > d.size()) return false;
    for (uint16_t i = 0; i < tables; ++i) {
        const uint8_t* rec = d.data() + 12 + size_t(i) * 16;
        const uint64_t off = be32(rec + 8), len = be32(rec + 12);
        if (off + len > d.size()) return false;
    }
    return true;
}

std::span<const char* const> system_font_candidates() { return kSystemFonts; }

FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs, const char* env_font, bool system) {
    FontFile f;
    auto take = [&](const std::filesystem::path& p) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) return false;
        f.ttf = font_bytes(p);
        if (f.ttf.empty()) {
            std::fprintf(stderr, "font: %s is not a TrueType, OpenType or BFTTF font\n", p.string().c_str());
            return false;
        }
        f.source = p.string();
        return true;
    };
    const std::string n = std::to_string(uint32_t(t));
    for (const std::filesystem::path& dir : dirs)
        if (take(dir / ("shared_" + n + ".ttf")) || take(dir / ("shared_" + n + ".otf")) ||
            take(dir / console_file_name(t)))
            return f;
    for (const std::filesystem::path& dir : dirs)
        if (take(dir / "shared.ttf") || take(dir / "shared.otf")) return f;
    if (env_font && *env_font && take(std::filesystem::path(env_font))) return f;
    if (system)
        for (const char* p : system_font_candidates())
            if (take(std::filesystem::path(p))) return f;
    return {};
}

std::vector<uint8_t> guest_image(std::span<const uint8_t> ttf) {
    std::vector<uint8_t> out(kGuestHeader + ttf.size());
    put_le32(out.data(), kBfttfPlainMagic);
    put_be32(out.data() + 4, uint32_t(ttf.size()));
    std::copy(ttf.begin(), ttf.end(), out.begin() + kGuestHeader);
    return out;
}

}  // namespace nx::font
