// The console's language from the player's locale (runtime/src/language.hpp): every code the settings offer comes
// back as itself (the settings pass theirs through the same mapping), the computer's locale names map to the closest
// language the Switch has, and the region follows the language.
#include <cstdio>
#include <cstring>
#include <string>

#include "language.hpp"

namespace {

int failures = 0;

void expect(const std::string& got, const char* want, const char* from) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s -> %s, expected %s\n", from, got.c_str(), want);
        failures++;
    }
}

}  // namespace

int main() {
    using nx::lang::region_of;
    using nx::lang::switch_language;

    // The Switch's own codes are their own language, but the old Chinese ones, which are the newer codes'.
    for (const char* code : nx::lang::kLanguages) {
        const char* want = std::strcmp(code, "zh-CN") == 0 ? "zh-Hans" : std::strcmp(code, "zh-TW") == 0 ? "zh-Hant" : code;
        expect(switch_language(code), want, code);
    }
    // The settings' spelling, any case (nx/settings/settings.hpp's kLanguages).
    for (const char* code : {"en-US", "en-GB", "fr", "fr-CA", "de", "it", "es", "es-419", "nl", "pt", "pt-BR", "ru",
                             "ko", "zh-Hans", "zh-Hant", "ja"})
        expect(switch_language(nx::lang::lower(code)), code, code);

    // Locale names as Windows, POSIX and Apple systems give them.
    const struct {
        const char* locale;
        const char* language;
    } cases[] = {
        {"en_US.UTF-8", "en-US"}, {"en_GB.UTF-8", "en-GB"}, {"en-AU", "en-GB"},      {"en-CA", "en-US"},
        {"en", "en-US"},          {"fr_FR.UTF-8", "fr"},    {"fr-CA", "fr-CA"},      {"fr_BE", "fr"},
        {"de_DE@euro", "de"},     {"de-AT", "de"},          {"es_ES", "es"},         {"es", "es"},
        {"es-MX", "es-419"},      {"es_AR.UTF-8", "es-419"}, {"pt_PT", "pt"},        {"pt_BR.UTF-8", "pt-BR"},
        {"zh-Hans-CN", "zh-Hans"}, {"zh_CN.UTF-8", "zh-Hans"}, {"zh-Hant-TW", "zh-Hant"}, {"zh_HK", "zh-Hant"},
        {"zh-TW", "zh-Hant"},     {"ja_JP.UTF-8", "ja"},    {"ko-KR", "ko"},         {"nl_NL", "nl"},
        {"it_IT", "it"},          {"ru_RU.KOI8-R", "ru"},   {"sv_SE", "en-US"},      {"", "en-US"},
        {"en-US-x-gb", "en-US"},  {"fr-Latn-CA", "fr-CA"}, {"fr-FR-u-rg-cazzzz", "fr"}, {"es-fonipa", "es"},
        {"es-419-u-nu-latn", "es-419"}, {"pt-PT-x-br", "pt"}, {"zh-Hans-TW", "zh-Hans"}, {"zh-Hant-CN", "zh-Hant"},
    };
    for (const auto& c : cases) expect(switch_language(c.locale), c.language, c.locale);

    const auto selected = nx::lang::posix_message_locale([](std::string_view name) -> const char* {
        if (name == "LC_ALL") return "C";
        return "fr_CA.UTF-8";
    });
    expect(switch_language(std::string(selected)), "en-US", "an explicit C locale takes precedence");
    const auto fallback = nx::lang::posix_message_locale([](std::string_view name) -> const char* {
        if (name == "LC_ALL") return "";
        if (name == "LC_MESSAGES") return "fr_CA.UTF-8";
        return "en_GB.UTF-8";
    });
    expect(switch_language(std::string(fallback)), "fr-CA", "message locale takes precedence over LANG");

    // nn::settings::RegionCode: Japan 0, the Americas 1, Europe 2, Korea and the Chinese languages 4.
    const struct {
        const char* language;
        int region;
    } regions[] = {{"ja", 0},     {"en-US", 1}, {"fr-CA", 1}, {"es-419", 1}, {"pt-BR", 1},   {"en-GB", 2},
                   {"fr", 2},     {"de", 2},    {"es", 2},    {"it", 2},     {"nl", 2},      {"pt", 2},
                   {"ru", 2},     {"ko", 4},    {"zh-Hans", 4}, {"zh-Hant", 4}};
    for (const auto& r : regions)
        if (region_of(r.language) != r.region) {
            std::fprintf(stderr, "FAIL: region of %s is %d, expected %d\n", r.language, region_of(r.language), r.region);
            failures++;
        }

    if (failures) return 1;
    std::puts("language_test: ok");
    return 0;
}
