// The settings menu (menu.hpp). Runtime code: no std::format.
#include "nx/settings/menu.hpp"

#include "nx/settings/menu_text.hpp"

#include <exception>
#include <utility>
#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <cmath>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "nx/font/shared_font.h"
#include "nx/game/overrides.h"
#include "nx/game/view.h"
#include "nx/hid/hid.hpp"
#include "nx/settings/apply.hpp"
#include "nx/settings/needs.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/game_mode.hpp"
#include "qilin/host/screen_dark.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"

namespace nx::settings {
namespace host = qilin::host;

namespace {

constexpr uint64_t kHintMs = 8000;     // how long the hint shows at the start
constexpr uint64_t kSaveMs = 2000;     // from the last change to its writing while the menu is open
constexpr uint64_t kCaptureMs = 6000;  // how long a control waits to be pressed
#if defined(__ANDROID__)
constexpr const char* kHint = "Back (controller: Back + Start): settings";
constexpr const char* kCloseLabel = "Close";
#elif defined(QILIN_IOS)
constexpr const char* kHint = "The button at the top of the picture (controller: Back + Start): settings";
constexpr const char* kCloseLabel = "Close";
#else
constexpr const char* kHint = "F1 or Esc (controller: Back + Start): settings";
constexpr const char* kCloseLabel = "Close (Esc)";
#endif
constexpr float kFontSize = 13.0f;  // before its scale (Dear ImGui's own font's)
constexpr uint32_t kMouseBits = host::kPadClick | host::kPadMouseRight | host::kPadMouseMiddle;

// ImGui's Vulkan backend loads its functions through volk's loader.
VkInstance g_instance = VK_NULL_HANDLE;
PFN_vkVoidFunction load(const char* name, void*) { return vkGetInstanceProcAddr(g_instance, name); }
void check(VkResult r) {
    if (r < 0) qilin::host::note("settings menu: Vulkan error %d", int(r));
}

uint32_t lowest_bit(uint32_t v) { return v & (~v + 1); }

float window_dpi(SDL_Window* window) {
    float dpi = SDL_GetWindowDisplayScale(window);
    // ImGui's framebuffer scale already accounts for physical pixels per window coordinate.
    const float density = SDL_GetWindowPixelDensity(window);
    if (std::isfinite(density) && density > 0.0f) dpi /= density;
    if (!std::isfinite(dpi) || dpi <= 0.0f) return 1.0f;
#if defined(QILIN_IOS)
    dpi = std::max(1.0f, dpi);
#endif
    return dpi;
}

// What the player's pad prints on a button, by its face buttons' letters (Display::face_labels): those of a Nintendo
// or a PlayStation pad, where they aren't an Xbox pad's (the settings' own names). Null: as the settings name it.
const char* printed_name(uint32_t button, const std::array<host::FaceLabel, 4>& labels) {
    using F = host::FaceLabel;
    struct Name {
        uint32_t button;
        const char *nintendo, *playstation;
    };
    static constexpr Name kNames[] = {
        {host::kPadLB, "L", "L1"},         {host::kPadRB, "R", "R1"},        {host::kPadLT, "ZL", "L2"},
        {host::kPadRT, "ZR", "R2"},        {host::kPadBack, "-", "Share"},   {host::kPadStart, "+", "Options"},
        {host::kPadGuide, "Home", "PS"},   {host::kPadMisc, "Capture", nullptr},
        {host::kPadA, nullptr, "Cross"},   {host::kPadB, nullptr, "Circle"}, {host::kPadX, nullptr, "Square"},
        {host::kPadY, nullptr, "Triangle"}};
    const bool nintendo = labels == std::array{F::b, F::a, F::y, F::x};
    const bool playstation = std::ranges::all_of(labels, [](F l) { return l == F::other; });
    if (nintendo || playstation)
        for (const Name& n : kNames)
            if (n.button == button)
                if (const char* name = nintendo ? n.nintendo : n.playstation) return name;
    if (!host::lettered_faces(labels)) return nullptr;
    constexpr uint32_t places[4] = {host::kPadA, host::kPadB, host::kPadX, host::kPadY};
    constexpr const char* letters[] = {"?", "A", "B", "X", "Y"};
    for (size_t i = 0; i < 4; ++i)
        if (button == places[i]) return letters[static_cast<size_t>(labels[i])];
    return nullptr;
}
// A text of the menu's that names an Xbox pad's buttons, with the player's pad's.
std::string pad_words(const char* text, const std::array<host::FaceLabel, 4>& labels) {
    std::string said = text;
    const auto put = [&](std::string_view xbox, const std::string& own) {
        if (const size_t at = said.find(xbox); at != std::string::npos) said.replace(at, xbox.size(), own);
    };
    if (const char *back = printed_name(host::kPadBack, labels), *start = printed_name(host::kPadStart, labels); back && start)
        put("Back + Start", *back == '-' ? "\"-\" + \"+\"" : std::string(back) + " + " + start);
    if (const char *left = printed_name(host::kPadLB, labels), *right = printed_name(host::kPadRB, labels); left && right)
        put("LB", left), put("RB", right);
    return said;
}

// The keys SDL names in English on every keyboard: as they are called in the menu's language, and an arrow as an arrow.
const char* key_name(SDL_Scancode place) {
    switch (place) {
        case SDL_SCANCODE_SPACE: return tr("Space");
        case SDL_SCANCODE_RETURN: return tr("Enter");
        case SDL_SCANCODE_UP: return tr("Arrow up");
        case SDL_SCANCODE_DOWN: return tr("Arrow down");
        case SDL_SCANCODE_LEFT: return tr("Arrow left");
        case SDL_SCANCODE_RIGHT: return tr("Arrow right");
        case SDL_SCANCODE_LSHIFT: return tr("Left Shift");
        case SDL_SCANCODE_RSHIFT: return tr("Right Shift");
        case SDL_SCANCODE_LCTRL: return tr("Left Ctrl");
        case SDL_SCANCODE_RCTRL: return tr("Right Ctrl");
        case SDL_SCANCODE_LALT: return tr("Left Alt");
        case SDL_SCANCODE_RALT: return tr("Right Alt");
        default: return nullptr;
    }
}

// A binding as the menu shows it, a key as the keyboard's layout labels it (the settings keep SDL's name for the
// key's place: the key labelled A on a French keyboard is "Q"). The layout's label where the menu's font has it
// (Latin-1, and those of the language in use), else SDL's name. A face button as the player's pad prints it (`labels`, Display::face_labels): the
// settings name them by place, as an Xbox pad does, so a Switch Pro Controller's A (its right button) is "pad:B".
std::string input_label(const Binding& b, const std::array<host::FaceLabel, 4>& labels) {
    if (b.kind == Binding::kPad)
        if (const char* printed = printed_name(b.pad, labels)) return std::string("Pad ") + printed;
    if (b.kind != Binding::kKey) return binding_label(b);
    const SDL_Scancode place = SDL_GetScancodeFromName(b.key.c_str());
    if (const char* name = key_name(place)) return name;
    const char* label = place == SDL_SCANCODE_UNKNOWN ? nullptr : SDL_GetKeyName(SDL_GetKeyFromScancode(place, SDL_KMOD_NONE, false));
    if (!label || !*label) return tr(binding_label(b).c_str());  // (the mouse's: said in the menu's language)
    for (const char* at = label; *at;)
        if (const Uint32 letter = SDL_StepUTF8(&at, nullptr); letter > 0xFF && !ImGui::GetFont()->IsGlyphInFont(ImWchar(letter)))
            return binding_label(b);
    return label;
}

// The widest text beside a field on each page, as the last frame drew it: field_width() leaves it room.
float widest_label[5] = {};
float* page_widest = &widest_label[0];
// L(), for a field with its text on the right.
// Where too little of the line would be left for the field (a phone, large letters) the text goes on lines of its own above it.
const char* F(const char* label) {
    const float room = ImGui::GetContentRegionAvail().x;
    if (ImGui::CalcTextSize(tr(label)).x + ImGui::GetStyle().ItemInnerSpacing.x > 0.5f * room) {
        ImGui::TextWrapped("%s", tr(label));
        ImGui::SetNextItemWidth(room);
        const char* const text = L(label);
        const char* const id = std::strstr(text, "###");
        static std::string bare;  // (English has no "###" of its own: the name is the item's)
        return id ? id : (bare = std::string("###") + label).c_str();
    }
    // (Within a section of its own a field starts further in: the text beside it ends that much later.)
    *page_widest = std::max(*page_widest, ImGui::CalcTextSize(tr(label)).x + ImGui::GetCursorPosX() - ImGui::GetCursorStartPos().x);
    return L(label);
}
// ImGui's own two thirds of the window, less where a text beside a field would run off its edge (a phone, a small window).
float field_width(float widest) {
    const float room = ImGui::GetContentRegionAvail().x;
    return std::max(1.0f, std::min(room * 0.65f, std::max(room * 0.3f, room - widest - ImGui::GetStyle().ItemInnerSpacing.x)));
}
// A tick box, its text on more lines where one is too long for the window (a phone with large letters).
// `box` draws ImGui's own box with the label it is given.
bool wrapped_box(const char* label, auto&& box, auto&& press) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float room = ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - style.ItemInnerSpacing.x;
    if (ImGui::CalcTextSize(tr(label)).x <= room) return box(L(label));
    ImGui::BeginGroup();  // (one item to what follows: the explanation comes over the text too)
    bool changed = box((std::string("###") + label).c_str());
    ImGui::SameLine(0, style.ItemInnerSpacing.x);
    // The text works as the box does: when it is let go, so not under a finger that scrolls. (The keyboard has the box.)
    const ImVec2 at = ImGui::GetCursorPos();
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    if (ImGui::InvisibleButton((std::string("text###text ") + label).c_str(), ImGui::CalcTextSize(tr(label), nullptr, false, std::max(1.0f, room))))
        press(), changed = true;
    ImGui::PopItemFlag();
    ImGui::SetCursorPos(at);
    ImGui::TextUnformatted(tr(label));  // (the page wraps it)
    ImGui::EndGroup();
    return changed;
}
bool tick_box(const char* label, bool* on) {
    return wrapped_box(label, [&](const char* name) { return ImGui::Checkbox(name, on); }, [&] { *on = !*on; });
}
void choice_box(const char* label, int& value, int own) {
    wrapped_box(label, [&](const char* name) { return ImGui::RadioButton(name, &value, own); }, [&] { value = own; });
}
// A button, the same.
bool wide_button(const char* label) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float room = ImGui::GetContentRegionAvail().x, wrap = std::max(1.0f, room - 2 * style.FramePadding.x);
    if (ImGui::CalcTextSize(tr(label)).x <= wrap) return ImGui::Button(L(label));
    const ImVec2 size = ImGui::CalcTextSize(tr(label), nullptr, false, wrap);
    const bool pressed = ImGui::Button((std::string("###") + label).c_str(), ImVec2(room, size.y + 2 * style.FramePadding.y));
    const ImVec2 at = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + style.FramePadding.x, at.y + style.FramePadding.y),
                                        ImGui::GetColorU32(ImGuiCol_Text), tr(label), nullptr, wrap);
    return pressed;
}
// A small button in a table: where its column is narrower, in smaller letters, not over the next column.
bool cell_button(const char* name) {
    const float room = ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().FramePadding.x;
    int smaller = 0;
    for (float letters = ImGui::GetStyle().FontSizeBase; smaller < 8 && ImGui::CalcTextSize(name, nullptr, true).x > room; ++smaller)
        ImGui::PushFont(nullptr, letters *= 0.88f);
    const bool pressed = ImGui::SmallButton(name);
    while (smaller-- > 0) ImGui::PopFont();
    return pressed;
}
// The next button (or tick box) goes beside the last item where it fits, else on a line of its own.
void beside(const char* label, bool box = false) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float width = ImGui::CalcTextSize(tr(label)).x +
                        (box ? ImGui::GetFrameHeight() + style.ItemInnerSpacing.x : 2 * style.FramePadding.x);
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
}

// A part of the page that opens, along the whole line (in Japanese the name may be one letter), its name on more lines
// where one is too long.
bool part(const char* label) {
    const float room = ImGui::GetContentRegionAvail().x - ImGui::GetTreeNodeToLabelSpacing();
    if (ImGui::CalcTextSize(tr(label)).x <= room) return ImGui::TreeNodeEx(L(label), ImGuiTreeNodeFlags_SpanAvailWidth);
    const bool open = ImGui::TreeNodeEx((std::string("###") + label).c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
    ImGui::SameLine(0, 0);
    ImGui::TextWrapped("%s", tr(label));
    return open;
}

// One line of an open list: on more lines where the window is too narrow for it, under the focus as the list opens if it is
// the one chosen (a controller started at the top of the languages). `text` as it is, a "##" in it too.
bool pick(const std::string& text, bool chosen) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float wrap = std::max(1.0f, ImGui::GetMainViewport()->WorkSize.x - 2 * style.WindowPadding.x - style.ScrollbarSize - style.ItemSpacing.x);
    const ImVec2 at = ImGui::GetCursorPos();
    const bool now = ImGui::Selectable("##name", chosen, ImGuiSelectableFlags_SpanAvailWidth, ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap));
    if (chosen) ImGui::SetItemDefaultFocus();
    ImGui::SetCursorPos(at);
    ImGui::PushTextWrapPos(at.x + wrap + 1.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    return now;
}

// A percent slider over an unsigned setting.
bool percent(const char* label, unsigned& value, int lo, int hi, const char* format = "%d%%") {
    int v = int(value);
    if (!ImGui::SliderInt(F(label), &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) return false;
    value = unsigned(v);
    return true;
}
template <typename E, size_t N>
bool choice(const char* label, E& value, const std::array<const char*, N>& names) {
    const size_t now = size_t(value);
    if (!ImGui::BeginCombo(F(label), now < N ? tr(names[now]) : "")) return false;
    bool changed = false;
    for (size_t i = 0; i < N; ++i) {
        ImGui::PushID(int(i));
        if (pick(tr(names[i]), i == now) && i != now) value = E(int(i)), changed = true;
        ImGui::PopID();
    }
    ImGui::EndCombo();
    return changed;
}
void tooltip(const char* text) {
    // (On a greyed-out one too: what it does is what the player wants to know then.)
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 pad = ImGui::GetStyle().WindowPadding, room(vp->WorkSize.x - 2 * pad.x, vp->WorkSize.y - 2 * pad.y);
    // Never wider than the window, and in smaller letters where it would be higher.
    const float wrap = std::max(1.0f, std::min(ImGui::GetFontSize() * 32.0f, room.x));
    ImVec2 size = ImGui::CalcTextSize(tr(text), nullptr, false, wrap);
    int smaller = 0;
    for (float letters = ImGui::GetStyle().FontSizeBase; smaller < 8 && size.y > room.y; ++smaller) {
        ImGui::PushFont(nullptr, letters *= 0.88f);
        size = ImGui::CalcTextSize(tr(text), nullptr, false, wrap);
    }
    // ImGui puts it beside the pointer where it fits on some side; where it doesn't, over the item rather than past the edge.
    const ImVec2 at = ImGui::GetIO().MousePos, away(ImGui::GetFontSize() * 2.5f, ImGui::GetFontSize() * 2.5f);
    const float wide = size.x + 2 * pad.x, high = size.y + 2 * pad.y;
    if (wide > std::max(vp->WorkPos.x + vp->WorkSize.x - at.x, at.x - vp->WorkPos.x) - away.x &&
        high > std::max(vp->WorkPos.y + vp->WorkSize.y - at.y, at.y - vp->WorkPos.y) - away.y)
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + std::max(0.0f, (vp->WorkSize.x - wide) * 0.5f),
                                       vp->WorkPos.y + (at.y - vp->WorkPos.y > vp->WorkSize.y * 0.5f ? 0.0f : std::max(0.0f, vp->WorkSize.y - high))));
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap + 1.0f);
        ImGui::TextUnformatted(tr(text));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    while (smaller-- > 0) ImGui::PopFont();
}

// A language as its speakers write it, where the menu's letters have it.
std::string own_name(const Language& language) {
    static constexpr std::pair<std::string_view, const char*> kNames[] = {
        {"ru", "Русский"}, {"ko", "한국어"}, {"zh-Hans", "简体中文"}, {"zh-Hant", "繁體中文"}, {"ja", "日本語"}};
    for (const auto& [code, name] : kNames) {
        if (code != language.code) continue;
        const char* at = name;
        while (*at) {
            unsigned letter = 0;
            at += ImTextCharFromUtf8(&letter, at, nullptr);
            if (!ImGui::GetFont()->IsGlyphInFont(ImWchar(letter))) return language.name;
        }
        return name;
    }
    return tr(language.name);
}

// One of the computer's devices by name, or the program's choice (`automatic`). One chosen that isn't there now stays
// chosen, and is said to be missing. `there`: null until the list has been asked for.
template <class List>
void device_choice(const char* label, std::string& chosen, const char* automatic, const std::vector<std::string>* there, List list) {
    const auto missing = [&](const std::vector<std::string>* in) {
        return in && !chosen.empty() && std::ranges::find(*in, chosen) == in->end();
    };
    const std::string shown = chosen.empty() ? tr(automatic) : missing(there) ? filled("{0} (not connected)", chosen) : chosen;
    if (!ImGui::BeginCombo(F(label), shown.c_str())) return;
    const std::vector<std::string>& names = list();
    ImGui::PushID("own");
    if (pick(tr(automatic), chosen.empty())) chosen.clear();
    ImGui::PopID();
    if (missing(&names)) (void)pick(filled("{0} (not connected)", chosen), true);
    for (size_t i = 0; i < names.size(); ++i) {
        ImGui::PushID(int(i));  // (two of the same name)
        if (pick(names[i], chosen == names[i])) chosen = names[i];
        ImGui::PopID();
    }
    ImGui::EndCombo();
}

