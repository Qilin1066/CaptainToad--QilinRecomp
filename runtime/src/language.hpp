#pragma once
// The pure parts of nn::settings' language (svc_settings.cpp): the Switch's language codes, a locale name mapped to
// the closest of them, and the region that goes with one. Apart from svc_settings.cpp so language_test reaches them
// without the runtime.
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace nx::lang {

// nn::settings::Language, in order: index -> LanguageCode.
inline constexpr std::array<const char*, 18> kLanguages = {"ja",    "en-US", "fr",      "de",      "it",     "es",
                                                           "zh-CN", "ko",    "nl",      "pt",      "ru",     "zh-TW",
                                                           "en-GB", "fr-CA", "es-419",  "zh-Hans", "zh-Hant", "pt-BR"};
inline constexpr size_t kAvailable1 = 15;  // GetAvailableLanguageCodes: the first 15 (before zh-Hans)

inline std::string lower(std::string s) {
    for (char& ch : s)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return s;
}

// A locale name ("en-GB", "en_US.UTF-8", "zh-Hant-TW", "pt_BR") to the Switch's closest language code.
inline std::string switch_language(const std::string& locale) {
    const std::string normalized = lower(locale);
    std::string_view tag(normalized);
    tag = tag.substr(0, tag.find_first_of(".@"));
    const auto next = [](std::string_view& text) {
        const auto end = text.find_first_of("-_");
        const auto part = text.substr(0, end);
        text = end == text.npos ? std::string_view{} : text.substr(end + 1);
        return part;
    };
    const auto lang = next(tag);
    std::string_view script, region;
    while (!tag.empty()) {
        const auto part = next(tag);
        if (part.size() <= 1) break;  // extensions and private-use tags cannot change the base locale
        const auto ascii_letter = [](char c) { return c >= 'a' && c <= 'z'; };
        const auto ascii_digit = [](char c) { return c >= '0' && c <= '9'; };
        if (script.empty() && part.size() == 4 && std::ranges::all_of(part, ascii_letter)) script = part;
        if (region.empty() && ((part.size() == 2 && std::ranges::all_of(part, ascii_letter)) ||
                               (part.size() == 3 && std::ranges::all_of(part, ascii_digit))))
            region = part;
    }
    if (lang == "ja") return "ja";
    if (lang == "en") {
        for (const char* r : {"gb", "au", "nz", "ie", "za", "in", "sg", "mt"})
            if (region == r) return "en-GB";
        return "en-US";
    }
    if (lang == "fr") return region == "ca" ? "fr-CA" : "fr";
    if (lang == "es") return region.empty() || region == "es" ? "es" : "es-419";
    if (lang == "pt") return region == "br" ? "pt-BR" : "pt";
    if (lang == "zh") {
        if (script == "hans") return "zh-Hans";
        return script == "hant" || region == "tw" || region == "hk" || region == "mo" ? "zh-Hant" : "zh-Hans";
    }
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

template <class Environment>
std::string_view posix_message_locale(Environment get) {
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"})
        if (const char* value = get(name); value && *value) return value;
    return {};
}

#if defined(__APPLE__)
// The system's preferred language (CoreFoundation; language_apple.cpp), empty if it names none. An app opened from
// the Finder or the Home Screen has no LANG to read.
std::string apple_preferred_language();
#endif

}  // namespace nx::lang
