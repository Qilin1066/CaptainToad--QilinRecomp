// The game's engine functions the runtime hooks or calls, per game version, by symbol name (docs/engine-map.md).
//
// main of 1.3.0 keeps its full symbol table (41,541 functions), so every site is found by its mangled name through
// the loader (nx::find_symbol). The table also records where 1.3.0 has each one, relative to main, and its size: a
// symbol found elsewhere means another build, and that site is left alone rather than patched blind.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace nx::game {

enum class Mechanism : uint8_t {
    FramePacing,    // the frame loop, the logic step, controller sampling, vsync
    Interpolation,  // what high frame rates interpolate: cameras, skeletons, per-frame graphics bookkeeping
    Resolution,     // frame buffer and render target sizes
    Aspect,         // projections: aspect ratio and field of view
    DepthOfField,
    Layout,         // HUD and menus (NintendoWare layouts on agl layers)
    CameraInput,    // the stick that turns the camera (mouse camera)
    Fonts,          // the shared system fonts
    Performance,    // game code the runtime does the same work as, faster
};
std::string_view mechanism_name(Mechanism m);

// What the runtime does with a site.
enum class Use : uint8_t {
    Override,  // replaced by a host function that calls the original (overrides.cpp)
    Call,      // called by an override
    Reference, // documented for later work; nothing installed
};

struct HookSite {
    const char* id;           // short, stable name ("procFrame")
    const char* symbol;       // mangled
    const char* pretty;       // demangled, for logs and docs
    Mechanism mechanism;
    Use use;
    uint64_t offset;          // main-relative address in this version
    uint32_t size;            // bytes
};

struct GameVersion {
    const char* name;         // "1.3.0"
    uint32_t version;         // the update's title version (196608 = 1.3.0)
    uint64_t text_size, ro_size;  // main's segment sizes: which build this table is for
    std::span<const HookSite> sites;
};

// The versions with a table (one: the AArch64 1.3.0; the base game 1.0.0 is an AArch32 program).
std::span<const GameVersion> versions();
// The table for main's segment sizes, or nullptr.
const GameVersion* version_for(uint64_t text_size, uint64_t ro_size);
const HookSite* find_site(const GameVersion& v, std::string_view id);

// A site resolved in the running game. `addr` is 0 when the symbol is missing; `matches` is false when it was found
// somewhere other than the table says (another build).
struct Resolved {
    const HookSite* site = nullptr;
    uint64_t addr = 0;
    bool matches = false;
};
using SymbolLookup = uint64_t (*)(const char* mangled);  // nx::find_symbol in the runtime
Resolved resolve(const HookSite& site, uint64_t main_base, SymbolLookup lookup);

}  // namespace nx::game