// A question over the page, in the window's middle and never larger than it. `width`: 0, as wide as what is in it.
bool question_open(const char* title, float width = 0.0f) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), vp->WorkSize);
    if (width > 0.0f) ImGui::SetNextWindowSize(ImVec2(std::min(width, vp->WorkSize.x), 0));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                                    (width > 0.0f ? ImGuiWindowFlags_None : ImGuiWindowFlags_AlwaysAutoResize))) return false;
    ImGui::SetNavCursorVisible(true);  // (the first answer is highlighted whatever opened it: a hidden highlight takes no key and no button)
    return true;
}
// The next button of a question goes beside the last where the window has room for it.
void beside_in_question(const char* shown) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float both = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + style.ItemSpacing.x + ImGui::CalcTextSize(shown, nullptr, true).x +
                       2 * style.FramePadding.x + style.WindowPadding.x;
    if (both <= vp->WorkSize.x) ImGui::SameLine();
}
// A question's button, in smaller letters where the window is too narrow for it.
bool answer(const char* shown) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float room = ImGui::GetMainViewport()->WorkSize.x - 2 * (style.WindowPadding.x + style.FramePadding.x) - 1.0f;
    const float width = ImGui::CalcTextSize(shown, nullptr, true).x;
    if (width <= room) return ImGui::Button(shown);
    ImGui::PushFont(nullptr, style.FontSizeBase * std::max(0.4f, 0.98f * room / width));
    const bool pressed = ImGui::Button(shown);
    ImGui::PopFont();
    return pressed;
}

// The question opened as `title`: true once the player says yes. "Keep mine" has the focus; Esc is the same.
bool confirmed(const char* title, const char* question, const char* no = nullptr, const char* go = nullptr) {
    bool yes = false;
    if (!question_open(title)) return false;
    // (ImGui sizes it by what is in it, not by the title: a title longer than the question lost its end.)
    ImGui::Dummy(ImVec2(ImGui::CalcTextSize(title, nullptr, true).x + ImGui::GetFontSize() * 0.5f, 0));
    ImGui::SetCursorPosY(ImGui::GetCursorStartPos().y);
    // (Wrapped to the window: at a large menu size the question ran past both its edges.)
    const float room = ImGui::GetMainViewport()->WorkSize.x - 2.0f * ImGui::GetStyle().WindowPadding.x;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::min(std::max(room, 1.0f), ImGui::GetFontSize() * 28.0f));
    ImGui::TextUnformatted(tr(question));
    ImGui::PopTextWrapPos();
    if (answer(no ? no : L("Keep mine")) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) ImGui::CloseCurrentPopup();
    ImGui::SetItemDefaultFocus();
    beside_in_question(go ? go : L("Back to the defaults"));
    if (answer(go ? go : L("Back to the defaults"))) {
        yes = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    return yes;
}

// Every controller rumbles for a moment at `strength` percent. (The game's own is still while the menu is open.)
void try_rumble(unsigned strength) {
    int n = 0;
    SDL_JoystickID* const ids = SDL_GetGamepads(&n);
    const auto level = static_cast<Uint16>(65535u * std::min(strength, 100u) / 100u);
    for (int i = 0; ids && i < n; ++i)
        if (SDL_Gamepad* const pad = SDL_GetGamepadFromID(ids[i])) (void)SDL_RumbleGamepad(pad, level, level, 400);
    SDL_free(ids);
}

void SDLCALL selected_save_file(void* userdata, const char* const* files, int) {
    std::unique_ptr<std::promise<std::string>> result(static_cast<std::promise<std::string>*>(userdata));
    try {
        if (!files) throw std::runtime_error("The save file picker could not open. " + std::string(SDL_GetError()));
        result->set_value(*files ? *files : "");
    } catch (...) {
        result->set_exception(std::current_exception());
    }
}

save::Result queue_selected_save(const std::string& selected, const std::filesystem::path& data) {
    if (!selected.starts_with("content://")) return save::stage_save_file(qilin::native_path(selected), data);
    const std::unique_ptr<SDL_IOStream, decltype(&SDL_CloseIO)> file(SDL_IOFromFile(selected.c_str(), "rb"), &SDL_CloseIO);
    if (!file) return {false, "The selected save file could not be opened. " + std::string(SDL_GetError()), {}};
    std::string bytes(save::kSaveReadLimit + 1, '\0');
    size_t read = 0;
    while (read < bytes.size()) {
        const size_t count = SDL_ReadIO(file.get(), bytes.data() + read, bytes.size() - read);
        read += count;
        if (count) continue;
        if (SDL_GetIOStatus(file.get()) == SDL_IO_STATUS_EOF) break;
        return {false, "The selected save file could not be read. " + std::string(SDL_GetError()), {}};
    }
    bytes.resize(read);
    return save::stage_save_contents(bytes, "the selected file", data);
}

}  // namespace

void apply_to_display(host::Display& display, const Settings& s) {
    display.set_picture(picture_of(s));
    if (display.fullscreen() != s.fullscreen) display.set_fullscreen(s.fullscreen);
    display.set_player_controllers(s.controller1, s.controller2);
    display.set_input_thresholds(s.stick_threshold, s.trigger_threshold, s.stick_deadzone, s.circular_sticks);
    display.set_rumble_strength(s.rumble_strength);
}

Menu::Menu(host::Display& display, Settings& base, const Overrides& overrides, std::filesystem::path folder, Game game,
           bool writable)
    : display_(display), s_(base), overrides_(overrides), folder_(std::move(folder)), game_(std::move(game)),
      writable_(writable), started_(effective(base, overrides)), last_applied_(started_), last_edit_(base), last_saved_(base),
      last_asked_(base), writer_(folder_) {
    game_.player = std::max(game_.player, 1);
    saves_ = save::player_folder(folder_, game_.player);
    next_player_ = game_.player;
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (!window) return;
    host::watch_screen_dark();
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the settings file is the only file
    io.LogFilename = nullptr;
    io.Fonts->AddFontDefault();  // (what other_letters() adds is merged into it)
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    follow_scale();
    follow_language();  // (what is said before the first frame too: a mistake in the file, the question about a save)

    sdl_backend_ = ImGui_ImplSDL3_InitForVulkan(window);
    // Every controller works the menu, not only the first one SDL lists.
    if (sdl_backend_) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    if (!sdl_backend_) {
        qilin::host::note("the settings menu can't start (its SDL side)");
        return;
    }
    if (!start_drawing()) return;
    display.set_event_hook([this](const void* e) { return handle(e); });
    ok_ = true;
#if defined(__ANDROID__)
    // The phone's Back opens and closes the menu, as Esc does (it left the game, and the progress with it).
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
}

// ImGui's Vulkan side on the display's device, drawn over the picture.
bool Menu::start_drawing() {
    host::Gpu& gpu = display_.gpu();
    g_instance = gpu.instance;
    if (!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, load)) {
        qilin::host::note("the settings menu can't start (its Vulkan side)");
        return false;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = gpu.instance;
    ii.PhysicalDevice = gpu.physical;
    ii.Device = gpu.device;
    ii.QueueFamily = gpu.family;
    ii.Queue = gpu.queue;
    ii.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    ii.MinImageCount = std::max(2u, display_.swap_image_count());
    ii.ImageCount = ii.MinImageCount;
    ii.UseDynamicRendering = true;
    VkFormat format = display_.swap_format();
    if (format != VK_FORMAT_UNDEFINED) {
        auto& rendering = ii.PipelineInfoMain.PipelineRenderingCreateInfo;
        rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
    }
    ii.CheckVkResultFn = check;
    vulkan_backend_ = ImGui_ImplVulkan_Init(&ii);
    if (!vulkan_backend_) {
        qilin::host::note("the settings menu can't start (its Vulkan side)");
        return false;
    }
    display_.set_overlay([this, format](VkCommandBuffer cb) mutable {
        if (!drawn_) return;
        const VkFormat current = display_.swap_format();
        if (current == VK_FORMAT_UNDEFINED) return;
        if (current != format) {
            // The old swapchain's draws have finished. Match the new attachment before recording.
            ImGui_ImplVulkan_PipelineInfo pipeline{};
            auto& rendering = pipeline.PipelineRenderingCreateInfo;
            rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachmentFormats = &current;
            ImGui_ImplVulkan_CreateMainPipeline(&pipeline);
            format = current;
        }
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    });
    return true;
}

void Menu::device_lost() {
    display_.set_overlay(nullptr);
    drawn_ = false;
    if (std::exchange(vulkan_backend_, false)) ImGui_ImplVulkan_Shutdown();
}

void Menu::device_renewed() {
    if (ok_ && !start_drawing()) {
        ok_ = false;
        if (open_) toggle();
        display_.set_event_hook(nullptr);
    }
}

void Menu::show_hint() {
    hint_ = ok_;
    hint_until_ = SDL_GetTicks() + kHintMs;
}

uint32_t Menu::game_pad_buttons(uint32_t id, uint32_t buttons) {
    using qilin::MenuShortcut;
    constexpr uint32_t back = host::kPadBack, start = host::kPadStart;
    if (!id) return buttons;
    const unsigned held = ((buttons & back) ? MenuShortcut::kBack : 0u) | ((buttons & start) ? MenuShortcut::kStart : 0u);
    const unsigned shown = menu_shortcut_.game_buttons(id, held, SDL_GetTicks());
    return (buttons & ~(back | start)) | ((shown & MenuShortcut::kBack) ? back : 0u) |
           ((shown & MenuShortcut::kStart) ? start : 0u);
}

// The game paused, with the menu open to say why, where the player can't go on: a controller in use gone, the
// computer just awake again.
void Menu::pause_for_interruptions() {
    const std::array<bool, 2> pads = {display_.pad_connected(0), display_.pad_connected(1)};
    const bool lost = (had_pad_[0] && !pads[0]) || (had_pad_[1] && !pads[1]);
    had_pad_ = pads;
#if defined(QILIN_IOS) || defined(__ANDROID__)
    const bool woke = false, dark = false;  // (the app is paused and resumed by the system there)
#else
    const bool woke = sleep_.woke(host::slept_ms()), dark = host::take_screen_dark();
#endif
    if (lost && !last_applied_.pause_on_disconnect && !open_ && !opening_) notify(tr("A controller was disconnected."), 6000);
    if (!game_.pause || open_ || opening_) return;
    if (lost && last_applied_.pause_on_disconnect) {
        toggle();
        notify(tr("Paused: a controller was disconnected."));
    } else if (woke && last_applied_.pause_asleep) {
        toggle();
        notify(tr("Paused: the computer was asleep."));
    } else if (dark && last_applied_.pause_asleep) {
        toggle();
        notify(tr("Paused: the screen was turned off."));
    }
}

bool Menu::key_bound(const char* name) const {
    for (const auto& list : last_applied_.controls)
        for (const Binding& b : list)
            if (b.kind == Binding::kKey && SDL_strcasecmp(b.key.c_str(), name) == 0) return true;
    return false;
}

Menu::~Menu() {
    display_.set_overlay(nullptr);
    display_.set_event_hook(nullptr);
    if (vulkan_backend_) {
        vkDeviceWaitIdle(display_.gpu().device);
        ImGui_ImplVulkan_Shutdown();
    }
    if (sdl_backend_) ImGui_ImplSDL3_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
}

void Menu::notify(const std::string& text, uint64_t ms) {
    banner_ = text;
    banner_until_ = SDL_GetTicks() + ms;
}

void Menu::warn(const std::string& text, uint64_t ms, About about) {
    constexpr size_t kMost = 3;
    const uint64_t now = SDL_GetTicks();
    std::erase_if(warnings_, [&](const Said& w) { return w.until <= now || w.text == text || (about != About::itself && w.about == about); });
    if (warnings_.size() == kMost) warnings_.erase(warnings_.begin());
    warnings_.push_back({text, now + ms, about});
}

bool Menu::saying() const {
    const uint64_t now = SDL_GetTicks();
    return now < banner_until_ || !pause_note_.empty() || std::ranges::any_of(warnings_, [&](const Said& w) { return now < w.until; });
}

std::string Menu::said_now() const {
    const uint64_t now = SDL_GetTicks();
    std::string all;
    const auto add = [&](const std::string& text, uint64_t until) {
        if (now < until && !text.empty()) all += (all.empty() ? "" : "\n") + text;
    };
    for (const Said& w : warnings_) add(w.text, w.until);
    add(banner_, banner_until_);
    add(pause_note_, UINT64_MAX);
    return all;
}

void Menu::change_volume(int step) {
    if (!ok_) return;
    // (From what is heard: the command line's volume, given over with this press, and a sound that was off comes back.)
    s_.volume = unsigned(std::clamp(int(last_applied_.volume) + step, 0, 100));
    s_.muted = false;
    let_go("volume"), let_go("muted");
    apply_if_changed();
    save();
    notify(filled("Volume: {0}%", std::to_string(last_applied_.volume)), 1500);
}

void Menu::toggle_mute() {
    if (!ok_) return;
    s_.muted = !last_applied_.muted && last_applied_.volume;
    if (!s_.muted && !last_applied_.volume) s_.volume = 100, let_go("volume");
    let_go("muted");
    apply_if_changed();
    save();
    if (!last_applied_.muted) notify(filled("Volume: {0}%", std::to_string(last_applied_.volume)), 1500);
    else notify(tr("The sound is off."), 1500);
}

// The command line's word on a setting ends where the player presses something for it.
void Menu::let_go(const char* key) {
    if (!overridden(overrides_, key)) return;
    if (std::string_view(key) == "volume") overrides_.has_volume = false;
    std::erase_if(overrides_.others, [&](const auto& set) { return set.first == key; });
    overrides_.source_lines.erase(key);
    apply_again_ = true;
}

bool Menu::take_controls_changed() {
    const bool was = controls_changed_;
    controls_changed_ = false;
    return was;
}

// Written by the writer's thread: this one draws and presents the game's pictures.
void Menu::save() {
    if (!writable_ || s_ == last_asked_) return;
    last_asked_ = s_;
    writer_.write(s_);
}

void Menu::poll_settings_write(bool wait) {
    while (const auto done = writer_.poll(wait)) {
        if (done->ok) {
            last_saved_ = done->settings;
        } else {
            last_asked_ = last_saved_;  // (the next save tries again)
            const std::string where = qilin::utf8_path(settings_file(folder_));
            qilin::host::note("the settings can't be saved to %s", where.c_str());
            notify(filled("Settings couldn't be saved to {0}. Reopen and close settings to retry.", where));
        }
        if (!wait) break;
    }
}

void Menu::finish() {
    save();
    poll_settings_write(true);  // the program ends next: the writes are waited for
    poll_save_file();
    if (save_action_.valid()) finish_import();
}

void Menu::apply_if_changed() {
    if (s_ == last_edit_ && !std::exchange(apply_again_, false)) return;
    if (!(s_ == last_edit_)) edited_at_ = SDL_GetTicks();
    last_edit_ = s_;
    const Settings now = effective(s_, overrides_);
    if (now == last_applied_) return;
    bool controls = false;
    for (unsigned c = 0; c < kControlCount; ++c) controls = controls || now.controls[c] != last_applied_.controls[c];
    controls_changed_ = controls_changed_ || controls;
    // Full screen is pushed to the window only when the setting itself changed: the window's own state (F11 with
    // --fullscreen or --windowed given, which the setting doesn't follow) isn't undone by another change.
    Settings applied = now;
    // (Steam's game mode is always full screen: a choice made there is for the desktop.)
    if (now.fullscreen == last_applied_.fullscreen || host::steam_game_mode()) applied.fullscreen = display_.fullscreen();
    if (now.monitor != last_applied_.monitor) display_.move_to(now.monitor);
    last_applied_ = now;
    restart_notice_.clear();
    // (While the original picture is shown to compare, the next start still has the player's own.)
    Settings kept = s_;
    set_original_display(kept, false);
    for (const auto& reason : restart_needed(started_, kept.enhanced_display == s_.enhanced_display ? now : effective(kept, overrides_))) {
        if (!restart_notice_.empty()) restart_notice_ += ", ";
        restart_notice_ += tr(reason.c_str());
    }
    apply_settings(applied, Apply::change);
}

