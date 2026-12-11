// Looking sites up (hooks.h).
#include "nx/game/hooks.h"

namespace nx::game {

std::string_view mechanism_name(Mechanism m) {
    switch (m) {
    case Mechanism::FramePacing: return "frame pacing";
    case Mechanism::Interpolation: return "interpolation";
    case Mechanism::Resolution: return "resolution";
    case Mechanism::Aspect: return "aspect";
    case Mechanism::DepthOfField: return "depth of field";
    case Mechanism::Layout: return "layout";
    case Mechanism::CameraInput: return "camera input";
    case Mechanism::Fonts: return "fonts";
    case Mechanism::Performance: return "performance";
    }
    return "?";
}

const GameVersion* version_for(uint64_t text_size, uint64_t ro_size) {
    for (const GameVersion& v : versions())
        if (v.text_size == text_size && v.ro_size == ro_size) return &v;
    return nullptr;
}

const HookSite* find_site(const GameVersion& v, std::string_view id) {
    for (const HookSite& s : v.sites)
        if (id == s.id) return &s;
    return nullptr;
}

Resolved resolve(const HookSite& site, uint64_t main_base, SymbolLookup lookup) {
    Resolved r;
    r.site = &site;
    r.addr = lookup ? lookup(site.symbol) : 0;
    r.matches = r.addr != 0 && r.addr == main_base + site.offset;
    return r;
}

}  // namespace nx::game
