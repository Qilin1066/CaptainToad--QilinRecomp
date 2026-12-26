// The console's shared system fonts (nn::pl), from fonts on the player's own machine.
//
// What the game needs (docs/engine-map.md, "Fonts"): al::LayoutSystem::initEui asks nn::pl for five shared fonts,
// types 0, 1, 3, 4 and 5 (standard, simplified Chinese, traditional Chinese, Korean, Nintendo extension: three
// orders of them by language), waits until each reports loaded, and hands each address and size to
// nn::font::TextureCache, which gives them to nn::fontll::ScalableFontEngine::LoadFont as TrueType (its "decode"
// step, for BFTTF, is skipped for these). nn::fontll itself is the SDK's, lifted with sdk: a rasteriser over the
// bytes, with nothing of the system behind it. So a font here is plain TrueType (or OpenType) bytes.
//
// Where they come from, in order, for type N:
//   1. the fonts folder(s) the runtime names (the data folder's "fonts"): shared_N.ttf / shared_N.otf;
//   2. there, the console's own file for that type as dumped from the player's console (BFTTF, decoded here);
//   3. there, shared.ttf / shared.otf (one font for every type);
//   4. TOAD_SHARED_FONT (a font file);
//   5. a font of the host system: for Chinese and Korean (and the standard font of a console set to Japanese) one that
//      has their characters where the system has it, often a face of a collection (.ttc);
//   6. where none of the fonts known by name is there: any font of the system's (or of the user's own) font folders that
//      has the characters, found by looking into them.
// Nothing of Nintendo's is in the repository.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace nx::font {

enum class SharedFontType : uint32_t {
    Standard = 0,
    ChineseSimplified = 1,
    ChineseSimplifiedExt = 2,
    ChineseTraditional = 3,
    Korean = 4,
    NintendoExt = 5,
};
inline constexpr uint32_t kSharedFontTypes = 6;

// nn::pl::SharedFontLoadState
enum class LoadState : uint32_t { Loading = 0, Loaded = 1 };

// The console's own file name for a type (its system archive's), e.g. "nintendo_udsg-r_std_003.bfttf".
const char* console_file_name(SharedFontType t);

// ---- BFTTF --------------------------------------------------------------------------------------------------
// The console keeps these fonts as BFTTF: an 8-byte header and the TrueType data, each 32-bit word XORed with a key
// taken big endian. The SDK's nn::fontll::ScalableFontEngineHelper::Decode (sdk+0x19da40 in 1.3.0) reads them so:
// word 0, byte-swapped and XORed with the key, is 0x7F9A0218; word 1 likewise is the size; a word 0 already equal to
// 0x18029A7F is plain (not encoded). Two keys: 0x49621806, and 0xA6018502 when word 0 is 0x1A879BD9.
// decode_bfttf also takes the same words with each one's bytes the other way round (the SDK form fails, the result
// is kept only if it is a font), since files dumped from the console are described both ways.
inline constexpr uint32_t kBfttfPlainMagic = 0x18029A7Fu;
inline constexpr uint32_t kBfttfKey = 0x49621806u;
inline constexpr uint32_t kBfttfKeyAlt = 0xA6018502u;

bool is_bfttf(std::span<const uint8_t> data);
// The TrueType bytes of a BFTTF (encoded or plain); nullopt when it is not one or its size is wrong.
std::optional<std::vector<uint8_t>> decode_bfttf(std::span<const uint8_t> data);
// A BFTTF of TrueType bytes, with `key` (tests; and the plain form when key is 0).
std::vector<uint8_t> encode_bfttf(std::span<const uint8_t> ttf, uint32_t key = kBfttfKey);

// Whether bytes look like an sfnt font (TrueType 0x00010000 or 'true', OpenType 'OTTO') with a sane table directory.
bool is_sfnt(std::span<const uint8_t> data);

// Face `face` (the last one, if it has fewer) of a TrueType collection ('ttcf') as a font of its own; empty when `data`
// isn't a collection or that face is damaged.
std::vector<uint8_t> collection_face(std::span<const uint8_t> data, uint32_t face);

// ---- finding the fonts ----------------------------------------------------------------------------------------

struct FontFile {
    std::vector<uint8_t> ttf;  // plain sfnt bytes; empty when none was found
    std::string source;        // the file it came from (for the log)
    std::vector<std::string> rejected;  // files with a font's name that aren't fonts (for the log: stderr isn't seen)
};

// `dirs`: the fonts folders to look in. `env_font`: TOAD_SHARED_FONT's value (nullptr: none). `system`: also try the
// host's own fonts. `japanese`: the console is set to Japanese (the standard font is then one with kana and kanji).
// `had`: sources the caller has already: one of them comes back by name alone, its file not read again.
FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs, const char* env_font,
                   bool system = true, bool japanese = false);
FontFile find_font(SharedFontType t, std::span<const std::filesystem::path> dirs,
                   const std::filesystem::path& env_font, bool system = true, bool japanese = false,
                   std::span<const std::string> had = {});
// Whether font bytes (an sfnt, or face `face` of a collection) have a character (their cmap, formats 4 and 12).
bool font_has(std::span<const uint8_t> data, char32_t character, uint32_t face = 0);
// The best font in `folders` (and the folders in them) with the characters type `t` is for: upright, of an ordinary
// weight, else whatever there is. An empty path: none.
struct FoundFont {
    std::filesystem::path file;
    uint32_t face = 0;
};
FoundFont search_fonts(std::span<const std::filesystem::path> folders, SharedFontType t, bool japanese = false);
// Where the host keeps its fonts and the user's.
std::vector<std::filesystem::path> system_font_folders();

// Which types the game has any text for. The game asks for all of them, but a Chinese or Korean font (some 20 MB each,
// read at every start and kept in the game's memory) only ever draws where the RomFS has that language's folder in
// LocalizedData, which the versions sold outside China haven't, or a mod brings texts of its own. Not sure: needed.
std::array<bool, kSharedFontTypes> fonts_needed(const std::filesystem::path& romfs, const std::filesystem::path& mods);

// The host fonts tried by name, per platform.
std::span<const char* const> system_font_candidates();

// What GetSharedFontAddress points at: the font after an 8-byte plain BFTTF header {0x18029A7F, size (big endian)},
// so a caller that decodes it anyway finds it plain. Returns the bytes to put in guest memory; the address the game
// gets is that memory's start + kGuestHeader.
inline constexpr size_t kGuestHeader = 8;
std::array<uint8_t, kGuestHeader> guest_header(size_t font_size);
std::vector<uint8_t> guest_image(std::span<const uint8_t> ttf);

}  // namespace nx::font