bool Menu::handle(const void* event) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(event);
    if (!ok_) return false;
    if (e.type == SDL_EVENT_LOCALE_CHANGED) computer_language_.clear();
    if (e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED)
        monitors_loaded_ = false;
    if ((e.type == SDL_EVENT_AUDIO_DEVICE_ADDED || e.type == SDL_EVENT_AUDIO_DEVICE_REMOVED) && !e.adevice.recording)
        sound_devices_loaded_ = false;
    const bool lost_focus = e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
                            e.type == SDL_EVENT_DID_ENTER_BACKGROUND;
    if (lost_focus) {
        menu_shortcut_.clear();
        if (open_) save();  // (a phone ends an app it has put away without another word)
    }
    const bool sync_backend = e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_WINDOW_MOUSE_ENTER ||
                              e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE || e.type == SDL_EVENT_WINDOW_FOCUS_GAINED ||
                              e.type == SDL_EVENT_WINDOW_FOCUS_LOST;
    if (sync_backend) ImGui_ImplSDL3_ProcessEvent(&e);
    if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_BACKGROUND)
        ImGui::GetIO().AddFocusEvent(false);
    if (e.type == SDL_EVENT_GAMEPAD_REMOVED || e.type == SDL_EVENT_GAMEPAD_REMAPPED)
        menu_shortcut_.remove(e.gdevice.which);

    bool pad_shortcut = false;
    if ((e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
        (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e.gbutton.button == SDL_GAMEPAD_BUTTON_START)) {
        pad_shortcut = menu_shortcut_.button(e.gbutton.which, e.gbutton.button == SDL_GAMEPAD_BUTTON_START,
                                             e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN, open_,
                                             display_.focused() && capture_ < 0 && !wait_release_, SDL_GetTicks());
    }
    if (capture_ >= 0 && lost_focus) {
        capture_ = -1;
        wait_release_ = true;
        notify(tr("Binding cancelled: the window lost focus."));
    }
    if (!display_.focused() &&
        (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
         e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_WHEEL ||
         e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
         e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION || e.type == SDL_EVENT_TEXT_INPUT))
        return false;
    // Setting a control: the key pressed (pad buttons are read in tick).
    if (capture_ >= 0 && e.type == SDL_EVENT_KEY_DOWN) {
        if (!capture_ready()) return true;
        if (!e.key.repeat) {
            const char* name = SDL_GetScancodeName(e.key.scancode);
            if (e.key.scancode == SDL_SCANCODE_ESCAPE || e.key.key == SDLK_AC_BACK) {
                capture_ = -1, wait_release_ = true;
            } else if (name && *name && !key_reserved(name)) {
                bind({Binding::kKey, 0, name});
            } else if (name && *name) {
                notify(filled("{0} is this program's own key. Press another.", name));
            }
        }
        return true;
    }
    if (capture_ >= 0 && capture_ready()) {
        const char* mouse = nullptr;
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.which != SDL_TOUCH_MOUSEID)
            mouse = e.button.button == SDL_BUTTON_MIDDLE ? "Mouse Middle"
                    : e.button.button == SDL_BUTTON_X1   ? "Mouse Back"
                    : e.button.button == SDL_BUTTON_X2   ? "Mouse Forward"
                                                         : nullptr;
        else if (e.type == SDL_EVENT_MOUSE_WHEEL && e.wheel.integer_y)
            mouse = (e.wheel.integer_y > 0) != (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? "Mouse WheelUp" : "Mouse WheelDown";
        if (mouse) {
            bind({Binding::kKey, 0, mouse});
            return true;
        }
    }
    const bool shown = open_ || opening_;
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
            // Give an active editor or popup the first chance to handle Escape (Android's Back is one here, which
            // ImGui doesn't know as such).
            if ((e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK) && open_ &&
                (ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))) {
                if (e.key.key != SDLK_AC_BACK) break;
                ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
                ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F12 && !key_bound("F12")) {
                display_.request_screenshot();
                return true;
            }
            if (photo_ && (e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK)) {
                if (!e.key.repeat) end_photo();
                return true;
            }
            if (!e.key.repeat && (e.key.key == SDLK_F1 || e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK)) {
                toggle();
                return true;
            }
            // A headset's or keyboard's pause key; the Android app sends it when the headphones come off or a call comes in.
            if (!e.key.repeat && e.key.key == SDLK_MEDIA_PAUSE) {
                if (!shown) toggle();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F3) {  // the frame-time readout, kept in the settings
                s_.performance_overlay = !last_applied_.performance_overlay;
                let_go("performance_overlay");
                apply_if_changed();
                save();
                return true;
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
            if (capture_ >= 0) break;
            // Back and Start together (alone they're the Switch's - and +); with the menu open, Start alone closes it.
            if (pad_shortcut) {
                toggle();
                return true;
            }
            break;
        }
        default: break;
    }
    // ImGui's SDL side opens the controllers it reads when one comes or goes: one plugged in while the menu was
    // closed couldn't work it otherwise.
    // (A key held since before the menu or a question came up only repeats: ImGui would take that for a new press, and
    // answer. It makes its own repeats of the keys it has seen pressed.)
    const bool repeated = e.type == SDL_EVENT_KEY_DOWN && e.key.repeat;
    if (!repeated && !sync_backend && (open_ || e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED))
        ImGui_ImplSDL3_ProcessEvent(&e);
    if (!shown) return false;
    switch (e.type) {  // the game doesn't see input while the menu is up
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
        case SDL_EVENT_TEXT_INPUT:
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: return true;
        default: return false;
    }
}

void Menu::begin_photo() {
    if (!setting_works("photo_mode")) return;
    photo_ = true;
    photo_held_ = ~0u;  // (what is held from the menu counts once it is let go)
    hint_ = false;
    game::set_photo(true);
    // (The two buttons by what the player's pad prints on them.)
    const auto labels = display_.face_labels();
    const std::array<uint32_t, 4> places = host::labelled_buttons(labels);
    const char *save = printed_name(places[0], labels), *end = printed_name(places[1], labels);
    notify(filled("Photo mode: the sticks move and turn the view, the triggers bring it nearer or further, {0} saves the picture, {1} "
                  "ends. Keys: W A S D, the arrows, Page Up and Down, Enter, Esc.", save ? save : "A", end ? end : "B"), 10000);
}

void Menu::end_photo() {
    if (!std::exchange(photo_, false)) return;
    game::set_photo(false);
    banner_until_ = 0;
}

void Menu::photo_controls() {
    if (!photo_) return;
    if (!game::photo()) {  // (between two scenes, or in the goggles)
        end_photo();
        notify(tr("There is no scene to photograph here."), 4000);
        return;
    }
    const host::PadState pad = display_.pad_state(-1);
    int count = 0;
    const bool* const keys = display_.focused() ? display_.keys_down(count) : nullptr;
    const auto key = [&](SDL_Scancode k) { return keys && int(k) < count && keys[k]; };
    const auto both = [&](float axis, bool less, bool more) { return std::clamp(axis + float(more) - float(less), -1.0f, 1.0f); };
    game::PhotoInput in;
    in.side = both(pad.left_x, key(SDL_SCANCODE_A), key(SDL_SCANCODE_D));
    in.up = both(pad.left_y, key(SDL_SCANCODE_S), key(SDL_SCANCODE_W));
    in.turn = both(pad.right_x, key(SDL_SCANCODE_LEFT), key(SDL_SCANCODE_RIGHT));
    in.tilt = both(pad.right_y, key(SDL_SCANCODE_DOWN), key(SDL_SCANCODE_UP));
    in.nearer = both(pad.right_trigger - pad.left_trigger, key(SDL_SCANCODE_PAGEDOWN), key(SDL_SCANCODE_PAGEUP));
    game::photo_input(in);
    const std::array<uint32_t, 4> printed = host::labelled_buttons(display_.face_labels());
    const uint32_t now = uint32_t((pad.buttons & printed[0]) || key(SDL_SCANCODE_RETURN)) | uint32_t((pad.buttons & printed[1]) != 0) << 1;
    const uint32_t fresh = now & ~std::exchange(photo_held_, now);
    if (fresh & 1) banner_until_ = 0, display_.request_screenshot();
    if (fresh & 2) end_photo();
}

void Menu::toggle() {
    end_photo();
    if (open_ || opening_) {
        close();
        return;
    }
    opening_ = true;
    opening_deadline_ = SDL_GetTicks() + 250;
    if (game_.pause) game_.pause(true);
}

void Menu::close() {
    if (open_) {
        // A player's name still being typed (F1, the controller's buttons): kept as if Enter had been pressed.
        if (const auto own = std::ranges::find(players_, next_player_, &save::Player::number);
            own != players_.end() && !player_action_.valid() && own->name != player_name_.data()) {
            std::string error;
            if (!save::name_player(folder_, next_player_, player_name_.data(), error))
                notify(filled("The player could not be changed: {0}", error));
        }
        apply_if_changed();
        save();
    }
    if (open_) ImGui::SetWindowFocus(nullptr);
    open_ = opening_ = false;
    capture_ = -1;
    drawn_ = false;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
    release_button_ = 0;
    wait_release_ = false;
    if (game_.pause) game_.pause(false);
}

bool Menu::capture_ready() {
    if (SDL_GetTicks() < capture_until_) return true;
    capture_ = -1;
    wait_release_ = true;
    notify(tr("Nothing was pressed: unchanged."));
    return false;
}

void Menu::bind(const Binding& b) {
    const Control previous = assign_control_input(s_, Control(capture_), b);
    if (previous != kControlCount)
        notify(filled("{0} moved here from {1}.", input_label(b, display_.face_labels()), tr(control_label(previous))));
    capture_ = -1;
    release_button_ = b.kind == Binding::kPad ? b.pad : 0;
    wait_release_ = true;
    apply_if_changed();
}

// The menu in the language chosen for the console, or the computer's: at once (the game's own from the next start).
void Menu::follow_language() {
    if (last_applied_.language == followed_ && (followed_ != "auto" || !computer_language_.empty())) return;
    followed_ = last_applied_.language;
    const auto use = [this](const std::string& language) {
        const std::string code(speak(language));
        const auto at = letters_.find(code);
        ImGui::GetIO().FontDefault = at == letters_.end() ? nullptr : at->second.font;
    };
    if (last_applied_.language != "auto") {
        use(other_letters(last_applied_.language) ? last_applied_.language : "en");
        return;
    }
    if (computer_language_.empty()) {
        int n = 0;
        SDL_Locale** const wanted = SDL_GetPreferredLocales(&n);
        computer_language_ = wanted && n > 0 && wanted[0]->language ? wanted[0]->language : "en";
        if (computer_language_ != "en" && wanted[0]->country) computer_language_ += std::string("-") + wanted[0]->country;
        SDL_free(wanted);
        if (!other_letters(computer_language_)) computer_language_ = "en";
    }
    use(computer_language_);
}

// The letters for a language beyond the menu's own font (Russian, Japanese, Korean, Chinese) from a font of the
// computer's, the one the game's own text in that language gets too (runtime/font). False: there is none.
bool Menu::other_letters(const std::string& language) {
    if (!needs_other_letters(language)) return true;
    const std::string code(spoken(language));
    if (const auto at = letters_.find(code); at != letters_.end())
        return !at->second.file.empty() && std::ranges::find(missing_letters_, code) == missing_letters_.end();
    using nx::font::SharedFontType;
    const auto type = code == "ko" ? SharedFontType::Korean : code == "zh-Hans" ? SharedFontType::ChineseSimplified
                    : code == "zh-Hant" ? SharedFontType::ChineseTraditional : SharedFontType::Standard;
    std::vector<uint8_t>& kept = letters_[code].file;  // (ImGui reads it as the letters are first drawn)
    const std::filesystem::path folders[] = {folder_ / "fonts"};
    kept = nx::font::find_font(type, folders, std::filesystem::path{}, true, code == "ja").ttf;
    if (kept.empty() || kept.size() > size_t(std::numeric_limits<int>::max())) return kept.clear(), false;
    // Its own Latin letters and figures too, so that a line is of one piece; what it lacks from the menu's own font.
    ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    ImFont* const font = atlas.AddFontFromMemoryTTF(kept.data(), int(kept.size()), kFontSize, &config);
    if (font) {
        ImFontConfig own;
        own.MergeMode = true, own.DstFont = font;
        atlas.AddFontDefaultVector(&own);
        letters_[code].font = font;
    }
    // (A font without them, all there is on a computer that never needed them: English, not a page of question marks.)
    const ImWchar letter = code == "ru" ? 0x0434 : code == "ja" ? 0x3092 : code == "ko" ? 0xD55C : 0x7684;
    if (font && font->IsGlyphInFont(letter)) return true;
    qilin::host::note("settings menu: no font here has the letters for %s: in English", code.c_str());
    if (!font) kept.clear();
    else missing_letters_.push_back(code);
    return false;
}

// White on black, a border around what can be worked, and one blue, dark enough for white letters, for what is chosen.
static void high_contrast(ImGuiStyle& style) {
    const ImVec4 black(0, 0, 0, 1), white(1, 1, 1, 1), chosen(0.0f, 0.27f, 0.62f, 1.0f), pointed(0.22f, 0.22f, 0.22f, 1.0f);
    for (const ImGuiCol c : {ImGuiCol_WindowBg, ImGuiCol_PopupBg, ImGuiCol_FrameBg, ImGuiCol_Button, ImGuiCol_Tab, ImGuiCol_TabDimmed,
                             ImGuiCol_TableHeaderBg, ImGuiCol_ScrollbarBg, ImGuiCol_TableRowBg, ImGuiCol_TableRowBgAlt})
        style.Colors[c] = black;
    for (const ImGuiCol c : {ImGuiCol_FrameBgHovered, ImGuiCol_ButtonHovered, ImGuiCol_HeaderHovered, ImGuiCol_TabHovered}) style.Colors[c] = pointed;
    for (const ImGuiCol c : {ImGuiCol_FrameBgActive, ImGuiCol_ButtonActive, ImGuiCol_HeaderActive, ImGuiCol_TabSelected, ImGuiCol_TabDimmedSelected, ImGuiCol_Header,
                             ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive})
        style.Colors[c] = chosen;
    for (const ImGuiCol c : {ImGuiCol_Text, ImGuiCol_CheckMark, ImGuiCol_Border, ImGuiCol_Separator, ImGuiCol_TableBorderStrong,
                             ImGuiCol_TableBorderLight, ImGuiCol_ScrollbarGrab})
        style.Colors[c] = white;
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.85f, 0.85f, 0.85f, 1.0f);
    style.Colors[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.85f, 0.0f, 1.0f);
    style.FrameBorderSize = style.PopupBorderSize = style.TabBorderSize = 1.0f;
    style.DisabledAlpha = 0.75f;
}

void Menu::follow_scale() {
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    float dpi = window_dpi(window);
    // On a large picture larger, by eighths: at 1440 lines and more on a monitor or a television without a scale of its
    // own the letters were too small to read from a sofa.
    if (int w = 0, h = 0; SDL_GetWindowSize(window, &w, &h) && w > 0 && h > 0)
        dpi *= std::max(1.0f, std::floor(std::min(float(h) / 900.0f, float(w) / 1600.0f) / dpi * 8.0f) / 8.0f);
    const unsigned zoom = std::clamp(last_applied_.menu_scale, kMenuScaleMin, kMenuScaleMax);
    if (dpi == dpi_ && zoom == scaled_for_ && contrast_for_ == last_applied_.menu_contrast) return;
    contrast_for_ = last_applied_.menu_contrast;
    dpi_ = dpi;
    scaled_for_ = zoom;
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    // Contrast 4.5 to 1 and more, over a bright picture too: grey notes on the window, a value over a slider's handle.
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.72f, 0.72f, 0.72f, 1.0f);
    style.Colors[ImGuiCol_SliderGrab] = ImVec4(0.19f, 0.42f, 0.74f, 1.0f);
    style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.22f, 0.47f, 0.80f, 1.0f);
    // The page's words showed through the lists, the questions and the explanations.
    style.Colors[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.07f, 0.07f, 1.0f);
    style.DisabledAlpha = 0.65f;
    if (contrast_for_) high_contrast(style);
    style.FontSizeBase = kFontSize;
    style.FontScaleMain = 1.25f * float(zoom) / 100.0f;
    style.FontScaleDpi = dpi;
    style.ScaleAllSizes(style.FontScaleMain * dpi);
    ImGui::GetStyle() = style;
}

void Menu::new_frame() {
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    if (!display_.focused()) ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    // Clear of a phone's notch and rounded corners: letters and buttons lay under them. (The picture still reaches there.)
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    SDL_Rect safe{};
    int w = 0, h = 0;
    if (window && SDL_GetWindowSize(window, &w, &h) && SDL_GetWindowSafeArea(window, &safe) && safe.w > w / 2 && safe.h > h / 2) {
        ImGuiViewportP* const view = GImGui->Viewports[0];
        view->BuildWorkInsetMin = ImVec2(float(std::max(safe.x, 0)), float(std::max(safe.y, 0)));
        view->BuildWorkInsetMax = ImVec2(float(std::max(w - safe.x - safe.w, 0)), float(std::max(h - safe.y - safe.h, 0)));
    }
    ImGui::NewFrame();
}

// The main loop, which draws the game's pictures too, passes here a thousand times a second: what is over the picture is made
// anew only every `ms`, or when it is something else.
bool Menu::draw_due(bool open, uint64_t ms) {
    const uint64_t now = SDL_GetTicksNS();
    if (drawn_ && open == drew_open_ && now < next_draw_ && !every_pass_) return false;
    drew_open_ = open;
    next_draw_ = now + ms * 1'000'000;
    return true;
}

