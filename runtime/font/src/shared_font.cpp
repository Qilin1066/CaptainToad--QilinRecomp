// Shared fonts from the player's machine (shared_font.h).
#include "nx/font/shared_font.h"

#include <array>
#include <bit>
#include <cstdio>
#include <fstream>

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
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const auto length = f.tellg();
    if (length < 8 || uint64_t(length) > UINT32_MAX || !f.seekg(0)) return {};
    std::vector<uint8_t> data(static_cast<size_t>(length));
    if (!f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return {};
    return data;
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

std::span<const char* const> system_font_candidates() { return kSystemFonts; }

FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs, const char* env_font, bool system) {
    return find_font(t, dirs, env_font ? qilin::native_path(env_font) : std::filesystem::path{}, system);
}

FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs,
                   const std::filesystem::path& env_font, bool system) {
    FontFile f;
    auto take = [&](const std::filesystem::path& p) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) return false;
        f.ttf = font_bytes(p);
        if (f.ttf.empty()) {
            std::fprintf(stderr, "font: %s is not a TrueType, OpenType or BFTTF font\n", qilin::utf8_path(p).c_str());
            f.rejected.push_back(qilin::utf8_path(p));
            return false;
        }
        f.source = qilin::utf8_path(p);
        return true;
    };
    const std::string n = std::to_string(uint32_t(t));
    for (const std::filesystem::path& dir : dirs)
        if (take(dir / ("shared_" + n + ".ttf")) || take(dir / ("shared_" + n + ".otf")) ||
            take(dir / console_file_name(t)))
            return f;
    for (const std::filesystem::path& dir : dirs)
        if (take(dir / "shared.ttf") || take(dir / "shared.otf")) return f;
    if (!env_font.empty() && take(env_font)) return f;
    if (system) {
#if defined(_WIN32)
        if (const auto windows = qilin::rt::environment_path("WINDIR"); !windows.empty()) {
            // Korean: Malgun Gothic, which every Windows has and which has Hangul (Arial and Segoe UI, the ones
            // below, have none: the game's Korean text was empty boxes).
            if (t == SharedFontType::Korean && take(windows / "Fonts" / "malgun.ttf")) return f;
            for (const char* p : system_font_candidates())
                if (take(windows / "Fonts" / std::filesystem::path(p).filename())) return f;
        }
#endif
        for (const char* p : system_font_candidates())
            if (take(std::filesystem::path(p))) return f;
    }
    return f;  // (no font: its ttf is empty, with what was skipped)
}

std::vector<uint8_t> guest_image(std::span<const uint8_t> ttf) {
    std::vector<uint8_t> out;
    if (ttf.size() > UINT32_MAX || ttf.size() > out.max_size() - kGuestHeader) return out;
    out.resize(kGuestHeader + ttf.size());
    put_le32(out.data(), kBfttfPlainMagic);
    put_be32(out.data() + 4, uint32_t(ttf.size()));
    std::copy(ttf.begin(), ttf.end(), out.begin() + kGuestHeader);
    return out;
}

}  // namespace nx::font
