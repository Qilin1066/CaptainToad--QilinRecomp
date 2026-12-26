// nn::pl's shared fonts, answered from fonts on the player's machine (shared_font.h).
//
// main imports GetSharedFontLoadState, GetSharedFontAddress and GetSharedFontSize; al::LayoutSystem::initEui polls
// the first until it says loaded, so every type answers "loaded" at once. A type with no font anywhere answers an
// empty font (and the log says where to put one): the text drawn with it is missing, the game goes on.
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include <nx/cpu.h>
#include <nx/runtime.h>

#include "nx/font/hle.h"
#include "nx/font/shared_font.h"
#include "qilin/rt/big_read.hpp"
#include "qilin/rt/file.hpp"

namespace nx::font {

namespace {

struct GuestFont {
    bool done = false;
    uint64_t addr = 0;  // the font's first byte in guest memory
    uint64_t size = 0;
    std::string source;
};

std::mutex g_lock;
std::vector<std::filesystem::path> g_dirs;
std::string (*g_language)() = nullptr;
std::array<GuestFont, kSharedFontTypes> g_fonts{};
std::array<bool, kSharedFontTypes> g_needed = [] {
    std::array<bool, kSharedFontTypes> all{};
    all.fill(true);
    return all;
}();

// The font for a type; one the game has no text for: the player's own if there is one, else the standard font.
FontFile look_for(uint32_t type, const std::vector<std::filesystem::path>& dirs, bool needed, bool for_japanese,
                  std::span<const std::string> had) {
    const auto own = qilin::rt::environment_path("TOAD_SHARED_FONT");
    if (needed) return find_font(SharedFontType(type), dirs, own, true, for_japanese, had);
    FontFile f = find_font(SharedFontType(type), dirs, own, false, for_japanese, had);
    if (!f.source.empty()) return f;
    FontFile standard = find_font(SharedFontType::Standard, dirs, own, true, for_japanese, had);
    standard.rejected.insert(standard.rejected.begin(), f.rejected.begin(), f.rejected.end());
    return standard;
}

bool japanese() { return g_language && g_language().starts_with("ja"); }

// The fonts read ahead (read_ahead): what each type's search found, until it is asked for.
struct Ahead {
    std::mutex lock;
    std::condition_variable changed;
    bool over = true;
    bool for_japanese = false;
    std::array<std::optional<FontFile>, kSharedFontTypes> found;
};
Ahead& ahead() {
    static Ahead& a = *new Ahead;  // (never destroyed: the program may end while the thread reads)
    return a;
}
constexpr uint32_t kAskedFor[] = {0, 1, 3, 4};  // in the game's order (5 is 0's file)

std::optional<FontFile> read_already(uint32_t type) {
    Ahead& a = ahead();
    std::unique_lock lk(a.lock);
    if (std::ranges::find(kAskedFor, type) == std::end(kAskedFor)) return std::nullopt;
    a.changed.wait(lk, [&] { return a.over || a.found[type]; });
    if (!a.found[type] || a.for_japanese != japanese()) return std::nullopt;
    std::optional<FontFile> f = std::move(a.found[type]);
    a.found[type].reset();
    return f;
}

const GuestFont& guest_font(uint32_t type) {
    std::lock_guard lk(g_lock);
    GuestFont& g = g_fonts[type < kSharedFontTypes ? type : 0];
    if (g.done) return g;
    g.done = true;
    const auto t = SharedFontType(type < kSharedFontTypes ? type : 0);
    // The same file for several types (one font in the folder, or one of the system's) is read once and once in the
    // game's memory, which only reads it. It was there up to six times, 23 MB each with macOS's Arial Unicode.
    std::vector<std::string> had;
    for (const GuestFont& other : g_fonts)
        if (&other != &g && other.addr && other.size) had.push_back(other.source);
    std::optional<FontFile> early = read_already(uint32_t(t));
    // (Known by name only, as another type's, and that one not asked for yet: read here after all.)
    if (early && early->ttf.empty() && std::ranges::find(had, early->source) == had.end()) early.reset();
    const FontFile f = early ? std::move(*early)
                             : look_for(uint32_t(t), g_dirs, g_needed[uint32_t(t)], japanese(), had);
    for (const std::string& bad : f.rejected)
        log("pl: %s is not a TrueType, OpenType or BFTTF font: skipped", bad.c_str());
    if (!f.source.empty())
        for (const GuestFont& other : g_fonts)
            if (&other != &g && other.addr && other.source == f.source) {
                log("pl: shared font %u <- %s, there already", type, f.source.c_str());
                g.addr = other.addr, g.size = other.size, g.source = other.source;
                return g;
            }
    if (f.ttf.empty()) {
        log("pl: no font for shared font %u: put shared_%u.ttf (or shared.ttf, or the console's %s) in the fonts "
            "folder",
            type, type, console_file_name(t));
    } else {
        log("pl: shared font %u <- %s (%zu bytes)", type, f.source.c_str(), f.ttf.size());
    }
    const auto header = guest_header(f.ttf.size());
    const uint64_t base = kernel_alloc(header.size() + f.ttf.size(), 0x1000);
    if (!base) {
        log("pl: no memory for shared font %u (%zu bytes): its text is missing", type, f.ttf.size());
        return g;
    }
    std::memcpy(reinterpret_cast<void*>(base), header.data(), header.size());
    if (!f.ttf.empty()) std::memcpy(reinterpret_cast<void*>(base + kGuestHeader), f.ttf.data(), f.ttf.size());
    g.addr = base + kGuestHeader;
    g.size = f.ttf.size();
    g.source = f.source;
    return g;
}

// nn::pl::GetSharedFontLoadState(SharedFontType) -> SharedFontLoadState
void get_load_state(CPU& c) {
    guest_font(uint32_t(c.x[0]));
    c.x[0] = uint32_t(LoadState::Loaded);
}
// nn::pl::GetSharedFontAddress(SharedFontType) -> const void*
void get_address(CPU& c) { c.x[0] = guest_font(uint32_t(c.x[0])).addr; }
// nn::pl::GetSharedFontSize(SharedFontType) -> size_t
void get_size(CPU& c) { c.x[0] = guest_font(uint32_t(c.x[0])).size; }

}  // namespace

void set_font_dirs(std::vector<std::filesystem::path> dirs, std::string (*language)()) {
    std::lock_guard lk(g_lock);
    g_language = language;
    g_dirs = std::move(dirs);
}

void set_fonts_needed(const std::array<bool, 6>& needed) {
    std::lock_guard lk(g_lock);
    g_needed = needed;
}

void read_ahead() {
    std::lock_guard outer(g_lock);
    Ahead& a = ahead();
    {
        std::lock_guard lk(a.lock);
        if (!a.over) return;
        a.over = false, a.for_japanese = japanese();
    }
    const auto read = [&a, dirs = g_dirs, needed = g_needed, ja = a.for_japanese] {
        std::vector<std::string> had;
        try {
            for (const uint32_t type : kAskedFor) {
                const qilin::rt::BigRead turn;
                FontFile f = look_for(type, dirs, needed[type], ja, had);
                if (!f.ttf.empty()) had.push_back(f.source);
                std::lock_guard lk(a.lock);
                a.found[type] = std::move(f);
                a.changed.notify_all();
            }
        } catch (const std::exception&) {  // (no memory: the game's own request says so, if it is still so then)
        }
        std::lock_guard lk(a.lock);
        a.over = true;
        a.changed.notify_all();
    };
    try {
        std::thread(read).detach();
    } catch (const std::system_error&) {
        std::lock_guard lk(a.lock);
        a.over = true;
    }
}

NX_HLE("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", get_load_state);
NX_HLE("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", get_address);
NX_HLE("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", get_size);

}  // namespace nx::font
