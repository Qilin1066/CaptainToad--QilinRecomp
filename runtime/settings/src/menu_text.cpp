#include "nx/settings/menu_text.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <unordered_map>

#include "qilin/fill.hpp"

namespace nx::settings {
namespace {

constexpr std::array<std::string_view, 12> kCodes = {"en", "de", "fr", "es", "it", "nl", "pt", "ru", "ja", "ko", "zh-Hans", "zh-Hant"};
constexpr size_t kFirstOther = 7;  // from here on: letters beyond the menu's own font
constexpr const char* kPhrases[][kCodes.size()] = {
#include "menu_phrases.inc"
};

// (The save question is put in the menu's words too, whichever thread asks it.)
std::atomic<size_t> g_language{0};

struct Said {
    const char* text;
    std::string label;  // text###english
};
// By the English text, for the language in use. (Node-based: the labels' addresses stay.)
std::unordered_map<std::string_view, Said>& said(size_t language) {
    static std::array<std::unordered_map<std::string_view, Said>, kCodes.size()> all;
    static std::array<std::once_flag, kCodes.size()> made;
    auto& map = all[language];
    std::call_once(made[language], [&] {
        for (const auto& phrase : kPhrases)
            map.emplace(phrase[0], Said{phrase[language], std::string(phrase[language]) + "###" + phrase[0]});
    });
    return map;
}
const Said* find(const char* english) {
    const size_t language = g_language;
    if (!language) return nullptr;
    const auto& map = said(language);
    const auto at = map.find(english);
    return at == map.end() ? nullptr : &at->second;
}

}  // namespace

static size_t place_of(std::string_view language) {
    if (language.size() < 2 || (language.size() > 2 && language[2] != '-' && language[2] != '_')) return 0;
    for (size_t i = 1; i < kCodes.size(); ++i) {
        if ((language[0] | 0x20) != kCodes[i][0] || (language[1] | 0x20) != kCodes[i][1]) continue;
        // Traditional Chinese by its script, or where it is written: "zh-Hant", "zh_TW.UTF-8", "zh-HK".
        if (kCodes[i] == "zh-Hans")
            for (const std::string_view mark : {"Hant", "TW", "HK", "MO"})
                if (language.find(mark) != language.npos) return i + 1;
        return i;
    }
    return 0;
}

std::string_view spoken(std::string_view language) { return kCodes[place_of(language)]; }
bool needs_other_letters(std::string_view language) { return place_of(language) >= kFirstOther; }

std::string_view speak(std::string_view language) {
    const size_t place = place_of(language);
    g_language = place;
    return kCodes[place];
}

const char* tr(const char* english) {
    const Said* s = find(english);
    return s ? s->text : english;
}

const char* L(const char* english) {
    const Said* s = find(english);
    return s ? s->label.c_str() : english;
}

std::string filled(const char* english, std::string_view first, std::string_view second) {
    return qilin::fill(tr(english), first, second);
}

}  // namespace nx::settings