void Menu::tick() {
    if (!ok_) return;
    follow_language();
    poll_settings_write(false);
    poll_save_file();
    pause_for_interruptions();
    watch_batteries();
    photo_controls();
    if (game_.frame_cost) cost_ = game_.frame_cost(last_applied_.performance_overlay && !last_applied_.overlay_simple);
    if (save_action_.valid() && save_action_.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
        finish_import();
    // The window's full screen (F11, Alt+Enter, the window manager) is the setting's.
    if (display_.take_fullscreen_changed() && !host::steam_game_mode() && !overridden(overrides_, "fullscreen") &&
        s_.fullscreen != display_.fullscreen()) {  // (the start's own switch to full screen rewrites nothing)
        s_.fullscreen = display_.fullscreen();
        last_applied_.fullscreen = s_.fullscreen;  // (already so: not applied again)
        save();
    }
    if (opening_ && (!game_.parked || game_.parked() || SDL_GetTicks() >= opening_deadline_)) {
        opening_ = false, open_ = true, hint_ = false;
        focus_next_ = true;  // (see draw: the window is focused at each visit's first frame)
        monitors_loaded_ = sound_devices_loaded_ = mods_loaded_ = false;
        save_time_ = save::current_save_time(saves_);
        load_players();
        sound_devices_next_load_ = 0;
        ImGui::GetIO().ClearEventsQueue();
        ImGui::GetIO().ClearInputKeys();
        ImGui::GetIO().ClearInputMouse();
    }
    ImGuiIO& io = ImGui::GetIO();
    if (open_ && capture_ >= 0 && capture_ready() && display_.focused()) {
        // A pad button pressed since it began sets the control (the mouse is the touch screen: not bindable). The
        // left stick pushed sets the D-pad's bits too (pad.hpp): it is the Switch's stick, not a D-pad press to bind
        // (the D-pad bindings don't take the stick, Remapper::held).
        const uint32_t held = display_.buttons_for_menu() & ~kMouseBits & ~display_.pad_state(-1).stick_buttons;
        const uint32_t fresh = held & ~capture_held_;
        capture_held_ &= held;  // let go, a button counts again
        // The lowest fresh button that has a name: one without (a host-only bit) is passed over, instead of
        // standing first every frame so that a named button pressed with it was never taken.
        uint32_t named = 0;
        for (uint32_t rest = fresh; rest && !named; rest &= rest - 1)
            if (pad_button_name(lowest_bit(rest))) named = lowest_bit(rest);
        if (named) bind({Binding::kPad, named, {}});
    }
    // The mouse and the pad's navigation come back once the press that set a control is let go.
    if (wait_release_ && (!release_button_ || !(display_.buttons_for_menu() & release_button_))) {
        io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
        release_button_ = 0;
        wait_release_ = false;
    }
    // (Closed, the pointer is the display's, which takes it out of the picture while a controller is played.)
    io.ConfigFlags = open_ ? io.ConfigFlags & ~ImGuiConfigFlags_NoMouseCursorChange : io.ConfigFlags | ImGuiConfigFlags_NoMouseCursorChange;
    if (open_) {
        if (!draw_due(true, 7)) return;
        follow_scale();
        new_frame();
        draw_menu();
        ImGui::Render();
        drawn_ = true;
        apply_if_changed();  // shown at once, under the menu
        // Kept a moment after the last change too: a crash or a power cut with the menu open lost them all.
        if (edited_at_ && SDL_GetTicks() - edited_at_ > kSaveMs && !ImGui::IsAnyItemActive()) edited_at_ = 0, save();
        if (close_asked_ && !quit_) {
            close_asked_ = false;
            close();
            if (std::exchange(photo_asked_, false)) begin_photo();
        }
        return;
    }
    if (hint_ && SDL_GetTicks() >= hint_until_) hint_ = false;
    const bool banner = saying();
    const bool controls = place_touch_controls();
    if (controls && display_.touch_controls().take_settings()) {
        display_.touch_controls().release();
        toggle();
    }
    float pointer_x = 0, pointer_y = 0;
    const bool pointer = nx::hid::stick_pointer(pointer_x, pointer_y);
    if (hint_ || banner || last_applied_.performance_overlay || pointer || controls) {
        if (!draw_due(false, pointer || controls ? 4 : 16)) return;
        follow_scale();
        new_frame();
        if (controls) draw_touch_controls();
        if (hint_ || banner) draw_hint();
        if (last_applied_.performance_overlay) draw_frame_times();
        if (pointer) draw_pointer(pointer_x, pointer_y);
        ImGui::Render();
        drawn_ = true;
        return;
    }
    drawn_ = false;
}

// (battery_watch.hpp)
void Menu::watch_batteries() {
    const uint64_t now = SDL_GetTicks();
    if (!last_applied_.battery_warning || !batteries_.due(now)) return;
    const auto devices = display_.controllers();
    if (const auto* const low = batteries_.look(now, devices))
        notify(filled("{0}: its battery is nearly empty ({1}%).", low->name, std::to_string(low->battery)), BatteryWatch::kShown);
}

// The controller over the picture, on or not and where: called each frame the menu isn't up.
bool Menu::place_touch_controls() {
    host::TouchControls& controls = display_.touch_controls();
#if defined(__ANDROID__) || defined(QILIN_IOS)
    const bool wanted = last_applied_.touch_controls == TouchPad::on ||
                        (last_applied_.touch_controls == TouchPad::automatic && display_.controllers().empty() && !display_.keyboard_in_hand());
#else
    const bool wanted = last_applied_.touch_controls == TouchPad::on;
#endif
    auto* window = static_cast<SDL_Window*>(display_.sdl_window());
    int w = 0, h = 0;
    controls.show(wanted && window && !opening_ && SDL_GetWindowSizeInPixels(window, &w, &h) && w > 0 && h > 0);
    if (!controls.shown()) return false;
    const float size = float(last_applied_.touch_size) / 100.0f, density = SDL_GetWindowDisplayScale(window);
    // Clear of a notch and the screen's rounded corners (in the window's own units).
    SDL_Rect safe{0, 0, w, h};
    int sw = 0, sh = 0;
    if (SDL_GetWindowSize(window, &sw, &sh) && sw > 0 && sh > 0 && SDL_GetWindowSafeArea(window, &safe) && safe.w > 0 && safe.h > 0) {
        const float dx = float(w) / float(sw), dy = float(h) / float(sh);
        controls.place(float(safe.x) * dx, float(safe.y) * dy, float(safe.w) * dx, float(safe.h) * dy, size, density);
    } else {
        controls.place(0, 0, float(w), float(h), size, density);
    }
    return true;
}

void Menu::draw_touch_controls() {
    int w = 0, h = 0;
    if (!SDL_GetWindowSizeInPixels(static_cast<SDL_Window*>(display_.sdl_window()), &w, &h) || w <= 0 || h <= 0) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sx = vp->Size.x / float(w), sy = vp->Size.y / float(h);
    const auto at = [&](float x, float y) { return ImVec2(vp->Pos.x + x * sx, vp->Pos.y + y * sy); };
    const float strength = float(last_applied_.touch_opacity) / 100.0f;
    const auto shade = [&](int r, int g, int b, float a) { return IM_COL32(r, g, b, int(255 * std::min(1.0f, a * strength))); };
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    for (const host::TouchControls::Stick& s : display_.touch_controls().sticks()) {
        const ImVec2 centre = at(s.x, s.y);
        dl->AddCircleFilled(centre, s.radius * sy, shade(0, 0, 0, 0.5f));
        dl->AddCircle(centre, s.radius * sy, shade(255, 255, 255, 1), 0, 2.0f);
        dl->AddCircleFilled(at(s.x + s.to_x * s.radius, s.y - s.to_y * s.radius), s.radius * 0.45f * sy,
                            shade(255, 255, 255, s.held ? 1.4f : 0.8f));
    }
    for (const host::TouchControls::Button& b : display_.touch_controls().buttons()) {
        const ImVec2 centre = at(b.x, b.y);
        const float r = b.radius * sy;
        dl->AddCircleFilled(centre, r, b.held ? shade(255, 255, 255, 1.2f) : shade(0, 0, 0, 0.7f));
        dl->AddCircle(centre, r, shade(255, 255, 255, 1), 0, 2.0f);
        const ImU32 ink = b.held ? shade(0, 0, 0, 2) : shade(255, 255, 255, 1.6f);
        if (!*b.label) {  // the settings: three lines
            for (int k = -1; k <= 1; ++k)
                dl->AddLine(ImVec2(centre.x - r * 0.45f, centre.y + float(k) * r * 0.32f),
                            ImVec2(centre.x + r * 0.45f, centre.y + float(k) * r * 0.32f), ink, std::max(1.5f, r * 0.1f));
            continue;
        }
        const float size = r * 0.95f;
        const ImVec2 text = font->CalcTextSizeA(size, 1e9f, 0, b.label);
        dl->AddText(font, size, ImVec2(centre.x - text.x / 2, centre.y - text.y / 2), ink, b.label);
    }
}

void Menu::draw_pointer(float x, float y) {
    const VkRect2D picture = display_.presented_picture_rect();
    if (!picture.extent.width || !picture.extent.height) return;
    auto* window = static_cast<SDL_Window*>(display_.sdl_window());
    int w = 0, h = 0;
    if (!window || !SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sx = vp->Size.x / float(w), sy = vp->Size.y / float(h);
    const ImVec2 at(vp->Pos.x + (float(picture.offset.x) + (x + 1.0f) * 0.5f * float(picture.extent.width)) * sx,
                    vp->Pos.y + (float(picture.offset.y) + (1.0f - y) * 0.5f * float(picture.extent.height)) * sy);
    const float r = std::max(6.0f, float(picture.extent.height) * 0.012f * sy) * float(last_applied_.pointer_size) / 100.0f;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddCircleFilled(at, r, IM_COL32(255, 255, 255, 170));
    dl->AddCircle(at, r, IM_COL32(20, 20, 20, 230), 0, 2.0f);
    dl->AddCircleFilled(at, r * 0.3f, IM_COL32(230, 40, 40, 230));
}

void Menu::draw_frame_times() {
    const host::FrameTimes& times = display_.frame_times();
    const uint64_t now = SDL_GetTicks();
    const int cap = frame_rate_of(last_applied_);
    const double budget = cap == kUnlockedFps ? 0.0 : 1000.0 / cap;
    if (!frame_summary_.frames || now >= next_frame_summary_ || budget != frame_budget_ms_) {
        frame_summary_ = times.summary(budget);
        frame_budget_ms_ = budget;
        next_frame_summary_ = now + 125;
    }
    const auto& s = frame_summary_;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float scale = dpi_ * float(scaled_for_) / 100.0f;
    const float margin = 8.0f * scale;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + margin, vp->WorkPos.y + margin), ImGuiCond_Always);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float available = std::max(1.0f, vp->WorkSize.x - 2.0f * (margin + style.WindowPadding.x));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##frame times", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + available);
    if (s.frames == 0) {
        ImGui::TextUnformatted(tr("frame times: waiting for frames"));
    } else if (last_applied_.overlay_simple) {
        ImGui::Text("%.0f fps", s.fps);
    } else {
        ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
        if (cost_.first > 0) ImGui::Text("GPU %.2f ms   CPU (drawing) %.2f ms", cost_.first, cost_.second);
        ImGui::Text("1%% low %.1f  0.1%% low %.1f", s.low1_fps, s.low01_fps);
        ImGui::Text("p95 %.2f ms   p99 %.2f ms", s.p95_ms, s.p99_ms);
        ImGui::Text("worst %.1f ms  avg change %.2f ms", s.worst_ms, s.mean_change_ms);
        if (budget > 0) ImGui::Text("%zu / %zu over %.2f ms", s.over_budget, s.frames, budget);
        std::array<float, 240> samples;
        const auto recent = times.recent(samples);
        const float graph_max = static_cast<float>(std::clamp(std::max(s.p99_ms * 1.25, budget * 1.5), 8.0, 200.0));
        ImGui::PlotLines("##ft", recent.data(), int(recent.size()), 0, nullptr, 0.0f, graph_max,
                         ImVec2(std::min(240.0f * scale, available), 48.0f * scale));
        if (budget > 0 && !recent.empty()) {
            const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
            const float top = lo.y + style.FramePadding.y, bottom = hi.y - style.FramePadding.y;
            if (hi.x - lo.x > 2 * style.FramePadding.x && bottom > top) {
                const float y = bottom - static_cast<float>(budget) / graph_max * (bottom - top);
                ImGui::GetWindowDrawList()->AddLine(ImVec2(lo.x + style.FramePadding.x, y),
                                                    ImVec2(hi.x - style.FramePadding.x, y), IM_COL32(250, 205, 90, 180));
            }
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

void Menu::draw_hint() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // (In a small window the space about the letters would be most of it.)
    const float pad = std::min(12.0f * dpi_ * float(scaled_for_) / 100.0f, vp->WorkSize.y / 40.0f);
    const ImVec2 inner = ImGui::GetStyle().WindowPadding;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(inner.x, std::min(inner.y, vp->WorkSize.y / 40.0f)));
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + vp->WorkSize.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    const float available = std::max(1.0f, vp->WorkSize.x - 2.0f * (pad + ImGui::GetStyle().WindowPadding.x));
    // Large letters in a small window: smaller, rather than over more than a third of the game.
    std::string text = said_now();
    if (text.empty()) text = pad_words(tr(kHint), display_.face_labels());
    const float most = vp->WorkSize.y / 3.0f - pad - 2.0f * ImGui::GetStyle().WindowPadding.y, own = ImGui::GetStyle().FontSizeBase;
    int smaller = 0;
    for (float size = own; smaller < 8 && ImGui::CalcTextSize(text.c_str(), nullptr, false, available).y > most; ++smaller)
        ImGui::PushFont(nullptr, size *= 0.88f);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + available);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    while (smaller-- > 0) ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleVar();
}

void Menu::overridden_note(const char* key) {
    if (!overridden(overrides_, key)) return;
    const auto* source = override_source(overrides_, key);
    char note[256];
    if (source) SDL_snprintf(note, sizeof note, tr("(this run: %s)"), source->c_str());
    else SDL_strlcpy(note, tr("(set for this run)"), sizeof note);
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(note).x <= right) ImGui::SameLine();
    ImGui::TextDisabled("%s", note);
    tooltip("The command line or the environment sets this for this run; the file keeps what the menu sets.");
}

void Menu::unavailable_note(const char* key) {
    if (setting_works(key)) return;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", tr("Not available with this version of the game."));
    ImGui::PopStyleColor();
}

void Menu::explained(const char* text, const char* key) {
    tooltip(text);
    overridden_note(key);
}

