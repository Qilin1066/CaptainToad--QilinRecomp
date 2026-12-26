// The settings menu's texts in the player's language: English is written where it is said (menu.cpp) and is the key
// of the others (menu_phrases.inc). Main thread only.
#pragma once

#include <string>
#include <string_view>

namespace nx::settings {

// From now on in `language` (a code of kLanguages or a system's locale: "de", "es-419", "fr_CA.UTF-8"); one that has
// no texts is English. Returns the code in use ("de", "zh-Hant").
std::string_view speak(std::string_view language);
// What speak() would use, and whether its letters are beyond those of the menu's own font (Latin-1).
std::string_view spoken(std::string_view language);
bool needs_other_letters(std::string_view language);

// `english` in the language in use, or itself where it has no line. The text stays valid for good (an unknown one, as
// long as the argument). A format keeps its marks, so the compiler may check it by the English one.
#if defined(__GNUC__) || defined(__clang__)
[[gnu::format_arg(1)]]
#endif
const char* tr(const char* english);

// The same as an ImGui label, whose identity stays the English one: what is open and has the focus stays so when the
// language changes.
const char* L(const char* english);

// `english` with {0} and {1} filled in.
std::string filled(const char* english, std::string_view first, std::string_view second = {});

}  // namespace nx::settings
