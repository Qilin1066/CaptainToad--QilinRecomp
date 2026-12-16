#pragma once
// The pure parts of nn::settings' language (svc_settings.cpp): the Switch's language codes, a locale name mapped to
// the closest of them, and the region that goes with one. Apart from svc_settings.cpp so language_test reaches them
// without the runtime.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>

namespace nx::lang {

// nn::settings::Language, in order: index -> LanguageCode.
inline constexpr std::array<const char*, 18> kLanguages = {"ja",    "en-US", "fr",      "de",      "it",     "es",
                                                           "zh-CN", "ko",    "nl",      "pt",      "ru",     "zh-TW",
                                                           "en-GB", "fr-CA", "es-419",  "zh-Hans", "zh-Hant", "pt-BR"};
inline constexpr size_t kAvailable1 = 15;  // GetAvailableLanguageCodes: the first 15 (before zh-Hans)

inline std::string lower(std::string s) {
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// A locale name ("en-GB", "en_US.UTF-8", "zh-Hant-TW", "pt_BR") to the Switch's closest language code.
inline std::string switch_language(const std::string& locale) {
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

// nn::settings::RegionCode: 0 Japan, 1 USA, 2 Europe, 3 Australia, 4 Hong Kong/Taiwan/Korea, 5 China.
inline int32_t region_of(const std::string& lang) {
    if (lang == "ja") return 0;
    if (lang == "en-US" || lang == "fr-CA" || lang == "es-419" || lang == "pt-BR") return 1;
    if (lang == "ko" || lang.rfind("zh", 0) == 0) return 4;
    return 2;
}

#if defined(__APPLE__)
// The system's preferred language (CoreFoundation; language_apple.cpp), empty if it names none. An app opened from
// the Finder or the Home Screen has no LANG to read.
std::string apple_preferred_language();
#endif

}  // namespace nx::lang