void Menu::draw_menu() {
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) before_finger_ = s_;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    const float kOver = contrast_for_ ? 1.0f : 0.88f;  // the menu over the picture
    const bool clear_of_edges = vp->WorkSize.x < vp->Size.x || vp->WorkSize.y < vp->Size.y;
    if (clear_of_edges)  // (its ground still from edge to edge)
        ImGui::GetBackgroundDrawList()->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y),
                                                      ImGui::GetColorU32(ImGuiCol_WindowBg, kOver / ImGui::GetStyle().Colors[ImGuiCol_WindowBg].w));
    ImGui::SetNextWindowBgAlpha(clear_of_edges ? 0.0f : kOver);
    // close() clears ImGui's focus, and ImGui focuses a window by itself only when it is new or missed a frame:
    // with no frames between visits the window would open unfocused, and a controller or the keyboard can't move in it
    // (ToyCommander issue 11). So it is focused at the first frame of every visit.
    if (std::exchange(focus_next_, false)) {
        ImGui::SetNextWindowFocus();
        ImGui::SetNavCursorVisible(true);  // (the first press of a controller's A or Enter counts: a hidden highlight takes none)
    }
    ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushTextWrapPos(0.0f);
    const bool paused = game_.parked && game_.parked();
    ImGui::TextUnformatted(paused ? tr("Captain Toad: Treasure Tracker - settings (the game is paused)")
                                 : tr("Captain Toad: Treasure Tracker - settings"));
    ImGui::PopTextWrapPos();
    const ImGuiStyle& st = ImGui::GetStyle();
    const float buttons = ImGui::CalcTextSize(tr(kCloseLabel)).x + ImGui::CalcTextSize(tr("Quit the game")).x +
                          4 * st.FramePadding.x + st.ItemSpacing.x;
    const float available = ImGui::GetContentRegionAvail().x;
    const float offset = available - buttons;
    if (offset >= ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x + st.ItemSpacing.x)
        ImGui::SameLine(ImGui::GetCursorPosX() + offset);
    if (ImGui::Button(L(kCloseLabel))) close_asked_ = true;  // tick() closes it, once the frame is built
    if (available >= buttons) ImGui::SameLine();
    // Asked first: the button sits beside Close, where a controller's press or a slip of the mouse lands, and quitting
    // loses what the game hasn't saved.
    if (ImGui::Button(L("Quit the game"))) ImGui::OpenPopup(L("Quit the game?"));
    if (question_open(L("Quit the game?"))) {
        const float text_width = std::max(1.0f, vp->WorkSize.x - st.WindowPadding.x * 2.0f);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::min(text_width, ImGui::GetFontSize() * 28.0f));
        ImGui::TextUnformatted(tr("Quit Captain Toad: Treasure Tracker? Progress since the game last saved is lost."));
        ImGui::PopTextWrapPos();
        if (answer(L("Keep playing")) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();  // (the controller's first press keeps playing)
        beside_in_question(L("Quit"));
        if (answer(L("Quit"))) {
            quit_ = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::Separator();
    ImGui::PushTextWrapPos(0.0f);
    if (!writable_) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), tr("The settings file can't be written: changes last until the game closes."));
    if (!restart_notice_.empty()) ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), tr("From the next start: %s."), restart_notice_.c_str());
    ImGui::PopTextWrapPos();
    if (next_player_ != game_.player) {
        const auto next = std::ranges::find(players_, next_player_, &save::Player::number);
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "%s",
                           filled("{0} plays from the next start.", next != players_.end() ? player_text(*next) : std::to_string(next_player_)).c_str());
    }
    if ((!restart_notice_.empty() || next_player_ != game_.player) && game_.can_start_again) {
        if (wide_button("Restart the game")) ImGui::OpenPopup(L("Restart the game?"));
        if (confirmed(L("Restart the game?"), "Restart Captain Toad: Treasure Tracker? Progress since the game last saved is lost.",
                      L("Keep playing"), L("Restart")))
            quit_ = again_ = true;
    }
    // The shoulder buttons turn the pages (on a keyboard Ctrl+Page Up and Page Down): from deep in a long one, a controller
    // had to climb back to the tabs.
    const int page_count = game_.mods ? 5 : 4;
    int turn_to = -1;
    if (capture_ < 0 && !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
        // (On a Mac Dear ImGui calls the Command key Ctrl and the Ctrl key Super: either will do there.)
        const ImGuiIO& io = ImGui::GetIO();
        const bool ctrl = io.KeyCtrl || (io.ConfigMacOSXBehaviors && io.KeySuper);
        const int step = int(ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (ctrl && ImGui::IsKeyPressed(ImGuiKey_PageDown, false))) -
                         int(ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (ctrl && ImGui::IsKeyPressed(ImGuiKey_PageUp, false)));
        if (step) turn_to = (page_ + step + page_count) % page_count;
    }
    if (!display_.controllers().empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", pad_words(tr("LB and RB: the other pages."), display_.face_labels()).c_str());
        ImGui::PopTextWrapPos();
    }
    // Each page moves by itself under the title and the tabs, so Close and the other pages are always there; in a window
    // too low for that everything moves together, from the page's top.
    bool own_scroll = false;
    const auto page = [&](const char* label, int number) {
        if (!ImGui::BeginTabItem(label, nullptr, turn_to == number ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None)) return false;
        const bool turned = std::exchange(page_, number) != number;
        page_widest = &widest_label[number];
        own_scroll = vp->WorkSize.y - ImGui::GetCursorPosY() >= 0.6f * vp->WorkSize.y;
        if (own_scroll) ImGui::BeginChild(ImGui::GetID(number + 1), ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        if (turned) ImGui::SetScrollY(0);
        // (Turned by a button, the first item of the page has the focus: that of the page before is gone.)
        if (turned && std::exchange(page_turned_, false) && GImGui->NavWindow) ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);
        ImGui::PushItemWidth(field_width(std::exchange(*page_widest, 0.0f)));
        ImGui::PushTextWrapPos(0.0f);  // (a long line ran off the edge of a narrow window)
        return true;
    };
    const auto page_end = [&] {
        ImGui::PopTextWrapPos();
        ImGui::PopItemWidth();
        if (own_scroll) ImGui::EndChild();
        ImGui::EndTabItem();
    };
    page_turned_ = page_turned_ || turn_to >= 0;
    if (ImGui::BeginTabBar("pages", ImGuiTabBarFlags_FittingPolicyScroll)) {
        if (page(L("Controls"), 0)) controls_page(), page_end();
        if (page(L("Display"), 1)) display_page(), page_end();
        if (page(L("Sound"), 2)) sound_page(), page_end();
        if (page(L("Console"), 3)) console_page(), page_end();
        if (game_.mods && page(L("Mods"), 4)) mods_page(), page_end();
        ImGui::EndTabBar();
    }
    // What is said meanwhile, over the page's foot: at its end it stood where nobody had scrolled to.
    if (const std::string said = said_now(); !said.empty()) {
        const float pad = ImGui::GetFontSize() * 0.6f, wrap = std::max(1.0f, vp->WorkSize.x - 4 * pad);
        const ImVec2 size = ImGui::CalcTextSize(said.c_str(), nullptr, false, wrap);
        const ImVec2 at(vp->WorkPos.x + 2 * pad, vp->WorkPos.y + vp->WorkSize.y - 2 * pad - size.y);
        ImDrawList* const over = ImGui::GetForegroundDrawList();
        over->AddRectFilled(ImVec2(at.x - pad, at.y - pad), ImVec2(at.x + size.x + pad, at.y + size.y + pad), IM_COL32(20, 45, 80, 245), pad * 0.5f);
        over->AddText(ImGui::GetFont(), ImGui::GetFontSize(), at, IM_COL32_WHITE, said.c_str(), nullptr, wrap);
    }
    follow_finger();
    ImGui::End();
}

// A finger drawn up or down moves the page or the open list, wherever it came down (the scroll bar is too thin for one).
// What it came down on lets go of it, and a slider it had already moved goes back.
void Menu::follow_finger() {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.MouseDown[ImGuiMouseButton_Left] || io.MouseSource != ImGuiMouseSource_TouchScreen || capture_ >= 0) {
        finger_ = Finger::away;
        return;
    }
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        ImGuiWindow* const under = GImGui->HoveredWindow;
        dragged_ = under ? under->ID : 0;
        finger_ = under ? Finger::down : Finger::away;
    }
    float by = io.MouseDelta.y;
    if (finger_ == Finger::down) {
        const ImVec2 way = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
        const float far = ImGui::GetFontSize() * 0.6f;
        if (std::fabs(way.y) > far && std::fabs(way.y) > std::fabs(way.x)) {
            finger_ = Finger::moves_page;
            by = way.y;  // (the page stays under the finger)
            ImGui::ClearActiveID();
            s_ = before_finger_;
        } else if (std::fabs(way.x) > far) {
            finger_ = Finger::away;  // (a slider's)
        }
    }
    if (finger_ == Finger::moves_page)
        if (ImGuiWindow* const window = ImGui::FindWindowByID(dragged_))
            ImGui::SetScrollY(window, std::clamp(window->Scroll.y - by, 0.0f, window->ScrollMax.y));
}

