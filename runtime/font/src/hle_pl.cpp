// nn::pl's shared fonts, answered from fonts on the player's machine (shared_font.h).
//
// main imports GetSharedFontLoadState, GetSharedFontAddress and GetSharedFontSize; al::LayoutSystem::initEui polls
// the first until it says loaded, so every type answers "loaded" at once. A type with no font anywhere answers an
// empty font (and the log says where to put one): the text drawn with it is missing, the game goes on.
#include <array>
#include <cstring>
#include <mutex>

#include <nx/cpu.h>
#include <nx/runtime.h>

#include "nx/font/hle.h"
#include "nx/font/shared_font.h"
#include "qilin/rt/file.hpp"

namespace nx::font {

namespace {

struct GuestFont {
    bool done = false;
    uint64_t addr = 0;  // the font's first byte in guest memory
    uint64_t size = 0;
};

std::mutex g_lock;
std::vector<std::filesystem::path> g_dirs;
std::array<GuestFont, kSharedFontTypes> g_fonts{};

const GuestFont& guest_font(uint32_t type) {
    std::lock_guard lk(g_lock);
    GuestFont& g = g_fonts[type < kSharedFontTypes ? type : 0];
    if (g.done) return g;
    g.done = true;
    const auto t = SharedFontType(type < kSharedFontTypes ? type : 0);
    const FontFile f = find_font(t, g_dirs, qilin::rt::environment_path("TOAD_SHARED_FONT"));
    for (const std::string& bad : f.rejected)
        log("pl: %s is not a TrueType, OpenType or BFTTF font: skipped", bad.c_str());
    if (f.ttf.empty()) {
        log("pl: no font for shared font %u: put shared_%u.ttf (or shared.ttf, or the console's %s) in the fonts "
            "folder",
            type, type, console_file_name(t));
    } else {
        log("pl: shared font %u <- %s (%zu bytes)", type, f.source.c_str(), f.ttf.size());
    }
    const std::vector<uint8_t> image = guest_image(f.ttf);
    const uint64_t base = kernel_alloc(image.size(), 0x1000);
    std::memcpy(reinterpret_cast<void*>(base), image.data(), image.size());
    g.addr = base + kGuestHeader;
    g.size = f.ttf.size();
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

void set_font_dirs(std::vector<std::filesystem::path> dirs) {
    std::lock_guard lk(g_lock);
    g_dirs = std::move(dirs);
}

NX_HLE("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", get_load_state);
NX_HLE("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", get_address);
NX_HLE("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", get_size);

}  // namespace nx::font
