// nn::settings ("set"): the console's language and region. The language is the settings' (set_language), else
// TOAD_LANGUAGE, else the host's own locale mapped to the closest one the Switch has; the region follows from it.
// The game compares language codes with nn::settings::operator==(LanguageCode, Language), which asks this service
// for MakeLanguageCode: without it no language matches and the game falls back to Japanese.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "ipc.h"
#include "language.hpp"
#include "process.hpp"

namespace nx {

namespace {

using lang::kAvailable1;
using lang::kLanguages;
using lang::region_of;
using lang::switch_language;

std::mutex g_lock;
std::string g_language;  // set_language's; empty: TOAD_LANGUAGE or the host's
// set_language called (the settings, which have already taken TOAD_LANGUAGE under the command line): its "auto" is
// the computer's language, not TOAD_LANGUAGE's again (--language auto, or Auto in the menu, kept the variable's).
bool g_language_set = false;

uint64_t code_of(const std::string& lang) {
    uint64_t code = 0;
    std::memcpy(&code, lang.data(), std::min<size_t>(lang.size(), 8));
    return code;
}

std::string host_locale() {
#if defined(_WIN32)
    // Windows' display language first: the locale (GetUserDefaultLocaleName) is the player's formats for dates and
    // numbers, often another country's than the language Windows is shown in (English Windows set to Dutch or
    // German formats then played the game in Dutch or German).
    wchar_t name[LOCALE_NAME_MAX_LENGTH] = {};
    if (LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT), name, LOCALE_NAME_MAX_LENGTH, 0) > 0 ||
        GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0) {
        std::string out;
        for (const wchar_t* p = name; *p; ++p) out += char(*p < 128 ? *p : '?');
        return out;
    }
    return {};
#else
    for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"})
        if (const char* v = std::getenv(var); v && *v && std::strcmp(v, "C") != 0 && std::strcmp(v, "POSIX") != 0)
            return v;
#if defined(__APPLE__)
    // Opened from the Finder, the Dock or the Home Screen (or the launcher opened so), the game has no LANG: the
    // system's preferred language, rather than English whatever the player's.
    return lang::apple_preferred_language();
#else
    return {};
#endif
#endif
}

void write_codes(IpcCtx& c, size_t n, size_t available) {
    const Buffer out = c.out_buf(0);
    const size_t count = std::min({available, size_t(out.size / 8), n});
    for (size_t k = 0; k < count; ++k) {
        const uint64_t code = code_of(kLanguages[k]);
        std::memcpy(reinterpret_cast<void*>(out.addr + 8 * k), &code, 8);
    }
    c.push<int32_t>(int32_t(count));
}

std::shared_ptr<Service> settings_service(const char* name) {
    auto s = std::make_shared<Service>(name);
    s->cmds[0] = [](IpcCtx& c) { c.push<uint64_t>(code_of(language())); return 0u; };  // GetLanguageCode
    s->cmds[1] = [](IpcCtx& c) { write_codes(c, kLanguages.size(), kAvailable1); return 0u; };  // GetAvailableLanguageCodes
    s->cmds[2] = [](IpcCtx& c) {  // MakeLanguageCode(Language)
        const int32_t index = c.arg<int32_t>(0);
        if (index < 0 || size_t(index) >= kLanguages.size()) return 0x3c69u;  // (settings: invalid language)
        c.push<uint64_t>(code_of(kLanguages[size_t(index)]));
        return 0u;
    };
    s->cmds[3] = [](IpcCtx& c) { c.push<int32_t>(int32_t(kAvailable1)); return 0u; };  // GetAvailableLanguageCodeCount
    s->cmds[4] = [](IpcCtx& c) { c.push<int32_t>(region_of(language())); return 0u; };  // GetRegionCode
    s->cmds[5] = [](IpcCtx& c) { write_codes(c, kLanguages.size(), kLanguages.size()); return 0u; };  // ...Codes2
    s->cmds[6] = [](IpcCtx& c) { c.push<int32_t>(int32_t(kLanguages.size())); return 0u; };  // ...CodeCount2
    s->cmds[8] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // GetQuestFlag: not a demo unit
    return s;
}

ServiceRegistrar r_set("set", [] { return settings_service("set"); });

}  // namespace

void set_language(const std::string& code) {
    std::lock_guard lk(g_lock);
    g_language = code.empty() || code == "auto" ? std::string() : switch_language(code);
    g_language_set = true;
}

std::string language() {
    bool set = false;
    {
        std::lock_guard lk(g_lock);
        if (!g_language.empty()) return g_language;
        set = g_language_set;
    }
    if (const char* e = std::getenv("TOAD_LANGUAGE"); !set && e && *e) return switch_language(e);
    static const std::string host = switch_language(host_locale());
    return host;
}

}  // namespace nx