void Menu::controls_page() {
    ImGui::SeparatorText(L("Controllers"));
    const auto devices = display_.controllers();
#if defined(__ANDROID__) || defined(QILIN_IOS)
    if (devices.empty()) ImGui::TextDisabled(tr("None connected: the touch screen plays."));
#else
    if (devices.empty()) ImGui::TextDisabled(tr("None connected: the keyboard and mouse play."));
#endif
    for (const std::string& name : display_.refused_pads())
        ImGui::TextWrapped(tr("%s: connected, but this account may not read it. Install the steam-devices package (or its udev "
                           "rules), then connect it again."), name.c_str());
    for (const auto& device : devices)
        if (device.battery >= 0)
            ImGui::TextDisabled("%s", (device.charging ? filled("{0}: battery at {1}%, charging", device.name, std::to_string(device.battery))
                                                       : filled("{0}: battery at {1}%", device.name, std::to_string(device.battery))).c_str());
    std::string* const chosen[2] = {&s_.controller1, &s_.controller2};
    const auto select_pad = [&](const char* label, int player) {
        std::string& selected = *chosen[player];
        std::string preview = selected.empty() ? tr("Automatic") : tr("Saved controller (disconnected)");
        for (const auto& device : devices)
            if (device.key == selected) preview = device.name;
        if (ImGui::BeginCombo(F(label), preview.c_str())) {
            if (pick(tr("Automatic"), selected.empty())) selected.clear();
            for (const auto& device : devices) {
                const bool taken = *chosen[1 - player] == device.key;
                ImGui::PushID(int(device.id));
                ImGui::BeginDisabled(taken);
                if (pick(device.name, selected == device.key)) selected = device.key;
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    };
    select_pad("Player one controller", 0);
    explained("Automatic: the players have their controllers in the order each first had a button pressed.", "controller1");
    select_pad("Player two controller", 1);
    explained("Automatic: the players have their controllers in the order each first had a button pressed.", "controller2");
    ImGui::BeginDisabled(!s_.controller1.empty() && !s_.controller2.empty());
    if (wide_button("Reset automatic player order")) display_.reset_player_order();
    ImGui::EndDisabled();
    tooltip("Forgets who came first: the next controller with a button pressed is player one's.");
    percent("Stick press threshold", s_.stick_threshold, 5, 95);
    explained("How far a stick has to be pushed to count as pressed that way, as when choosing in a list.", "stick_threshold");
    percent("Trigger press threshold", s_.trigger_threshold, 5, 95);
    explained("How far a trigger has to be pulled to count as pressed.", "trigger_threshold");
    percent("Stick dead zone", s_.stick_deadzone, 0, 95);
    explained("Increase this if a stick moves the game while centred. This applies to movement, camera and pointer.", "stick_deadzone");
    tick_box("Circular stick response", &s_.circular_sticks);
    explained("Measure the dead zone from the centre. Diagonal stick travel stays within a circle when using a controller or keys.", "circular_sticks");
    percent("Stick response curve", s_.stick_curve, 50, 300);
    explained("100% is linear. Lower values increase the response near the centre. Higher values give finer control.", "stick_curve");
    tick_box("Swap left and right stick movement", &s_.swap_sticks);
    explained("Swap the analogue directions on controllers that have two sticks. Stick buttons stay assigned as shown below.", "swap_sticks");
    int speed = int(s_.fast_speed);
    ImGui::BeginDisabled(!setting_works("fast_speed"));
    if (ImGui::SliderInt(F("Fast forward speed"), &speed, 2, 4, "%dx", ImGuiSliderFlags_AlwaysClamp)) s_.fast_speed = unsigned(speed);
    ImGui::EndDisabled();
    overridden_note("fast_speed");
    unavailable_note("fast_speed");
    tick_box("Press once for fast forward and the hidden HUD", &s_.switch_held);
    explained("Their button switches them on, and off when pressed again. Otherwise they last while the button is held.", "switch_held");
    const auto button_or_none = [&](const char* label, Control& c) {
        if (!ImGui::BeginCombo(label, is_button(c) ? tr(control_label(c)) : tr("Off"))) return;
        if (pick(tr("Off"), !is_button(c))) c = kControlCount;
        for (unsigned b = 0; b < kControlCount; ++b) {
            if (!is_button(Control(b))) continue;
            ImGui::PushID(int(b));
            if (pick(tr(control_label(Control(b))), c == Control(b))) c = Control(b);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    };
    button_or_none(F("Button that stays pressed"), s_.kept_button);
    explained("Press it once and it stays pressed until you press it again: no need to hold it.", "kept_button");
    button_or_none(F("Left stick turns the camera with"), s_.camera_button);
    explained("While this button is held, the left stick turns the camera: for playing with one stick. The same button as above "
              "switches it with one press.", "camera_button");
    percent("Rumble strength", s_.rumble_strength, 0, 100);
    overridden_note("rumble_strength");
    beside("Try it");
    ImGui::BeginDisabled(devices.empty() || !s_.rumble_strength);
    if (ImGui::Button(L("Try it"))) try_rumble(s_.rumble_strength);
    ImGui::EndDisabled();
    tick_box("Say when a controller's battery is nearly empty", &s_.battery_warning);
    overridden_note("battery_warning");
    controller_test(devices);
    tick_box("Motion controls", &s_.motion_controls);
    explained("A controller with motion sensors (DualSense, DualShock 4, Switch Pro, Joy-Con) is the Switch's motion sensor. "
            "The Recentre control (below) faces it ahead again.", "motion_controls");
    tick_box("Right stick turns the motion sensor (two players)", &s_.stick_motion);
    explained("A controller without motion sensors aims with its right stick while the game reads it as one Joy-Con held "
            "sideways, as in the two-player mode.", "stick_motion");
    tick_box("Keyboard is player one when there's one controller", &s_.keyboard_player);
    explained("The two-player mode with a single controller: the keyboard plays the first player, the controller the second.", "keyboard_player");

    ImGui::SeparatorText(L("Touch screen and motion"));
    static constexpr std::array<const char*, 3> kTouchPads = {"Automatic", "On", "Off"};
    choice("Controller on the touch screen", s_.touch_controls, kTouchPads);
    explained("Sticks and buttons drawn over the picture. Automatic: on a phone or tablet while it is played by touch, "
            "not with a controller, keyboard or mouse. Fingers beside them touch the game's own touch screen.", "touch_controls");
    if (s_.touch_controls != TouchPad::off) {
        percent("Its size", s_.touch_size, 50, 150);
        overridden_note("touch_size");
        percent("Its strength", s_.touch_opacity, 10, 100);
        overridden_note("touch_opacity");
    }
    ImGui::TextDisabled(tr("The mouse is the touch screen: its left button touches."));
    tick_box("Right stick pointer", &s_.stick_pointer);
    explained("A button switches the right stick to a pointer on the touch screen; another touches while it's on. Docked, the stick turns the motion sensor instead.", "stick_pointer");
    ImGui::BeginDisabled(!s_.stick_pointer);
    const auto button_choice = [&](const char* label, Control& c, Control other) {
        if (ImGui::BeginCombo(F(label), tr(control_label(c)))) {
            for (unsigned b = 0; b < kControlCount; ++b) {
                if (!is_button(Control(b)) || Control(b) == other) continue;
                ImGui::PushID(int(b));
                if (pick(tr(control_label(Control(b))), c == Control(b))) c = Control(b);
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    };
    button_choice("Pointer on and off", s_.pointer_toggle, s_.pointer_touch);
    overridden_note("pointer_toggle");
    button_choice("Pointer touch", s_.pointer_touch, s_.pointer_toggle);
    overridden_note("pointer_touch");
    percent("Pointer speed", s_.pointer_speed, 10, 300);
    overridden_note("pointer_speed");
    percent("Pointer size", s_.pointer_size, 100, 400);
    overridden_note("pointer_size");
    ImGui::EndDisabled();
    tick_box("Mouse turns the motion sensor (right button held)", &s_.mouse_gyro);
    overridden_note("mouse_gyro");
    ImGui::BeginDisabled(!s_.mouse_gyro);
    percent("Motion sensitivity", s_.gyro_sensitivity, 5, 100, "%d");
    explained("Hundredths of a turn for the mouse moved across the whole picture.", "gyro_sensitivity");
    ImGui::EndDisabled();

    ImGui::SeparatorText(L("Camera"));
    unavailable_note("mouse_camera");
    ImGui::BeginDisabled(!setting_works("mouse_camera"));
    percent("Camera stick sensitivity", s_.camera_stick_sensitivity, 25, 200);
    overridden_note("camera_stick_sensitivity");
    tick_box("Invert horizontal camera", &s_.invert_camera_x);
    overridden_note("invert_camera_x");
    tick_box("Invert vertical camera", &s_.invert_camera_y);
    overridden_note("invert_camera_y");
    tick_box("Mouse turns the camera", &s_.mouse_camera);
    overridden_note("mouse_camera");
    ImGui::BeginDisabled(!s_.mouse_camera);
    tick_box("Hold the middle mouse button to turn", &s_.mouse_camera_hold_middle);
    overridden_note("mouse_camera_hold_middle");
    percent("Mouse camera sensitivity", s_.mouse_sensitivity, 10, 400);
    overridden_note("mouse_sensitivity");
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    if (wide_button("Sticks, touch and camera back to the defaults")) ImGui::OpenPopup(L("Sticks, touch and camera back to the defaults?"));
    if (confirmed(L("Sticks, touch and camera back to the defaults?"), "Put everything above back to its defaults? The controllers chosen and the "
                                                                     "buttons below stay as they are."))
        default_handling(s_);

    ImGui::SeparatorText(L("The Switch controller"));
    ImGuiIO& io = ImGui::GetIO();
    const auto* alternate = overrides_.bindings.get();
    if (const auto* source = override_source(overrides_, "bindings"))
        ImGui::TextWrapped(tr("Bindings for this run come from %s."), source->c_str());
    const bool capturing = capture_ >= 0;
    ImGui::BeginDisabled(capturing);
    if (!capturing && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_F)) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint(F("Filter"), tr("Button, key, or pad input"), binding_filter_.data(),
                             binding_filter_.size(), ImGuiInputTextFlags_EscapeClearsAll);
    tick_box("Unbound controls only", &unbound_only_);
    if (binding_filter_[0] || unbound_only_) {
        beside("Clear filters");
        if (wide_button("Clear filters")) {
            binding_filter_.fill(0);
            unbound_only_ = false;
        }
    }
    ImGui::EndDisabled();
    const std::string_view query(binding_filter_.data());
    const std::array<host::FaceLabel, 4> labels = display_.face_labels();
    // What is held now, by the bindings: its row lights up.
    const auto& bound = alternate ? alternate->controls : s_.controls;
    if (!std::ranges::equal(tested_, bound)) {
        std::ranges::copy(bound, std::begin(tested_));
        tester_.look_up(tested_, [](const char* name, void* d) { return static_cast<host::Display*>(d)->key_code(name); }, &display_);
    }
    int key_count = 0;
    const bool* const keys = display_.keys_down(key_count);
    const uint32_t pressed = capture_ < 0 ? tester_.active_controls(display_.pad_state(-1), keys, key_count) : 0;
    unsigned visible = 0;
    if (ImGui::BeginTable("bindings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        // The last column holds its buttons in full: beside each other where there is room, else one below the other.
        const ImGuiStyle& look = ImGui::GetStyle();
        const float add = ImGui::CalcTextSize(tr("Add")).x + 2 * look.FramePadding.x;
        const float reset = ImGui::CalcTextSize(tr("Reset")).x + 2 * look.FramePadding.x;
        const float both = add + look.ItemSpacing.x + reset;
        const bool in_line = both <= ImGui::GetContentRegionAvail().x * 0.2f;
        ImGui::TableSetupColumn(L("Button"), ImGuiTableColumnFlags_WidthStretch, 0.35f);
        ImGui::TableSetupColumn(L("Pressed by (click one to remove it)"), ImGuiTableColumnFlags_WidthStretch, 0.55f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed,
                                in_line ? both : std::min(std::max(add, reset), ImGui::GetContentRegionAvail().x * 0.3f));
        ImGui::TableHeadersRow();
        for (unsigned c = 0; c < kControlCount; ++c) {
            const auto& list = alternate ? alternate->controls[c] : s_.controls[c];
            const auto control = Control(c);
            if (capture_ != int(c)) {
                if (unbound_only_ && !list.empty()) continue;
                if (!query.empty()) {
                    std::string searchable = std::string(control_label(control)) + ' ' + tr(control_label(control)) + ' ' + control_name(control);
                    for (const auto& input : list) {
                        searchable += ' ' + input_label(input, labels);
                        searchable += ' ' + binding_text(input);
                    }
                    if (!binding_filter_matches(query, searchable)) continue;
                }
            }
            ++visible;
            ImGui::PushID(int(c));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(0.0f);
            if (pressed & (1u << c)) {  // (its row lighter too: green alone says nothing to some eyes)
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(255, 255, 255, 60));
                ImGui::TextColored(ImVec4(0.45f, 1.0f, 0.45f, 1.0f), "%s", tr(control_label(control)));
            }
            else ImGui::TextUnformatted(tr(control_label(control)));
            ImGui::PopTextWrapPos();
            ImGui::TableNextColumn();
            if (capture_ == int(c)) {
                const uint64_t left = capture_until_ > SDL_GetTicks() ? (capture_until_ - SDL_GetTicks() + 999) / 1000 : 0;
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), tr("Press a key or a pad button... (Esc: cancel, %u s)"),
                                   unsigned(left));
            } else {
                unavailable_note(control_name(control));
                ImGui::BeginDisabled(alternate != nullptr || capture_ >= 0);
                if (list.empty()) ImGui::TextDisabled(tr("unused"));
                for (size_t i = 0; i < list.size(); ++i) {
                    ImGui::PushID(int(i));
                    const std::string label = input_label(list[i], labels);
                    if (i) {
                        const ImGuiStyle& style = ImGui::GetStyle();
                        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
                        const float width = ImGui::CalcTextSize(label.c_str(), nullptr, true).x + 2 * style.FramePadding.x;
                        if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
                    }
                    if (cell_button(label.c_str())) {
                        auto& saved = s_.controls[c];
                        saved.erase(saved.begin() + std::ptrdiff_t(i));
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
                ImGui::EndDisabled();
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(alternate != nullptr || capture_ >= 0 || !setting_works(control_name(control)));
            if (cell_button(L("Add"))) {
                capture_ = int(c);
                capture_until_ = SDL_GetTicks() + kCaptureMs;
                capture_held_ = display_.buttons_for_menu() & ~kMouseBits;
                banner_until_ = 0;
                // The mouse and the pad's navigation are the control's to take until it's set.
                io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableGamepad) | ImGuiConfigFlags_NoMouse;
            }
            if (in_line) ImGui::SameLine();
            if (cell_button(L("Reset"))) {
                const unsigned moved = restore_control_defaults(s_, control);
                std::string said = filled("{0} restored to its defaults.", tr(control_label(control)));
                if (moved) said += ' ' + filled("Inputs taken back from other buttons: {0}.", std::to_string(moved));
                notify(said);
            }
            tooltip("Restore this control's positional defaults. Inputs assigned elsewhere move back to this control.");
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!visible && (!query.empty() || unbound_only_)) ImGui::TextDisabled(tr("No controls match."));
    ImGui::BeginDisabled(alternate != nullptr || capture_ >= 0);
    // Asked first: one press put every binding back, with no way to undo it.
    if (wide_button("Defaults: face buttons by position")) defaults_by_label_ = false, ImGui::OpenPopup(L("Back to the defaults?"));
    tooltip("The pad's bottom button is the Switch's B and its right one A, where they are on a Switch controller.");
    beside("Defaults: face buttons by label");
    if (wide_button("Defaults: face buttons by label")) defaults_by_label_ = true, ImGui::OpenPopup(L("Back to the defaults?"));
    tooltip("The buttons printed A, B, X and Y on the pad used last are the Switch's A, B, X and Y (on a Nintendo "
            "pad, the same as by position).");
    if (wide_button("Left hand alone")) one_hand_left_ = true, ImGui::OpenPopup(L("Buttons for one hand?"));
    tooltip("The left stick walks, and turns the camera while the left trigger is held. The D-pad is A, B, X and Y, by place.");
    beside("Right hand alone");
    if (wide_button("Right hand alone")) one_hand_left_ = false, ImGui::OpenPopup(L("Buttons for one hand?"));
    tooltip("The right stick walks, and turns the camera while the right trigger is held.");
    ImGui::EndDisabled();
    if (confirmed(L("Buttons for one hand?"), "Set every button for playing with one hand? The ones you set are lost."))
        one_hand_controls(s_, one_hand_left_);
    if (confirmed(L("Back to the defaults?"), "Put every button back to its default inputs? The ones you set are lost.")) {
        if (defaults_by_label_) default_controls(s_, true, display_.face_labels());
        else default_controls(s_, false);
    }
    ImGui::TextDisabled(tr("These are player one's buttons. Player two's controller keeps the usual ones."));
    ImGui::TextDisabled(tr("An input works one button: added to another, it moves there. The sticks themselves are always the Switch's sticks."));
#if !defined(__ANDROID__) && !defined(QILIN_IOS)
    ImGui::TextDisabled("%s", pad_words(tr("F1 or Esc (controller: Back + Start): this menu. F3: frame times. F9 or F12: save a "
                                           "picture. F11 or Alt+Enter: full screen."), labels).c_str());
#endif
}

// Every controller's sticks, triggers and buttons as they are now: a stick that drifts, a button that sticks, and how
// large a dead zone it takes.
void Menu::controller_test(const std::vector<host::Display::Controller>& devices) {
    if (devices.empty() || !part("Test the controllers")) return;
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    const float size = ImGui::GetFontSize() * 5.0f, r = size * 0.5f;
    const ImU32 line = IM_COL32(200, 200, 200, 255), zone = IM_COL32(250, 205, 90, 200), dot = IM_COL32(115, 255, 115, 255);
    for (const auto& device : devices) {
        SDL_Gamepad* const pad = SDL_GetGamepadFromID(device.id);
        if (!pad) continue;
        ImGui::PushID(int(device.id));
        ImGui::TextUnformatted(device.name.c_str());
        const auto axis = [&](SDL_GamepadAxis a) { return std::clamp(float(SDL_GetGamepadAxis(pad, a)) / 32767.0f, -1.0f, 1.0f); };
        const std::pair<SDL_GamepadAxis, SDL_GamepadAxis> sticks[] = {{SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY},
                                                                      {SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY}};
        const ImVec2 at = ImGui::GetCursorScreenPos();
        for (int i = 0; i < 2; ++i) {
            const ImVec2 centre(at.x + r + float(i) * (size + ImGui::GetStyle().ItemSpacing.x), at.y + r);
            const float x = axis(sticks[i].first), y = axis(sticks[i].second);
            dl->AddCircle(centre, r, line);
            dl->AddCircle(centre, r * float(last_applied_.stick_deadzone) / 100.0f, zone);
            dl->AddCircleFilled(ImVec2(centre.x + x * r, centre.y + y * r), r * 0.1f, dot);
        }
        ImGui::Dummy(ImVec2(2 * size + ImGui::GetStyle().ItemSpacing.x, size));
        ImGui::Text("%+.2f %+.2f   %+.2f %+.2f", double(axis(SDL_GAMEPAD_AXIS_LEFTX)), double(axis(SDL_GAMEPAD_AXIS_LEFTY)),
                    double(axis(SDL_GAMEPAD_AXIS_RIGHTX)), double(axis(SDL_GAMEPAD_AXIS_RIGHTY)));
        const float width = size + ImGui::GetStyle().ItemSpacing.x * 0.5f;
        ImGui::ProgressBar(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), ImVec2(width, 0), "LT");
        ImGui::SameLine();
        ImGui::ProgressBar(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), ImVec2(width, 0), "RT");
        std::string held;
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b)
            if (SDL_GetGamepadButton(pad, SDL_GamepadButton(b)))
                if (const char* name = SDL_GetGamepadStringForButton(SDL_GamepadButton(b))) held += (held.empty() ? "" : ", ") + std::string(name);
        ImGui::TextWrapped("%s", filled("Held now: {0}", held.empty() ? "-" : held).c_str());
        if (SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO)) ImGui::TextDisabled(tr("It has motion sensors."));
        ImGui::PopID();
    }
    ImGui::TextDisabled(tr("The yellow circle is the dead zone: a stick let go should rest inside it."));
    ImGui::TreePop();
}

void Menu::display_page() {
    ImGui::BeginDisabled(!setting_works("photo_mode"));
    if (wide_button("Photo mode")) photo_asked_ = close_asked_ = true;
    ImGui::EndDisabled();
    tooltip("The game stands still and you move the camera. What lies outside the game's own picture can be missing from yours.");
    unavailable_note("photo_mode");
    bool original = bool(s_.enhanced_display);
    if (tick_box("Original", &original)) set_original_display(s_, original);
    if (original) {
        ImGui::TextWrapped(tr("Resume the game to compare. Display settings that require a restart still apply. Untick Original to restore your settings."));
        return;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr("Quality, all at once:"));
    beside("Light");
    if (ImGui::Button(L("Light"))) set_picture_preset(s_, PicturePreset::light);
    tooltip("For a weak graphics card or a long battery life: drawn at 75% and shown larger with FSR 1, no anti-aliasing.");
    beside("Balanced");
    if (ImGui::Button(L("Balanced"))) set_picture_preset(s_, PicturePreset::balanced);
    tooltip("The display's own resolution, SMAA, shadows twice as fine and 8x anisotropic filtering.");
    beside("Best");
    if (ImGui::Button(L("Best"))) set_picture_preset(s_, PicturePreset::best);
    tooltip("For a fast graphics card: twice the display's resolution, SMAA, shadows four times as fine and 16x anisotropic filtering.");
    const bool use_fsr3 = s_.fsr3_mode != Fsr3Mode::off && display_.gpu().fsr3_storage_images;
    ImGui::SeparatorText(L("Window"));
#if !defined(__ANDROID__) && !defined(QILIN_IOS)
    tick_box("Full screen", &s_.fullscreen);
    overridden_note("fullscreen");
    if (!std::exchange(monitors_loaded_, true)) monitors_ = display_.monitors();
    device_choice("Monitor", s_.monitor, "The main one", &monitors_, [&]() -> const auto& { return monitors_; });
    overridden_note("monitor");
    if (const auto& note = display_.mode_note(); !note.empty()) ImGui::TextWrapped("%s", note.c_str());
#endif
    static constexpr std::array<const char*, 5> kAspects = {"16:9 (the game's own)", "16:10 (16:9 with bars)", "21:9",
                                                             "32:9", "The window's"};
    ImGui::BeginDisabled(!setting_works("aspect"));
    choice("Aspect ratio", s_.aspect, kAspects);
    ImGui::EndDisabled();
    tooltip("Wider than 16:9 shows more of the level at the sides. 21:9 and 32:9 take the display's exact shape when "
            "it is close (3440x1440, 2560x1080).");
    overridden_note("aspect");
    unavailable_note("aspect");
    static constexpr std::array<const char*, 2> kHud = {"At the screen's edges", "In the 16:9 middle"};
    ImGui::BeginDisabled(s_.aspect == Aspect::r16_9 || s_.aspect == Aspect::r16_10 || !setting_works("hud"));
    choice("HUD", s_.hud, kHud);
    ImGui::EndDisabled();
    tooltip("Wider than 16:9: the HUD's sides at the edges of the screen, or all of it in the middle. Never stretched. "
            "Changes at once.");
    overridden_note("hud");
    unavailable_note("hud");
    ImGui::BeginDisabled(!game_.pause);
#if !defined(__ANDROID__) && !defined(QILIN_IOS)  // (where the system pauses the app itself)
    tick_box("Pause when the game window loses focus", &s_.pause_unfocused);
    overridden_note("pause_unfocused");
    tick_box("Pause after the computer slept or its screen went dark", &s_.pause_asleep);
    overridden_note("pause_asleep");
#endif
    tick_box("Pause when a controller is disconnected", &s_.pause_on_disconnect);
    overridden_note("pause_on_disconnect");
    ImGui::EndDisabled();

    ImGui::SeparatorText(L("Resolution"));
    {
        int now = 0;  // auto, then kScales
        for (size_t i = 0; i < std::size(kScales); ++i)
            if (kScales[i] == s_.internal_scale) now = int(i) + 1;
        std::array<std::string, std::size(kScales) + 1> names;
        names[0] = tr("Auto (the window's height)");
        // Percent of the picture's size on the display, as the setting is: the sizes from the window's picture (a
        // 2560x1440 one's 100% is 2560x1440, not the 1920x1080 it said), the Switch's own without a window.
        unsigned pw = s_.mode == Mode::handheld ? 1280 : 1920, ph = s_.mode == Mode::handheld ? 720 : 1080;
        if (auto* shown = static_cast<SDL_Window*>(display_.sdl_window()); shown) {
            int sw = 0, sh = 0;
            if (SDL_GetWindowSizeInPixels(shown, &sw, &sh) && sw > 0 && sh > 0) {
                const PictureArea a = picture_area_of(last_applied_, unsigned(sw), unsigned(sh));
                pw = a.width, ph = a.height;
                if (last_applied_.scaling == host::Scaling::stretch) {
                    const float aspect = display_aspect_of(last_applied_, float(sw) / float(sh));
                    const auto drawn = nx::game::plan_display(aspect, float(ph) / nx::game::kDockedHeight);
                    pw = drawn.width, ph = drawn.height;
                }
            }
        }
        for (size_t i = 0; i < std::size(kScales); ++i) {
            char text[48];
            const unsigned w = pw, h = ph;
            std::snprintf(text, sizeof text, "%u%% (%ux%u)", kScales[i], w * kScales[i] / 100, h * kScales[i] / 100);
            names[i + 1] = text;
        }
        ImGui::BeginDisabled(!setting_works("internal_scale"));
        if (ImGui::BeginCombo(F("Internal resolution"), names[size_t(now)].c_str())) {
            for (size_t i = 0; i < names.size(); ++i) {
                ImGui::PushID(int(i));
                if (pick(names[i], int(i) == now)) s_.internal_scale = i ? kScales[i - 1] : 0;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        tooltip("The game's resolution, in percent of the picture's size on the display (100%: the display's own; "
                "auto is 100%). With integer scaling, a whole multiple of it, so the picture shrinks to the display by "
                "whole pixels. Higher is sharper and needs a faster GPU.");
        overridden_note("internal_scale");
        unavailable_note("internal_scale");
        ImGui::BeginDisabled(use_fsr3 || !setting_works("adaptive_resolution"));
        tick_box("Lower the resolution when the game is too slow", &s_.adaptive_resolution);
        ImGui::EndDisabled();
        tooltip("The 3D scene is drawn with fewer lines, down to half, while the graphics card can't keep up, and in full "
                "again once it can. The HUD stays sharp. Not with FSR 3. Changes at once.");
        overridden_note("adaptive_resolution");
        // What the frame buffer will be: the picture's size on the window times the factor, limited by the effect
        // textures' memory at the widest shapes (nx::game::pick_scale, as the engine picks it at the start).
        int iw = 0, ih = 0;
        auto* window = static_cast<SDL_Window*>(display_.sdl_window());
        const bool sized = window && SDL_GetWindowSizeInPixels(window, &iw, &ih) && iw > 0 && ih > 0;
        const Settings& e = last_applied_;
        if (sized) {
            const PictureArea a = picture_area_of(e, unsigned(iw), unsigned(ih));
            const float aspect = display_aspect_of(e, float(iw) / float(ih));
            const bool whole = e.scaling == host::Scaling::integer;
            const nx::game::ScalePick k = nx::game::pick_scale(aspect, a.height, internal_factor_of(e), whole,
                                                               nx::game::kMaxTexturePool,
                                                               display_.gpu().properties.limits.maxImageDimension2D);
            const nx::game::DisplayPlan p = nx::game::plan_display(aspect, k.scale);
            ImGui::Text(tr("x%.*f of the picture's %ux%u: %ux%u"), whole ? 0 : 2, double(k.factor), a.width, a.height,
                        p.width, p.height);
            if (k.limited)
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f),
                                   tr("Limited from x%.*f: the game's effect textures need more memory than there is."),
                                   whole ? 0 : 2, double(k.asked));
        }
    }
    static constexpr std::array<const char*, 3> kScaling = {"Integer (sharpest)", "Fit", "Stretch"};
    choice("Scaling", s_.scaling, kScaling);
    explained("How the picture fills the window. Integer: only whole multiples, so all its pixels are the same size. Fit: as large "
              "as its shape allows. Stretch: the whole window, out of shape.", "scaling");
    ImGui::BeginDisabled(s_.look == host::Look::crt);  // (the television's picture is always blended between its lines)
    tick_box("Smooth", &s_.smooth);
    ImGui::EndDisabled();
    explained("Blends neighbouring pixels where the picture is shown larger than it is drawn. Off: hard edges.", "smooth");
    beside("Area downscaling", true);
    tick_box("Area downscaling", &s_.area_downscale);
    explained("A picture drawn larger than the window is shrunk by averaging (off: bilinear).", "area_downscale");
    const bool fsr = !use_fsr3 && display_.fsr_available() && s_.scaling != host::Scaling::integer;
    ImGui::BeginDisabled(!fsr);
    tick_box("FSR 1", &s_.fsr);
    ImGui::EndDisabled();
    explained("AMD's enlarging, sharper than Smooth. It works only where the picture is drawn smaller than it is shown: an internal "
              "resolution under 100%.", "fsr");
    ImGui::BeginDisabled(!fsr || !s_.fsr);
    percent("FSR sharpness", s_.sharpness, 0, 100);
    ImGui::EndDisabled();
    overridden_note("sharpness");

    ImGui::SeparatorText(L("The 3D scene"));
    ImGui::BeginDisabled(!setting_works("field_of_view"));
    percent("Field of view", s_.field_of_view, 70, 130);
    explained("How much the 3D cameras take in: more shows more of the level, smaller.", "field_of_view");
    char distance_label[24];
    std::snprintf(distance_label, sizeof distance_label, "%ux", s_.draw_distance);
    if (ImGui::BeginCombo(F("Draw distance"), s_.draw_distance == 1 ? tr("Original (1x)") : distance_label)) {
        for (const unsigned distance : {1u, 2u, 4u, 8u, 16u}) {
            std::snprintf(distance_label, sizeof distance_label, "%ux", distance);
            ImGui::PushID(int(distance));
            if (pick(distance == 1 ? tr("Original (1x)") : distance_label, s_.draw_distance == distance)) s_.draw_distance = distance;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    explained("How far away the level is still drawn.", "draw_distance");
    ImGui::EndDisabled();
    unavailable_note("field_of_view");
    ImGui::BeginDisabled(!setting_works("camera_shake"));
    tick_box("The picture shakes with blows and falls", &s_.camera_shake);
    ImGui::EndDisabled();
    explained("Off: the camera stays steady where the game shakes it.", "camera_shake");
    unavailable_note("camera_shake");
    {
        ImGui::BeginDisabled(!setting_works("shadow_resolution"));
        static constexpr unsigned kShadow[] = {100, 200, 400};
        static constexpr std::array<const char*, 3> kShadowNames = {"The game's own", "Double", "Quadruple"};
        int pick = 0;
        for (int i = 0; i < 3; ++i)
            if (kShadow[i] == s_.shadow_resolution) pick = i;
        if (choice("Shadow resolution", pick, kShadowNames)) s_.shadow_resolution = kShadow[pick];
        tooltip("The shadow maps' size, from the game's own: sharper shadow edges, a little more GPU work.");
        overridden_note("shadow_resolution");
        ImGui::EndDisabled();
        unavailable_note("shadow_resolution");
    }
    // One anti-aliasing at most: a single choice.
    static constexpr std::array<const char*, 3> kAntiAliasing = {"Off", "FXAA (cheap)", "SMAA 1x"};
    ImGui::BeginDisabled(use_fsr3);
    choice("Anti-aliasing", s_.anti_aliasing, kAntiAliasing);
    explained("Smooths jagged edges. SMAA keeps more detail, FXAA is less work.", "anti_aliasing");
    ImGui::EndDisabled();
    {
        static constexpr unsigned kLevels[] = {0, 2, 4, 8, 16};
        static constexpr std::array<const char*, 5> kNames = {"The game's own", "2x", "4x", "8x", "16x"};
        int pick = 0;
        for (int i = 0; i < 5; ++i)
            if (kLevels[i] == s_.anisotropic_filtering) pick = i;
        if (choice("Anisotropic filtering", pick, kNames)) s_.anisotropic_filtering = kLevels[pick];
        explained("Keeps floors and walls seen at a slant sharp. Little work for most graphics cards.", "anisotropic_filtering");
    }
    if (display_.gpu().local_read && display_.gpu().draws_in_tiles()) {
        tick_box("Quick ground shadows", &s_.read_in_place);
        explained("Less work for a phone's graphics chip. Turn it off if the shadows flicker or look wrong.", "read_in_place");
    }
    ImGui::BeginDisabled(s_.anti_aliasing != AntiAliasing::off || s_.look == qilin::host::Look::crt || s_.scaling == qilin::host::Scaling::integer ||
                         s_.fsr3_frame_generation);
    tick_box("Enlarge the picture in one step", &s_.one_step);
    ImGui::EndDisabled();
    explained("Less work for the graphics chip, and sharper unless the display has 1080 lines. Colours can differ by one step of 255. Not with anti-aliasing, the CRT look, integer scaling or frame generation.", "one_step");
    static constexpr std::array<const char*, 5> kFsr3 = {"Off", "Native AA", "Quality", "Balanced", "Performance"};
    ImGui::BeginDisabled(!display_.gpu().fsr3_storage_images || !setting_works("fsr3_mode"));
    choice("FSR 3", s_.fsr3_mode, kFsr3);
    explained("AMD's newer way: smooth edges made from several pictures in a row. Native AA at the full resolution; Quality, "
              "Balanced and Performance draw fewer and fewer pixels and fill in the rest. From the next start.", "fsr3_mode");
    ImGui::BeginDisabled(s_.fsr3_mode == Fsr3Mode::off);
    tick_box("FSR 3 frame generation", &s_.fsr3_frame_generation);
    explained("Set the frame cap to half the display refresh rate, such as 30 FPS on a 60 Hz display. Takes effect on restart.", "fsr3_frame_generation");
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    ImGui::SeparatorText(L("Smoothness"));
    static constexpr std::array<const char*, 6> kCaps = {"30", "60 (the game's own)", "120", "144", "240", "Unlocked"};
    ImGui::BeginDisabled(!setting_works("frame_rate"));
    choice("Frame rate", s_.frame_rate, kCaps);
    ImGui::EndDisabled();
    explained("Pictures a second, at most. The game keeps its speed whatever you choose. More than your display can show is work "
              "for nothing.", "frame_rate");
    unavailable_note("frame_rate");
    ImGui::BeginDisabled(!s_.vsync || s_.variable_refresh);
    tick_box("Keep step with the display", &s_.follow_display);
    ImGui::EndDisabled();
    explained("On a display that runs at almost exactly 60 Hz (or 120, 180 or 240), no picture is then shown twice or left out. The game and its sound run up to 0.5 % faster or slower than the original. Needs vsync; with a variable refresh the display follows the game instead.", "follow_display");
    if (!s_.vsync || s_.variable_refresh) {  // (said on the page: a controller can't go to what is greyed out)
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", tr("Only with vsync on and variable refresh off."));
        ImGui::PopStyleColor();
    }
    ImGui::BeginDisabled(frame_rate_of(s_) <= 60 || !setting_works("interpolate"));
    tick_box("Interpolate between the game's frames", &s_.interpolate);
    ImGui::EndDisabled();
    tooltip("The game plays at its own 60 steps a second; faster frame rates draw the cameras between them.");
    overridden_note("interpolate");
    ImGui::BeginDisabled(frame_rate_of(s_) <= 60 || !s_.interpolate || !setting_works("interpolate_models"));
    tick_box("Interpolate characters and objects too", &s_.interpolate_models);
    ImGui::EndDisabled();
    tooltip("They then move as smoothly as the camera, for some more work for the processor.");
    overridden_note("interpolate_models");
    tick_box("Vsync", &s_.vsync);
    explained("Shows every picture whole, at the display's pace. Off: a little less delay, but the picture can tear.", "vsync");
    beside("Low latency", true);
    ImGui::BeginDisabled(!s_.vsync);
    tick_box("Low latency", &s_.low_latency);
    ImGui::EndDisabled();
    explained("At most one finished picture waits for the display: less delay. Turn it off if the picture stutters.", "low_latency");
#if !defined(__ANDROID__) && !defined(QILIN_IOS)
    ImGui::BeginDisabled(s_.variable_refresh || !s_.vsync);
    tick_box("Match the refresh to 60 Hz (full screen)", &s_.match_refresh);
    ImGui::EndDisabled();
    explained("In full screen, a display running at 75, 144 or 165 Hz, say, is switched to a multiple of 60 Hz while you play: "
              "movement is even then.", "match_refresh");
#endif
    tick_box("Variable refresh (G-Sync, FreeSync, VRR)", &s_.variable_refresh);
    explained("For a display with one of these switched on: it follows the game, and its refresh rate is left as it is.", "variable_refresh");
    ImGui::BeginDisabled(s_.vsync && !s_.variable_refresh);
    tick_box("Newer controls in every picture", &s_.late_start);
    ImGui::EndDisabled();
    explained("With vsync off or a variable refresh: each picture is begun as late as it can still be finished in time, with less delay. If pictures come late, this rests for a while by itself.", "late_start");
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))  // (a Mac and phones decide it themselves)
    tick_box("The game goes ahead of other programs", &s_.game_first);
    explained("The game keeps its speed while other programs are busy. Turn this off if you record or stream and the recording loses "
              "pictures. The sound always goes ahead. Changes at once.", "game_first");
#endif

    ImGui::SeparatorText(L("Look and colours"));
    static constexpr std::array<const char*, 2> kLooks = {"Plain", "CRT television"};
    choice("Look", s_.look, kLooks);
    overridden_note("look");
    if (s_.look == host::Look::crt) {
        percent("Scanlines", s_.scanlines, 0, 100);
        overridden_note("scanlines");
        percent("Phosphor stripes", s_.mask, 0, 100);
        explained("The lines show best in a window or on a screen 1080 pixels high or more.", "mask");
    }
    if (part("Colours")) {
        percent("Brightness", s_.brightness, 50, 150);
        overridden_note("brightness");
        percent("Contrast", s_.contrast, 50, 150);
        overridden_note("contrast");
        percent("Gamma", s_.gamma, 50, 200);
        explained("Over 100% lightens the dark parts and leaves black and white as they are.", "gamma");
        percent("Saturation", s_.saturation, 0, 200);
        overridden_note("saturation");
        static constexpr std::array<const char*, 4> kAids = {"Off", "Weak in red (protan)", "Weak in green (deutan)",
                                                             "Weak in blue (tritan)"};
        choice("Colour vision aid", s_.colour_aid, kAids);
        explained("Shows the differences such eyes miss in the colours they do see. Changes the game's picture, not this menu.", "colour_aid");
        if (wide_button("The game's own colours")) {
            s_.brightness = s_.contrast = s_.gamma = s_.saturation = 100;
            s_.colour_aid = host::ColourAid::off;
        }
        ImGui::TreePop();
    }

    ImGui::SeparatorText(L("Graphics card"));
#if !defined(__ANDROID__) && !defined(QILIN_IOS)  // (which have one)
    device_choice("Graphics device", s_.gpu, "The best one", &display_.gpu().usable, [&]() -> const auto& { return display_.gpu().usable; });
    overridden_note("gpu");
#endif
    ImGui::TextDisabled(tr("Now: %s"), display_.device_name().c_str());
    if (const std::string& why = display_.gpu().preferred_why; !why.empty())  // (the log has the reason in full)
        ImGui::TextUnformatted(why == "isn't connected" ? tr("The one chosen for this start isn't connected.")
                                                        : tr("The one chosen for this start can't run the game."));
    tick_box("Prepare every effect at the start", &s_.prepare_all);
    explained("Fewer hitches on a first visit to a course, for a minute of work in the background after the start and more of the "
            "graphics card's memory.", "prepare_all");

    ImGui::SeparatorText(L("Menu and overlays"));
    percent("Menu and overlay size", s_.menu_scale, kMenuScaleMin, kMenuScaleMax);
    overridden_note("menu_scale");
    tick_box("High contrast menu", &s_.menu_contrast);
    explained("White on black, with borders around everything that can be changed.", "menu_contrast");
    tick_box("Frame times (F3)", &s_.performance_overlay);
    explained("How well the game runs, in a corner of the picture.", "performance_overlay");
    beside("The frame rate alone", true);
    ImGui::BeginDisabled(!s_.performance_overlay);
    tick_box("The frame rate alone", &s_.overlay_simple);
    ImGui::EndDisabled();
    overridden_note("overlay_simple");
    ImGui::Separator();
    if (wide_button("Picture back to the defaults")) ImGui::OpenPopup(L("Picture back to the defaults?"));
    tooltip("The window, full screen, the display and the graphics device stay as they are.");
    if (confirmed(L("Picture back to the defaults?"), "Put the picture's settings on this page back to their defaults? Some take effect at the "
                                                   "next start."))
        default_picture(s_);
}

void Menu::sound_page() {
    percent("Volume", s_.volume, 0, 100);
    overridden_note("volume");
    tick_box("Sound off", &s_.muted);
    overridden_note("muted");
    ImGui::BeginDisabled(!setting_works("music_volume"));
    percent("Music", s_.music_volume, 0, 100);
    overridden_note("music_volume");
    percent("Sound effects", s_.effects_volume, 0, 100);
    overridden_note("effects_volume");
    ImGui::EndDisabled();
    unavailable_note("music_volume");
    tick_box("Mute when another window has the focus", &s_.mute_unfocused);
    overridden_note("mute_unfocused");
    tick_box("Mono", &s_.mono);
    explained("The same sound in both ears: for one earbud, or hearing on one side.", "mono");
    ImGui::SliderInt(F("Balance"), &s_.balance, -100, 100, s_.balance < 0 ? tr("%d (left)") : s_.balance > 0 ? tr("+%d (right)") : tr("Middle"),
                     ImGuiSliderFlags_AlwaysClamp);
    overridden_note("balance");
    tick_box("Night mode", &s_.night_mode);
    explained("Loud moments quieter and quiet ones louder, to play at a low volume.", "night_mode");
    static constexpr std::array<const char*, 2> kChannels = {"Stereo", "5.1 surround"};
    choice("Speakers", s_.channels, kChannels);
    explained("Stereo for headphones or two speakers, 5.1 for a surround system. From the next start.", "channels");
    device_choice("Sound device", s_.sound_device, "The system's default", sound_devices_loaded_ ? &sound_devices_ : nullptr, [&]() -> const auto& {
        if (!sound_devices_loaded_ && SDL_GetTicks() >= sound_devices_next_load_) {
            sound_devices_ = host::AudioOut::playback_devices();
            sound_devices_loaded_ = true;
            // Starting the audio subsystem can emit device events of its own.
            sound_devices_next_load_ = SDL_GetTicks() + 500;
        }
        return sound_devices_;
    });
    overridden_note("sound_device");
    int latency = int(s_.sound_latency_ms);
    if (ImGui::SliderInt(F("Sound latency"), &latency, int(host::AudioOut::kLeastLatencyMs), int(host::AudioOut::kMostLatencyMs),
                         tr("%d ms"), ImGuiSliderFlags_AlwaysClamp))
        s_.sound_latency_ms = unsigned(latency);
    tooltip("Sound queued ahead of the device: less is closer to the picture; too little for the PC, gaps.");
    overridden_note("sound_latency");
    ImGui::Separator();
    if (wide_button("Sound back to the defaults")) ImGui::OpenPopup(L("Sound back to the defaults?"));
    if (confirmed(L("Sound back to the defaults?"), "Put the settings on this page back to their defaults? The sound device stays."))
        default_sound(s_);
}

// Files of the player's own in place of the game's (runtime/src's mod_files.hpp reads them at the start).
void Menu::mods_page() {
    using namespace std::chrono_literals;
    ImGui::TextWrapped(tr("Your own files in place of the game's. Each mod is a folder in the mods folder of the data folder, with the "
                          "files laid out as in the game. A change here counts from the next start."));
    if (!mods_loaded_ && !mods_search_.valid()) {
        mods_loaded_ = true;
        try {
            mods_search_ = std::async(std::launch::async, game_.mods);
        } catch (const std::exception& e) {
            mods_note_ = e.what();
        }
    }
    if (mods_search_.valid() && mods_search_.wait_for(0ms) == std::future_status::ready) {
        try {
            mods_ = mods_search_.get();
        } catch (const std::exception& e) {
            mods_note_ = e.what();
        }
    }
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
    if (wide_button("Open the mods folder")) {
        std::error_code ec;
        std::filesystem::create_directories(folder_ / "mods", ec);
        open_folder(folder_ / "mods", mods_note_);
    }
    beside("Look again");
#endif
    if (wide_button("Look again")) mods_loaded_ = false, mods_note_.clear();
    if (!mods_note_.empty()) ImGui::TextWrapped("%s", mods_note_.c_str());
    ImGui::Separator();
    if (mods_search_.valid()) {
        ImGui::TextUnformatted(tr("Looking..."));
    } else if (mods_.empty()) {
        ImGui::TextUnformatted(tr("No mods found."));
    }
    const std::vector<std::string> off = mods_left_out(s_);
    // In the order the settings lay them over each other (mod_files.hpp's).
    const std::vector<std::string> order = mods_in_order(s_);
    const auto place = [&](const Mod& mod) {
        const auto at = std::ranges::find(order, mod.name);
        return at == order.end() ? ptrdiff_t(-1) : at - order.begin();
    };
    std::ranges::sort(mods_, [&](const Mod& a, const Mod& b) {
        const auto left = place(a), right = place(b);
        return left != right ? left < right : a.name < b.name;
    });
    size_t from = 0, to = 0;  // an arrow pressed: which one changes places with which
    for (size_t at = 0; at < mods_.size(); ++at) {
        const auto& [name, files, replacing, code, shares] = mods_[at];
        ImGui::PushID(name.c_str());
        if (mods_.size() > 1) {
            ImGui::BeginDisabled(at == 0);
            if (ImGui::ArrowButton("##up", ImGuiDir_Up)) from = at, to = at - 1;
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(at + 1 == mods_.size());
            if (ImGui::ArrowButton("##down", ImGuiDir_Down)) from = at, to = at + 1;
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        bool on = std::ranges::find(off, name) == off.end();
        if (ImGui::Checkbox("##on", &on)) leave_mod_out(s_, name, !on);
        ImGui::SameLine();
        ImGui::TextUnformatted(name.c_str());
        const std::string count = files ? filled("({0} files)", std::to_string(files)) : tr("(no files in it)");
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(count.c_str()).x <= right) ImGui::SameLine();
        ImGui::TextDisabled("%s", count.c_str());
        if (files && !replacing)
            ImGui::TextWrapped(tr("None of these is one of the game's files: nothing will change. Is the mod for this game?"));
        if (code) ImGui::TextWrapped(tr("Its changes to the game's program (exefs) can't be used here."));
        for (size_t later = at + 1; on && later < mods_.size(); ++later)
            if (const std::string& other = mods_[later].name;
                std::ranges::find(shares, other) != shares.end() && std::ranges::find(off, other) == off.end())
                ImGui::TextWrapped("%s", filled("{0} has some of the same files: its own count.", other).c_str());
        ImGui::PopID();
    }
    if (from != to) {
        std::swap(mods_[from], mods_[to]);
        std::vector<std::string> names;
        for (const Mod& mod : mods_) names.push_back(mod.name);
        order_mods(s_, names);
    }
    if (mods_.size() > 1) ImGui::TextDisabled(tr("Where two have the same file, the one lower in this list counts."));
}

void Menu::console_page() {
    int mode = int(s_.mode);
    choice_box("Docked", mode, int(Mode::docked));
    tooltip("A 1920x1080 picture (or the internal resolution's) and a Pro Controller: the game aims with the motion sensor.");
    beside("Handheld", true);
    choice_box("Handheld", mode, int(Mode::handheld));
    tooltip("1280x720 and the touch screen: the mouse touches it. A change while playing docks or undocks the console, "
            "as on a Switch.");
    s_.mode = Mode(mode);
    overridden_note("mode");
    tick_box("VR mode for goggles", &s_.vr_mode);
    explained("The game's VR mode can be entered from its menu: a picture for each eye, for goggles that hold this screen. "
            "The first player's motion sensor turns the head.", "vr_mode");
    ImGui::BeginDisabled(!setting_works("short_course_card"));
    tick_box("Courses begin as soon as they are loaded", &s_.short_course_card);
    ImGui::EndDisabled();
    explained("The card with the course's name goes when loading ends. The game itself leaves it for 2.5 seconds.", "short_course_card");
    unavailable_note("short_course_card");
    std::string shown = s_.language;
    for (const Language& l : kLanguages)
        if (s_.language == l.code) shown = own_name(l);
    if (ImGui::BeginCombo(F("Language"), shown.c_str())) {
        for (const Language& l : kLanguages) {
            ImGui::PushID(l.code);
            if (pick(own_name(l), s_.language == l.code)) s_.language = l.code;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    tooltip("The console's language, and the region that goes with it. From the next start.");
    overridden_note("language");
    ImGui::SeparatorText(L("Save data"));
    players_section();
    save_backup();
    save_import();
    help_section();
}

// What a report of a problem needs: the program, the computer and the settings that aren't the defaults. No folder's
// name, and no name of the player's own devices.
std::string Menu::report_details() const {
    std::string text = std::string(qilin::rt::build()) + "\nSystem: " + SDL_GetPlatform() + ", " +
                       std::to_string(SDL_GetNumLogicalCPUCores()) + " processors, " + std::to_string(SDL_GetSystemRAM()) +
                       " MB of memory\nGraphics: " + display_.gpu().name + ", " + display_.gpu().driver + "\n";
    int w = 0, h = 0;
    if (auto* window = static_cast<SDL_Window*>(display_.sdl_window()); window && SDL_GetWindowSizeInPixels(window, &w, &h))
        text += "Window: " + std::to_string(w) + "x" + std::to_string(h) + (display_.fullscreen() ? ", full screen\n" : "\n");
    text += "Settings not at their defaults:\n";
    const auto changed = changed_settings(effective(s_, overrides_));
    for (const std::string& line : changed) text += "  " + line + "\n";
    if (changed.empty()) text += "  none\n";
    return text;
}

// In the system's own file browser; `note` says so when that fails.
void Menu::open_folder(const std::filesystem::path& folder, std::string& note) {
    std::string url = "file://";
    const std::u8string generic = folder.generic_u8string();
    const std::string path(generic.begin(), generic.end());
    if (!path.starts_with('/')) url += '/';
    for (const char ch : path) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string_view("/:-_.~").find(ch) != std::string_view::npos) {
            url += ch;
        } else {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%%%02X", unsigned(c));
            url += hex;
        }
    }
    note = SDL_OpenURL(url.c_str()) ? "" : filled("The system couldn't open the folder. It is {0}", qilin::utf8_path(folder));
}

void Menu::help_section() {
    ImGui::SeparatorText(L("Help"));
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
    if (wide_button("Open the data folder")) open_folder(folder_, help_note_);  // (saves, screenshots, settings, log)
    beside("Save a screenshot");
#endif
    if (wide_button("Save a screenshot")) display_.request_screenshot();  // (F12's: the game's picture, without the menu)
    beside("Copy details for a report");
    if (wide_button("Copy details for a report"))
        help_note_ = SDL_SetClipboardText(report_details().c_str()) ? tr("Copied: paste it into your report.")
                                                                     : tr("The system refused the copy.");
    tooltip("The game's version, the system, the graphics card and the settings you changed.");
    if (game_.forget_pipelines) {
        beside("Clear the graphics cache");
        if (wide_button("Clear the graphics cache")) {
            game_.forget_pipelines();
            help_note_ = tr("The graphics cache is deleted when you quit the game. The next start takes longer while it is made again.");
        }
        tooltip("For a picture that is wrong or stutters since a new graphics driver.");
    }
    if (!help_note_.empty()) ImGui::TextWrapped("%s", help_note_.c_str());
}

void Menu::save_import() {
    using namespace std::chrono_literals;
    const auto scan = [&] {
        save_choices_.clear();
        save_choice_ = 0;
        save_notice_.clear();
        try {
            save_search_ = std::async(std::launch::async, [data = saves_] {
                SaveSearch search;
                search.choices = save::find_emulator_saves(save::Environment::current());
                std::error_code error;
                auto backups = save::find_save_backups(data, error);
                std::ranges::move(backups, std::back_inserter(search.choices));
                if (error) search.problem = error.message();
                return search;
            });
        } catch (const std::exception& e) {
            save_notice_ = e.what();
        }
    };
    if (wide_button("Import save")) {
        if (!save_search_.valid() && !save_action_.valid()) scan();
        if (!save_action_.valid()) save_queue_ = save::import_queue(saves_);
        ImGui::OpenPopup(L("Import a save"));
    }
    if (!question_open(L("Import a save"), ImGui::GetFontSize() * 36.0f)) return;
    ImGui::PushTextWrapPos(0.0f);
    if (save_search_.valid() && save_search_.wait_for(0ms) == std::future_status::ready) {
        try {
            auto search = save_search_.get();
            save_choices_ = std::move(search.choices);
            if (!search.problem.empty()) save_notice_ = filled("Could not list the local backups: {0}", search.problem);
            const auto choice = std::find_if(save_choices_.begin(), save_choices_.end(),
                                             [](const save::Found& found) { return found.valid; });
            if (choice != save_choices_.end()) save_choice_ = static_cast<size_t>(choice - save_choices_.begin());
        } catch (const std::exception& e) {
            save_notice_ = e.what();
        }
    }
    ImGui::TextWrapped(tr("The selected save will replace the current save next time you start the game. "
                       "The game backs up your current save first."));
    if (save_queue_ == save::ImportQueue::ready) ImGui::TextUnformatted(tr("A save import is queued."));
    if (save_queue_ == save::ImportQueue::incomplete) ImGui::TextWrapped(tr("The queued import is incomplete. Clear the queue to try again."));
    if (save_action_.valid()) ImGui::TextUnformatted(tr("Updating the save import queue..."));
    else if (save_file_dialog_.valid()) ImGui::TextUnformatted(tr("Waiting for a save file..."));
    else if (save_search_.valid()) ImGui::TextUnformatted(tr("Searching emulator folders and local backups..."));
    else if (save_choices_.empty() && save_notice_.empty()) ImGui::TextUnformatted(tr("No emulator saves or local backups found."));

    ImGui::BeginDisabled(save_action_.valid() || save_file_dialog_.valid());
    if (wide_button("Choose save file")) choose_save_file();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(save_search_.valid() || save_action_.valid() || save_file_dialog_.valid());
    if (!save_choices_.empty()) {
        if (ImGui::BeginCombo(F("Save"), save_choices_[save_choice_].label(tr).c_str())) {
            for (size_t i = 0; i < save_choices_.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (pick(save_choices_[i].label(tr), i == save_choice_)) save_choice_ = i;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        const save::Found& chosen = save_choices_[save_choice_];
        ImGui::TextWrapped("%s", qilin::utf8_path(chosen.folder).c_str());
        if (!chosen.valid) ImGui::TextUnformatted(tr("This save is damaged. Choose another save."));
        ImGui::BeginDisabled(!chosen.valid);
        if (wide_button("Import on next start")) {
            try {
                save_action_ = std::async(std::launch::async, [from = chosen, folder = saves_] {
                    return save::stage_import(from, folder);
                });
                save_notice_.clear();
            } catch (const std::exception& e) {
                save_notice_ = e.what();
            }
        }
        ImGui::EndDisabled();
        beside("Refresh saves");
    }
    ImGui::BeginDisabled(save_action_.valid());
    if (wide_button("Refresh saves")) scan();
    if (save_queue_ != save::ImportQueue::empty) {
        const bool ready = save_queue_ == save::ImportQueue::ready;
        beside(ready ? "Cancel queued import" : "Clear incomplete import");
        if (ready ? wide_button("Cancel queued import") : wide_button("Clear incomplete import")) {
            try {
                save_action_ = std::async(std::launch::async, [folder = saves_] {
                    save::Result result;
                    result.ok = save::cancel_staged(folder, result.message);
                    if (result.ok) result.message = "The queued import was cancelled.";
                    return result;
                });
                save_notice_.clear();
            } catch (const std::exception& e) {
                save_notice_ = e.what();
            }
        }
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!save_notice_.empty()) ImGui::TextWrapped("%s", save_notice_.c_str());
    if (ImGui::Button(L("Close")) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) ImGui::CloseCurrentPopup();
    ImGui::PopTextWrapPos();
    ImGui::EndPopup();
}

std::string Menu::player_text(const save::Player& player) const {
    return player.name.empty() ? filled("Player {0}", std::to_string(player.number)) : player.name;
}

void Menu::load_players() {
    if (!game_.add_player) return;
    players_ = save::players(folder_);
    const auto next = std::ranges::find(players_, next_player_, &save::Player::number);
    player_name_ = {};
    if (next != players_.end()) next->name.copy(player_name_.data(), player_name_.size() - 1);
}

// Whose save is played, from the next start (save/players.hpp).
void Menu::players_section() {
    using namespace std::chrono_literals;
    if (!game_.add_player || players_.empty()) return;
    std::string error;
    const auto said = [&](bool ok) {
        if (ok) player_note_.clear();
        else player_note_ = filled("The player could not be changed: {0}", error);
        load_players();
    };
    if (player_action_.valid() && player_action_.wait_for(0ms) == std::future_status::ready) {
        try {
            error = player_action_.get();
        } catch (const std::exception& e) {
            error = e.what();
        }
        said(error.empty());
    }
    const auto choose = [&](int number) {
        const bool ok = save::choose_player(folder_, number, error);
        if (ok) next_player_ = number;
        said(ok);
    };
    const auto line = [&](const save::Player& p) {
        return player_text(p) + "  (" + (p.saved.empty() ? std::string(tr("no save yet")) : p.saved) + ")";
    };
    const auto next = std::ranges::find(players_, next_player_, &save::Player::number);
    ImGui::BeginDisabled(player_action_.valid());
    if (ImGui::BeginCombo(F("Player"), next != players_.end() ? line(*next).c_str() : "")) {
        int picked = 0;
        for (const save::Player& p : players_) {
            ImGui::PushID(p.number);
            if (pick(line(p), p.number == next_player_)) picked = p.number;
            ImGui::PopID();
        }
        ImGui::EndCombo();
        if (picked && picked != next_player_) choose(picked);
    }
    tooltip("Each player has a save of their own. Another player's is played from the next start.");
    ImGui::InputText(F("Name"), player_name_.data(), std::min(player_name_.size(), save::kLongestPlayerName + 1));
    if (ImGui::IsItemDeactivatedAfterEdit()) said(save::name_player(folder_, next_player_, player_name_.data(), error));
    const auto add = [&](bool copy) {
        try {
            player_action_ = std::async(std::launch::async, [adder = game_.add_player, copy] {
                std::string why;
                if (!adder(copy, why) && why.empty()) why = "?";
                return why;
            });
        } catch (const std::exception& e) {
            error = e.what();
            said(false);
        }
    };
    ImGui::BeginDisabled(players_.size() >= size_t(save::kMostPlayers));
    if (wide_button("New player")) add(false);
    tooltip("With an empty save: the game starts from its beginning.");
    ImGui::BeginDisabled(save_time_.empty());
    beside("Copy this save to a new player");
    if (wide_button("Copy this save to a new player")) add(true);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (next_player_ != 1 && next_player_ != game_.player) {
        beside("Remove this player");
        if (wide_button("Remove this player")) ImGui::OpenPopup(L("Remove this player?"));
        if (confirmed(L("Remove this player?"), "The player leaves the list. The save stays in the data folder, under players.",
                      L("Keep"), L("Remove"))) {
            const int gone = next_player_;
            choose(game_.player);
            if (next_player_ != gone) said(save::remove_player(folder_, gone, error));
        }
    }
    ImGui::EndDisabled();
    if (!player_note_.empty()) ImGui::TextWrapped("%s", player_note_.c_str());
}

// A copy of the save as it is now, for the import's list and for the player to keep.
void Menu::save_backup() {
    using namespace std::chrono_literals;
    if (!save_time_.empty()) ImGui::TextUnformatted(filled("The game last saved: {0}", save_time_).c_str());
    if (backup_action_.valid() && backup_action_.wait_for(0ms) == std::future_status::ready) {
        try {
            const save::Result result = backup_action_.get();
            qilin::host::note("save backup: %s", result.message.c_str());
            backup_note_ = result.ok ? filled("The save was copied to {0}", qilin::utf8_path(result.backup.filename()))
                                     : filled("The save could not be copied: {0}", result.message);
        } catch (const std::exception& e) {
            backup_note_ = filled("The save could not be copied: {0}", e.what());
        }
    }
    if (game_.backup_save && !save_time_.empty()) {
        ImGui::BeginDisabled(backup_action_.valid());
        if (wide_button("Back up the save now")) {
            try {
                backup_action_ = std::async(std::launch::async, game_.backup_save);
                backup_note_.clear();
            } catch (const std::exception& e) {
                backup_note_ = e.what();
            }
        }
        ImGui::EndDisabled();
        tooltip("A copy in the data folder, beside the save. Import save, below, lists it and brings it back.");
    }
    if (!backup_note_.empty()) ImGui::TextWrapped("%s", backup_note_.c_str());
}

void Menu::choose_save_file() {
    static SDL_DialogFileFilter filters[2];  // (read until the dialog answers)
    filters[0] = {tr("Save files"), "bin"}, filters[1] = {tr("All files"), "*"};
    try {
        auto result = std::make_unique<std::promise<std::string>>();
        save_file_dialog_ = result->get_future();
        save_notice_.clear();
        SDL_ShowOpenFileDialog(selected_save_file, result.release(), static_cast<SDL_Window*>(display_.sdl_window()),
                               filters, static_cast<int>(std::size(filters)), nullptr, false);
    } catch (const std::exception& error) {
        save_notice_ = error.what();
    }
}

void Menu::poll_save_file() {
    if (save_action_.valid() || !save_file_dialog_.valid() ||
        save_file_dialog_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
    try {
        auto path = save_file_dialog_.get();
        if (!path.empty()) {
            save_action_ = std::async(std::launch::async, [file = std::move(path), data = saves_] {
                return queue_selected_save(file, data);
            });
        }
    } catch (const std::exception& error) {
        save_notice_ = error.what();
        if (!save_notice_.empty()) notify(save_notice_);
    }
}

void Menu::finish_import() {
    save::Result result;
    try {
        result = save_action_.get();
    } catch (const std::exception& e) {
        result.message = e.what();
    }
    save_queue_ = save::import_queue(saves_);
    // The details in English in the log; what it means for the player in the player's language.
    if (!result.message.empty()) qilin::host::note("save import: %s", result.message.c_str());
    if (!result.ok) save_notice_ = filled("The save could not be imported: {0}", result.message.empty() ? "?" : result.message);
    else if (save_queue_ == save::ImportQueue::ready) save_notice_ = tr("The chosen save takes the place of this one at the next start.");
    else save_notice_ = tr("The queued import was cancelled.");
    notify(save_notice_);
}

}  // namespace nx::settings
