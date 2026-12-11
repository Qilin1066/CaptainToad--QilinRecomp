// nn::settings ("set"): the console's language and region. The language is the settings' (set_language), else
// TOAD_LANGUAGE, else the host's own locale mapped to the closest one the Switch has; the region follows from it.
// The game compares language codes with nn::settings::operator==(LanguageCode, Language), which asks this service
// for MakeLanguageCode: without it no language matches and the game falls back to Japanese.
#include <algorithm>
#include <array>
#include <cctype>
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
#include "process.hpp"

namespace nx {

namespace {

// nn::settings::Language, in order: index -> LanguageCode.
constexpr std::array<const char*, 18> kLanguages = {"ja",    "en-US", "fr",      "de",      "it",     "es",
                                                    "zh-CN", "ko",    "nl",      "pt",      "ru",     "zh-TW",
                                                    "en-GB", "fr-CA", "es-419",  "zh-Hans", "zh-Hant", "pt-BR"};
constexpr size_t kAvailable1 = 15;  // GetAvailableLanguageCodes: the first 15 (before zh-Hans)

std::mutex g_lock;
std::string g_language;  // set_language's; empty: TOAD_LANGUAGE or the host's

uint64_t code_of(const std::string& lang) {
    uint64_t code = 0;
    std::memcpy(&code, lang.data(), std::min<size_t>(lang.size(), 8));
    return code;
}

std::string lower(std::string s) {
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// A locale name ("en-GB", "en_US.UTF-8", "zh-Hant-TW", "pt_BR") to the Switch's closest language code.
std::string switch_language(const std::string& locale) {
    std::string l = lower(locale);
    if (const size_t dot = l.find_first_of(".@"); dot != std::string::npos) l.resize(dot);
    std::replace(l.begin(), l.end(), '_', '-');
    const std::string lang = l.substr(0, l.find('-'));
    const std::string rest = l.size() > lang.size() ? l.substr(lang.size()) : std::string();
    const auto has = [&](const char* part) { return rest.find(part) != std::string::npos; };
    if (lang == "ja") return "ja";
    if (lang == "en") {
        for (const char* r : {"-gb", "-au", "-nz", "-ie", "-za", "-in", "-sg", "-mt"})
            if (has(r)) return "en-GB";
        return "en-US";
    }
    if (lang == "fr") return has("-ca") ? "fr-CA" : "fr";
    if (lang == "es") return rest.empty() || has("-es") ? "es" : "es-419";
    if (lang == "pt") return has("-br") ? "pt-BR" : "pt";
    if (lang == "zh") return has("hant") || has("-tw") || has("-hk") || has("-mo") ? "zh-Hant" : "zh-Hans";
    for (const char* same : {"de", "it", "nl", "ru", "ko"})
        if (lang == same) return same;
    return "en-US";
}

std::string host_locale() {
#if defined(_WIN32)
    wchar_t name[LOCALE_NAME_MAX_LENGTH] = {};
    if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0) {
        std::string out;
        for (const wchar_t* p = name; *p; ++p) out += char(*p < 128 ? *p : '?');
        return out;
    }
    return {};
#else
    for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"})
        if (const char* v = std::getenv(var); v && *v && std::strcmp(v, "C") != 0 && std::strcmp(v, "POSIX") != 0)
            return v;
    return {};
#endif
}

// nn::settings::RegionCode: 0 Japan, 1 USA, 2 Europe, 3 Australia, 4 Hong Kong/Taiwan/Korea, 5 China.
int32_t region_of(const std::string& lang) {
    if (lang == "ja") return 0;
    if (lang == "en-US" || lang == "fr-CA" || lang == "es-419" || lang == "pt-BR") return 1;
    if (lang == "ko" || lang.rfind("zh", 0) == 0) return 4;
    return 2;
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
}

std::string language() {
    {
        std::lock_guard lk(g_lock);
        if (!g_language.empty()) return g_language;
    }
    if (const char* e = std::getenv("TOAD_LANGUAGE"); e && *e) return switch_language(e);
    static const std::string host = switch_language(host_locale());
    return host;
}

}  // namespace nx
