// The settings menu without a window, a graphics card or a sound device: the real menu.cpp and Dear ImGui over a
// stand-in for the display, on SDL's dummy video driver. Every page is drawn in every language at a few window sizes
// and menu sizes, and what ImGui would send to the graphics card is looked at: no letter cut off at a side, no two
// texts over each other, no two items of one identity. Then the menu is worked: by keyboard, by finger, and closed.
//
// TOAD_MENU_PICTURES=<folder> also writes each page as a picture (PPM), to be looked at.
#include <volk.h>
#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_vulkan.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "nx/game/overrides.h"
#include "nx/hid/hid.hpp"
#include "nx/settings/apply.hpp"
#include "nx/settings/menu.hpp"
#include "nx/settings/menu_text.hpp"
#include "nx/settings/needs.hpp"
#include "qilin/host/display.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"

using namespace nx::settings;
namespace host = qilin::host;

static int failures = 0;
static void check(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

// ---- The stand-ins ------------------------------------------------------------------------------------------------

namespace {
SDL_Window* g_window;
std::vector<host::Display::Controller> g_pads;
host::TouchControls g_touch;
host::FrameTimes g_times;
host::Gpu g_gpu;
const std::string g_card = "Off-screen card", g_nothing;
std::vector<std::string> g_refused;
bool g_keys[SDL_SCANCODE_COUNT];
bool g_fullscreen = false;
uint32_t g_buttons = 0;
std::array<host::FaceLabel, 4> g_faces{};
nx::game::Settings g_game;
bool g_other_build = false;
host::PadState g_pad;
bool g_photo = false, g_scene = true, g_pad_there = false;
int g_screenshots = 0;
nx::game::PhotoInput g_photo_input;
std::function<bool(const void*)> g_hook;
}  // namespace

namespace qilin::host {
struct Display::Impl {};
Display::Display(const Options&) {}
Display::~Display() = default;
uint32_t Display::buttons_for_menu() const { return g_buttons; }
std::vector<Display::Controller> Display::controllers() const { return g_pads; }
const std::string& Display::device_name() const { return g_card; }
std::array<FaceLabel, 4> Display::face_labels() const { return g_faces; }
bool Display::focused() const { return true; }
bool Display::keyboard_in_hand() const { return false; }
const FrameTimes& Display::frame_times() const { return g_times; }
bool Display::fsr_available() const { return true; }
bool Display::fullscreen() const { return g_fullscreen; }
Gpu& Display::gpu() { return g_gpu; }
int key_code_of(std::string_view name) { return int(SDL_GetScancodeFromName(std::string(name).c_str())); }
int Display::key_code(const char* name) const { return key_code_of(name); }
const bool* Display::keys_down(int& n) const { return n = SDL_SCANCODE_COUNT, g_keys; }
const std::string& Display::mode_note() const { return g_nothing; }
std::vector<std::string> Display::monitors() const { return {"Monitor A (2560x1440)", "TV"}; }
void Display::move_to(const std::string&) {}
bool Display::pad_connected(int place) const { return place == 0 && g_pad_there; }
PadState Display::pad_state(int) const { return g_pad; }
VkRect2D Display::presented_picture_rect() const { return {{0, 0}, {1280, 720}}; }
const std::vector<std::string>& Display::refused_pads() { return g_refused; }
void Display::request_screenshot() { ++g_screenshots; }
void Display::reset_player_order() {}
void* Display::sdl_window() const { return g_window; }
void Display::set_event_hook(std::function<bool(const void*)> hook) { g_hook = std::move(hook); }
void Display::set_overlay(std::function<void(VkCommandBuffer)>) {}
VkFormat Display::swap_format() const { return VK_FORMAT_B8G8R8A8_UNORM; }
uint32_t Display::swap_image_count() const { return 3; }
bool Display::take_fullscreen_changed() { return false; }
TouchControls& Display::touch_controls() { return g_touch; }
void Display::set_picture(const Picture&) {}
void Display::set_fullscreen(bool on) { g_fullscreen = on; }
void Display::set_input_thresholds(unsigned, unsigned, unsigned, bool) {}
void Display::set_player_controllers(const std::string&, const std::string&) {}
void Display::set_rumble_strength(unsigned) {}
}  // namespace qilin::host
namespace nx::hid {
bool stick_pointer(float&, float&) { return false; }
void set_config(const Config&) {}
}  // namespace nx::hid
namespace nx::game {
void set_settings(const Settings& s) { g_game = s; }
Settings settings() { return g_game; }
bool option_works(Option) { return !g_other_build; }
void set_photo(bool on) { g_photo = on && g_scene; }
bool photo() { return g_photo; }
void photo_input(const PhotoInput& in) { g_photo_input = in; }
}  // namespace nx::game
// ImGui's Vulkan side: only what its core needs to know of a renderer.
bool ImGui_ImplVulkan_LoadFunctions(uint32_t, PFN_vkVoidFunction (*)(const char*, void*), void*) { return true; }
bool ImGui_ImplVulkan_Init(ImGui_ImplVulkan_InitInfo*) {
    ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    return true;
}
void ImGui_ImplVulkan_Shutdown() {
    for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
        t->SetTexID(ImTextureID_Invalid);
        t->SetStatus(ImTextureStatus_Destroyed);
    }
    ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_RendererHasTextures;
}
void ImGui_ImplVulkan_NewFrame() {}
void ImGui_ImplVulkan_CreateMainPipeline(const ImGui_ImplVulkan_PipelineInfo*) {}
void ImGui_ImplVulkan_RenderDrawData(ImDrawData*, VkCommandBuffer, VkPipeline) {}

// Every memory the program asks for by new.
size_t g_allocations = 0;
#if defined(__GNUC__)  // (inlined, GCC 14 takes the free for one of memory from new)
#define QILIN_APART __attribute__((noinline))
#else
#define QILIN_APART
#endif
QILIN_APART void* operator new(size_t n) {
    ++g_allocations;
    if (void* const p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
QILIN_APART void operator delete(void* p) noexcept { std::free(p); }
QILIN_APART void operator delete(void* p, size_t) noexcept { std::free(p); }

// ---- What was drawn -----------------------------------------------------------------------------------------------

namespace {

void textures() {
    for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
        if (t->Status == ImTextureStatus_WantCreate) t->SetTexID(ImTextureID(t->UniqueID + 1)), t->SetStatus(ImTextureStatus_OK);
        if (t->Status == ImTextureStatus_WantUpdates) t->SetStatus(ImTextureStatus_OK);
        if (t->Status == ImTextureStatus_WantDestroy) t->SetTexID(ImTextureID_Invalid), t->SetStatus(ImTextureStatus_Destroyed);
    }
}

struct Letter {
    ImVec4 box, clip;
    unsigned code = 0;
};
void append(std::string& to, unsigned c) {
    char utf8[5] = {};
    ImTextCharToUtf8(utf8, c);
    to += utf8;
}

// Each letter drawn, list by list (a window of ImGui's is a list): its box and what it is cut to.
std::vector<std::vector<Letter>> letters() {
    std::map<std::pair<float, float>, unsigned> code;  // by its place in the font's texture
    ImFontAtlas* const atlas = ImGui::GetIO().Fonts;
    for (int i = 0; i < atlas->Builder->BakedPool.Size; ++i)
        for (const ImFontGlyph& g : atlas->Builder->BakedPool[i].Glyphs) code[{g.U0, g.V0}] = g.Codepoint;
    std::vector<std::vector<Letter>> all;
    for (const ImDrawList* l : ImGui::GetDrawData()->CmdLists) {
        auto& list = all.emplace_back();
        for (const ImDrawCmd& cmd : l->CmdBuffer)
            for (unsigned i = 0; i + 5 < cmd.ElemCount;) {
                const auto v = [&](unsigned k) -> const ImDrawVert& {
                    return l->VtxBuffer[int(l->IdxBuffer[int(cmd.IdxOffset + i + k)] + cmd.VtxOffset)];
                };
                const ImDrawVert &a = v(0), &c = v(2);
                const auto at = code.find({a.uv.x, a.uv.y});
                if (at == code.end() || !(c.uv.x > a.uv.x) || !(c.uv.y > a.uv.y) || v(5).uv.x != a.uv.x) {
                    i += 3;
                    continue;
                }
                if (at->second > ' ') list.push_back({{a.pos.x, a.pos.y, c.pos.x, c.pos.y}, cmd.ClipRect, at->second});
                i += 6;
            }
    }
    return all;
}

// The words cut off at a side, and those drawn over others.
std::set<std::string> mistakes() {
    std::set<std::string> found;
    // (The tabs that have no room are scrolled to: the arrows at the bar's ends, and choosing one.)
    const auto on_tabs = [](const Letter& l) {
        const ImGuiWindow* const whole = ImGui::FindWindowByName("Settings");
        const ImGuiTabBar* const tabs = whole ? GImGui->TabBars.GetByKey(whole->ID ? const_cast<ImGuiWindow*>(whole)->GetID("pages") : 0) : nullptr;
        return tabs && l.box.y >= tabs->BarRect.Min.y - 1 && l.box.w <= tabs->BarRect.Max.y + 1;
    };
    for (const auto& list : letters()) {
        const auto seen = [](const Letter& l) {
            return l.box.y < l.clip.w - 1 && l.box.w > l.clip.y + 1 && l.box.x < l.clip.z && l.box.z > l.clip.x;
        };
        const auto line_of = [&](const Letter& from) {
            std::string line;
            for (const Letter& l : list)
                if (std::fabs(l.box.w - from.box.w) < (from.box.w - from.box.y)) append(line, l.code);
            return line.substr(0, 160);
        };
        for (const Letter& l : list)
            if (l.box.y < l.clip.w - 1 && l.box.w > l.clip.y + 1 && (l.box.z > l.clip.z + 1.5f || l.box.x < l.clip.x - 1.5f) &&
                l.box.y >= 0 && l.box.y < ImGui::GetIO().DisplaySize.y)
                if (!on_tabs(l)) found.insert("cut off: " + line_of(l));
        // (By rows of the picture: a page has a few thousand letters.)
        std::map<int, std::vector<const Letter*>> rows;
        for (const Letter& l : list)
            if (seen(l)) rows[int(l.box.y) / 24].push_back(&l), rows[int(l.box.w) / 24].push_back(&l);
        for (const auto& [row, there] : rows)
            for (size_t i = 0; i < there.size(); ++i)
                for (size_t k = i + 1; k < there.size(); ++k) {
                    const Letter &a = *there[i], &b = *there[k];
                    if (&a == &b) continue;
                    // (Two narrow letters of a word, as in "ij": some fonts let the second reach under the first.)
                    if ((&b == &a + 1 || &a == &b + 1) && a.box.x != b.box.x) continue;
                    const float w = std::min(a.box.z, b.box.z) - std::max(a.box.x, b.box.x);
                    const float h = std::min(a.box.w, b.box.w) - std::max(a.box.y, b.box.y);
                    if (w <= 0 || h <= 0) continue;
                    const float least = std::min((a.box.z - a.box.x) * (a.box.w - a.box.y), (b.box.z - b.box.x) * (b.box.w - b.box.y));
                    if (w * h > 0.4f * least) found.insert("over another: " + line_of(a));
                }
    }
    return found;
}

// The page as it would look over a grey picture.
void picture(const std::string& name) {
    const char* folder = std::getenv("TOAD_MENU_PICTURES");
    if (!folder || !*folder) return;
    const int W = int(ImGui::GetIO().DisplaySize.x), H = int(ImGui::GetIO().DisplaySize.y);
    std::vector<float> px(size_t(W) * size_t(H) * 3, 0.35f);
    for (const ImDrawList* l : ImGui::GetDrawData()->CmdLists)
        for (const ImDrawCmd& cmd : l->CmdBuffer) {
            const ImTextureData* tex = nullptr;
            for (const ImTextureData* t : ImGui::GetPlatformIO().Textures)
                if (t == cmd.TexRef._TexData || (t->TexID != ImTextureID_Invalid && t->TexID == cmd.GetTexID())) tex = t;
            for (unsigned i = 0; i + 2 < cmd.ElemCount; i += 3) {
                const ImDrawVert* v[3];
                for (unsigned k = 0; k < 3; ++k) v[k] = &l->VtxBuffer[int(l->IdxBuffer[int(cmd.IdxOffset + i + k)] + cmd.VtxOffset)];
                const auto cross = [](ImVec2 a, ImVec2 b, ImVec2 c) { return (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y); };
                const float area = cross(v[0]->pos, v[1]->pos, v[2]->pos);
                if (area == 0) continue;
                const float x0 = std::max({cmd.ClipRect.x, std::min({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x}), 0.0f});
                const float x1 = std::min({cmd.ClipRect.z, std::max({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x}), float(W)});
                const float y0 = std::max({cmd.ClipRect.y, std::min({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y}), 0.0f});
                const float y1 = std::min({cmd.ClipRect.w, std::max({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y}), float(H)});
                for (int y = int(y0); y < int(std::ceil(y1)) && y < H; ++y)
                    for (int x = int(x0); x < int(std::ceil(x1)) && x < W; ++x) {
                        const ImVec2 at(float(x) + 0.5f, float(y) + 0.5f);
                        const float b[3] = {cross(v[1]->pos, v[2]->pos, at) / area, cross(v[2]->pos, v[0]->pos, at) / area,
                                            cross(v[0]->pos, v[1]->pos, at) / area};
                        if (b[0] < 0 || b[1] < 0 || b[2] <= 0) continue;
                        float c[4] = {}, u = 0, w = 0;
                        for (int k = 0; k < 3; ++k) {
                            for (int j = 0; j < 4; ++j) c[j] += b[k] * float(v[k]->col >> (8 * j) & 255) / 255;
                            u += b[k] * v[k]->uv.x, w += b[k] * v[k]->uv.y;
                        }
                        if (tex) {
                            const auto* t = static_cast<const unsigned char*>(const_cast<ImTextureData*>(tex)->GetPixelsAt(
                                std::clamp(int(u * float(tex->Width)), 0, tex->Width - 1), std::clamp(int(w * float(tex->Height)), 0, tex->Height - 1)));
                            if (tex->Format == ImTextureFormat_Alpha8) c[3] *= float(t[0]) / 255;
                            else
                                for (int j = 0; j < 4; ++j) c[j] *= float(t[j]) / 255;
                        }
                        float* const o = &px[(size_t(y) * size_t(W) + size_t(x)) * 3];
                        for (int j = 0; j < 3; ++j) o[j] += (c[j] - o[j]) * c[3];
                    }
            }
        }
    std::string bytes = "P6\n" + std::to_string(W) + " " + std::to_string(H) + "\n255\n";
    for (const float p : px) bytes += char(int(std::clamp(p, 0.0f, 1.0f) * 255 + 0.5f));
    if (std::FILE* f = std::fopen((std::string(folder) + "/" + name + ".ppm").c_str(), "wb")) {
        std::fwrite(bytes.data(), 1, bytes.size(), f);
        std::fclose(f);
    }
}

// ---- A menu to work with ------------------------------------------------------------------------------------------

constexpr const char* kPages[] = {"Controls", "Display", "Sound", "Console", "Mods"};

struct Bench {
    std::filesystem::path data;
    Settings base = default_settings();
    host::Display display{host::Display::Options{}};
    bool paused = false;
    std::unique_ptr<Menu> menu;

    explicit Bench(const std::filesystem::path& folder, const std::function<void(Settings&)>& with = {}, const Overrides& overrides = {},
                   bool writable = true)
        : data(folder) {
        std::error_code ec;
        std::filesystem::remove_all(data, ec);
        std::filesystem::create_directories(data, ec);
        if (with) with(base);
        apply_settings(effective(base, overrides), Apply::startup);
        Menu::Game game{};
        game.pause = [this](bool on) { paused = on; };
        game.parked = [] { return true; };
        game.backup_save = [] { return nx::save::Result{}; };
        game.add_player = [](bool, std::string&) { return std::optional<int>(2); };
        game.player = 1;
        game.can_start_again = true;
        game.forget_pipelines = [] {};
        game.mods = [] {
            return std::vector<Menu::Mod>{{"Blue Toad", 12, 12, false, {"Night"}}, {"Night", 3, 0, true, {"Blue Toad"}}};
        };
        std::string error;
        nx::save::add_player(data, error);
        nx::save::name_player(data, 2, "Wilhelmina##2", error);
        menu = std::make_unique<Menu>(display, base, overrides, data, game, writable);
        check(menu->ok(), "the menu starts without a window");
        menu->draw_every_pass();
        ImGui::GetIO().ConfigInputTrickleEventQueue = false;
    }
    void frame(int n = 1) {
        for (int k = 0; k < n; ++k) {
            SDL_PumpEvents();
            SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
            menu->tick();
            textures();
        }
    }
    void open() {
        menu->open();
        frame(4);
        check(menu->is_open(), "it opens");
    }
    void page(int number) {
        ImGuiWindow* const window = ImGui::FindWindowByName("Settings");
        ImGuiTabBar* const tabs = window ? GImGui->TabBars.GetByKey(window->GetID("pages")) : nullptr;
        if (!tabs || number >= tabs->Tabs.Size) return check(false, "the page is there");
        tabs->NextSelectedTabId = tabs->Tabs[number].ID;
        frame(number == 4 ? 40 : 4);
    }
    // One event as SDL gives it.
    void send(SDL_Event e) { g_hook(&e); }
    void key(SDL_Scancode code, bool down) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.windowID = SDL_GetWindowID(g_window);
        e.key.scancode = code, e.key.key = SDL_GetKeyFromScancode(code, SDL_KMOD_NONE, false), e.key.down = down;
        e.key.mod = g_keys[SDL_SCANCODE_LCTRL] ? SDL_KMOD_LCTRL : SDL_KMOD_NONE;
        send(e);
    }
    void tap(SDL_Scancode code) {
        key(code, true), frame();
        key(code, false), frame();
    }
    void mouse(float x, float y, bool touch = false) {
        SDL_Event e{};
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.windowID = SDL_GetWindowID(g_window), e.motion.which = touch ? SDL_TOUCH_MOUSEID : 0;
        e.motion.x = x, e.motion.y = y;
        send(e);
    }
    void button(float x, float y, bool down, bool touch = false) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.windowID = SDL_GetWindowID(g_window), e.button.which = touch ? SDL_TOUCH_MOUSEID : 0;
        e.button.button = SDL_BUTTON_LEFT, e.button.down = down, e.button.x = x, e.button.y = y;
        send(e);
    }
};

std::filesystem::path g_folder;

// What moves: the page by itself, or everything in a low window.
ImGuiWindow* page_window() {
    ImGuiWindow* found = ImGui::FindWindowByName("Settings");
    for (ImGuiWindow* w : GImGui->Windows)
        if (w->ParentWindow == found && w->Active && (w->Flags & ImGuiWindowFlags_ChildWindow) && !(w->Flags & ImGuiWindowFlags_Popup)) return w;
    return found;
}

std::string all_text() {
    std::string all;
    for (const auto& list : letters())
        for (const Letter& l : list) append(all, l.code);
    return all;
}

// Every page in every language, from its top to its end.
void test_drawn(int width, int height, unsigned size, const std::vector<std::string>& languages) {
    SDL_SetWindowSize(g_window, width, height);
    SDL_SyncWindow(g_window);
    for (const std::string& language : languages) {
        Bench b(g_folder / "drawn", [&](Settings& s) {
            s.language = language, s.menu_scale = size;
            s.look = host::Look::crt, s.performance_overlay = true;
        });
        b.open();
        const std::string where = language + " " + std::to_string(width) + "x" + std::to_string(height) + " " + std::to_string(size) + "%";
        for (int p = 0; p < int(std::size(kPages)); ++p) {
            b.page(p);
            if (p == 1) b.base.internal_scale = 200, b.frame(3);  // (the notice about the next start, too)
            ImGuiWindow* const window = page_window();
            std::set<std::string> wrong;
            std::string said;
            for (int part = 0;; ++part) {
                said += all_text() + '\n';
                for (std::string m : mistakes()) wrong.insert(std::move(m));
                picture(language + "_" + std::to_string(width) + "_" + std::to_string(size) + "_" + std::to_string(p) + "_" + std::to_string(part));
                if (window->Scroll.y >= window->ScrollMax.y || part > 60) break;
                ImGui::SetScrollY(window, window->Scroll.y + window->InnerRect.GetHeight() * 0.8f);
                b.frame(2);
            }
            for (const std::string& m : wrong) check(false, where + ", " + kPages[p] + ": " + m);
            if (p == 0 && width == 1280 && size == 100)
                for (const char* key : {"Space", "Arrow up"}) {  // (bound at first; the letters drawn hold no spaces)
                    std::string name = tr(key);
                    std::erase(name, ' ');
                    check(said.find(name) != std::string::npos, where + ": the key isn't called " + name);
                }
        }
        b.menu->finish();
    }
}

// What is said over the game while the menu is closed (host_loop.cpp), in every language: whole, inside the window, and
// no more than a third of it.
void test_said(int width, int height, unsigned size, const std::vector<std::string>& languages) {
    SDL_SetWindowSize(g_window, width, height);
    SDL_SyncWindow(g_window);
    for (const std::string& language : languages) {
        Bench b(g_folder / "said", [&](Settings& s) { s.language = language, s.menu_scale = size; });
        b.frame(3);
        if (needs_other_letters(language) && std::string_view(tr("Space")) == "Space") {  // (the menu is in English then)
            std::printf("menu_test: no font here has the letters for %s: what is said in it isn't looked at\n", language.c_str());
            b.menu->finish();
            continue;
        }
        int number = 0;
        for (const char* text : {
                 "The game couldn't save! What you did since the last save is lost when you quit. The log says why.",
                 "The game couldn't save: the disk is full! Make room, then go on playing so that it saves again.",
                 "Your save was damaged. The newest backup has taken its place; the damaged one is kept.",
                 "The save you chose couldn't be brought in. Choose it again under Import save in the settings.",
                 "The game was saved this time.",
                 "The game can't use this version of its add-on content.",
                 "There is no shop here. Add-on content plays once your own copy of it is among the game's files.",
                 "The graphics driver stopped and was started again. The game goes on where it was.",
             }) {
            check(language == "en-US" || std::string(tr(text)) != text, language + ": not translated: " + text);
            b.menu->notify(tr(text), 60'000);
            b.frame(3);
            const std::string where = language + " " + std::to_string(width) + "x" + std::to_string(height) + " " + std::to_string(size) + "%, said: ";
            for (const std::string& m : mistakes()) check(false, where + m);
            std::string wanted;
            for (const char c : std::string(tr(text)))
                if (c != ' ') wanted += c;
            check(all_text().find(wanted) != std::string::npos, where + "the whole of \"" + tr(text) + "\"");
            float top = float(height);
            for (const auto& list : letters())
                for (const Letter& l : list) {
                    top = std::min(top, l.box.y);
                    check(l.box.x >= 0 && l.box.z <= float(width) && l.box.w <= float(height), where + "inside the window");
                }
            check(top >= float(height) * 2 / 3, where + "in the lowest third");
            picture("said_" + language + "_" + std::to_string(width) + "_" + std::to_string(size) + "_" + std::to_string(number++));
        }
        b.menu->finish();
    }
}


// What opens over a page, in every language: the explanations under the mouse, the lists and the questions. Each lies
// whole within the window, and nothing in it is cut off.
void test_opened(int width, int height, unsigned size, const std::vector<std::string>& languages) {
    SDL_SetWindowSize(g_window, width, height);
    SDL_SyncWindow(g_window);
    // By their names in the code. (Not pressed: what would open a folder or a file dialog.)
    const char* const openers[] = {"Quit the game", "Restart the game", "Player one controller", "Player two controller", "Controller on the touch screen", "Pointer touch",
                                   "Sticks, touch and camera back to the defaults", "Defaults: face buttons by position", "Internal resolution",
                                   "Aspect ratio", "Frame rate", "Anti-aliasing", "Anisotropic filtering", "FSR 3", "HUD", "Look", "Scaling",
                                   "Colour vision aid", "Draw distance", "Shadow resolution", "Monitor", "Graphics device", "Picture back to the defaults",
                                   "Speakers", "Sound device", "Sound back to the defaults", "Language", "Player", "Import save"};
    std::set<std::string> pressed;
    size_t explained = 0;
    for (const std::string& language : languages) {
        Bench b(g_folder / "opened", [&](Settings& s) {
            s.language = language, s.menu_scale = size, s.stick_pointer = true, s.touch_controls = TouchPad::on, s.aspect = Aspect::r21_9, s.look = host::Look::crt;
        });
        b.open();
        const std::string where = language + " " + std::to_string(width) + "x" + std::to_string(height) + " " + std::to_string(size) + "%, ";
        std::set<std::string> wrong, done;
        const auto look = [&](const std::string& what) {
            for (const std::string& m : mistakes()) wrong.insert(what + ": " + m);
            const ImVec2 room = ImGui::GetIO().DisplaySize;
            for (const ImGuiWindow* w : GImGui->Windows) {
                if (!w->Active || w->Hidden || !(w->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Tooltip))) continue;
                explained += (w->Flags & ImGuiWindowFlags_Tooltip) != 0;
                if (w->Pos.x < -1 || w->Pos.y < -1 || w->Pos.x + w->Size.x > room.x + 1 || w->Pos.y + w->Size.y > room.y + 1)
                    wrong.insert(what + " past the window's edge: " + std::to_string(int(w->Size.x)) + "x" + std::to_string(int(w->Size.y)));
            }
        };
        const auto id_of = [](const char* name, ImGuiID within) { return ImHashStr((std::string("###") + name).c_str(), 0, within); };
        const auto sweep = [&](ImGuiID within, const ImRect& over, float x) {
            for (float y = over.Min.y + 4; y < over.Max.y; y += 0.6f * ImGui::GetFontSize()) {
                b.mouse(x, y), b.frame(2), look("explanation");
                for (const char* section : {"Colours", "Test the controllers"})
                    if (GImGui->HoveredId == id_of(section, within) && done.insert(section).second)
                        b.button(x, y, true), b.frame(2), b.button(x, y, false), b.frame(4);
                for (const char* name : openers) {
                    if (done.contains(name) || !GImGui->HoveredId ||
                        (GImGui->HoveredId != id_of(name, within) && GImGui->HoveredId != id_of(name, id_of("Colours", within)))) continue;
                    b.button(x, y, true), b.frame(2), b.button(x, y, false), b.frame(4);
                    b.mouse(1, 1), b.frame(2);
                    if (!GImGui->OpenPopupStack.Size) continue;  // (greyed out, or only its edge on the page)
                    done.insert(name);
                    pressed.insert(name);
                    look(name);
                    if (!std::strcmp(name, "Player") && all_text().find("Wilhelmina##2") == std::string::npos) wrong.insert("a name with ## isn't whole");
                    picture("open_" + language + "_" + std::to_string(size) + "_" + std::to_string(done.size()));
                    for (int i = 0; i < 3 && GImGui->OpenPopupStack.Size; ++i) b.tap(SDL_SCANCODE_ESCAPE), b.frame(2);
                    if (!b.menu->is_open()) return;
                    b.mouse(x, y), b.frame(2);
                }
            }
        };
        for (int p = 0; p < int(std::size(kPages)); ++p) {
            b.page(p);
            if (p == 1) b.base.internal_scale = 200, b.frame(3);
            ImGuiWindow* const window = page_window();
            const ImRect over = window->InnerRect;
            ImGuiWindow* const whole = ImGui::FindWindowByName("Settings");
            const ImGuiID within = window != whole ? window->ID : GImGui->TabBars.GetByKey(whole->GetID("pages"))->Tabs[p].ID;
            for (int part = 0; part < 60; ++part) {
                // (Outside a frame the letters' size is the unscaled one: on a 4K screen three of them end before a section's fields.)
                sweep(within, over, over.Min.x + std::max(3 * ImGui::GetFontSize(), 0.03f * over.GetWidth()));
                if (window->Scroll.y >= window->ScrollMax.y) break;
                ImGui::SetScrollY(window, window->Scroll.y + over.GetHeight() * 0.9f), b.mouse(1, 1), b.frame(2);
            }
        }
        if (ImGuiWindow* const whole = ImGui::FindWindowByName("Settings"); ImGui::SetScrollY(whole, 0), b.mouse(1, 1), b.frame(2), true)
            for (float x = whole->Size.x - 2 * ImGui::GetFontSize(); x > ImGui::GetFontSize(); x -= 3 * ImGui::GetFontSize())
                sweep(whole->ID, {whole->Pos, {whole->Pos.x + whole->Size.x, GImGui->TabBars.GetByKey(whole->GetID("pages"))->BarRect.Min.y}}, x);
        check(b.menu->is_open(), where + "the menu stays open behind what it opened");
        for (const std::string& m : wrong) check(false, where + m);
        b.menu->finish();
    }
    for (const char* name : size == 100 ? std::span<const char* const>(openers) : std::span<const char* const>())
        if (!pressed.contains(name)) check(false, std::to_string(width) + ": never opened: " + name);
    check(explained > 100, "explanations were shown");
}

// Where the menu wrote `text` (as it stands in the menu, without its spaces): its middle.
std::optional<ImVec2> place(const std::string& text) {
    for (const auto& list : letters()) {
        std::string all;
        std::vector<const Letter*> at;
        for (const Letter& l : list) {
            append(all, l.code);
            at.resize(all.size(), &l);
        }
        const size_t from = all.find(text);
        if (from == std::string::npos) continue;
        const Letter &a = *at[from], &b = *at[from + text.size() - 1];
        return ImVec2((a.box.x + b.box.z) / 2, (a.box.y + a.box.w) / 2);
    }
    return std::nullopt;
}
Settings on_disk(const Bench& b) {
    b.menu->finish();
    return load_settings(b.data).settings;
}

// Tab after Tab, and every button of a finger's or a mouse's way: the pages by keyboard, the explanations, two items of
// one identity, a slider and a page moved by a finger.
// A tick box whose text takes more lines: a finger that scrolls from its text leaves it, one that taps it switches it.
// What a player must not miss stays while other things are said: a full disk isn't lost to a mod's name or the volume.
void test_warnings() {
    SDL_SetWindowSize(g_window, 1280, 720);
    SDL_SyncWindow(g_window);
    Bench b(g_folder / "warnings", [](Settings&) {});
    const auto shown = [&](std::string text) {
        std::erase(text, ' ');
        return all_text().find(text) != std::string::npos;
    };
    b.menu->warn("The disk is full.", 60'000);
    b.menu->warn("A mod is packed.", 60'000);
    b.menu->notify("Volume: 40%", 60'000);
    b.menu->notify("Volume: 45%", 60'000);
    b.frame(3);
    check(shown("The disk is full.") && shown("A mod is packed.") && shown("Volume: 45%") && !shown("Volume: 40%"),
          "warnings: they stay, the rest takes turns");
    b.menu->warn("The save failed.", 60'000, Menu::About::saving), b.menu->warn("It was saved this time.", 60'000, Menu::About::saving);
    b.frame(2);
    check(shown("It was saved this time.") && !shown("The save failed.") && shown("A mod is packed."), "warnings: the later one about the same");
    b.menu->open(), b.frame(3);
    check(shown("The disk is full.") && shown("Volume: 45%"), "warnings: in the open menu too");
    b.menu->warn("Short.", 1, Menu::About::saving), SDL_Delay(5);
    b.frame(2);
    check(!shown("Short.") && shown("The disk is full."), "warnings: each its own time");
    b.menu->pause_note("Paused here."), b.frame(3);
    check(shown("Paused here.") && shown("Volume: 45%"), "why the game stands still is said beside another word");
    b.menu->pause_note({}), b.frame(3);
    check(!shown("Paused here.") && shown("Volume: 45%"), "and its end takes only itself away");
    b.menu->finish();
}

// Closed the menu costs nothing: no memory asked for, nothing drawn. Open or with something said, it is drawn as often as a
// display could show it, not at every pass of the main loop.
void test_idle() {
    SDL_SetWindowSize(g_window, 1280, 720);
    SDL_SyncWindow(g_window);
    Bench b(g_folder / "idle", [](Settings& s) { s.language = "de"; });
    b.frame(3);
    SDL_Delay(5);
    const size_t before = g_allocations;
    const int drawn = ImGui::GetFrameCount();
    for (int i = 0; i < 1000; ++i) b.menu->tick();
    const size_t asked = g_allocations - before;  // (the text below asks for some)
    check(asked == 0, "closed: " + std::to_string(asked) + " allocations in 1000 passes");
    check(ImGui::GetFrameCount() == drawn, "closed: nothing is drawn");
    b.menu->draw_every_pass(false);
    const auto frames_in = [&](uint64_t ms) {
        const int from = ImGui::GetFrameCount();
        // (Two at the least, a busy computer or not: up to 10 s for them.)
        for (const uint64_t end = SDL_GetTicks() + ms; SDL_GetTicks() < end || (ImGui::GetFrameCount() - from < 2 && SDL_GetTicks() < end + 10'000);)
            b.menu->tick(), textures();
        return ImGui::GetFrameCount() - from;
    };
    b.menu->notify("said", 60'000);
    const int said = frames_in(200);
    check(said >= 2 && said <= 14, "something said: " + std::to_string(said) + " frames in 200 ms");
    b.menu->open();
    const int open = frames_in(200);
    check(b.menu->is_open() && open >= 2 && open <= 30, "open: " + std::to_string(open) + " frames in 200 ms");
    b.menu->draw_every_pass();
    b.page(1);
    const uint64_t t0 = SDL_GetTicksNS();
    b.frame(200);
    std::fprintf(stderr, "menu_test: a frame of the Display page %.0f us\n", double(SDL_GetTicksNS() - t0) / 200e3);
    b.menu->finish();
}

// From one item to the next with Tab, on every page: downwards as it is read (or to the right on a line), each to be seen.
void test_order(int width, int height, unsigned size) {
    SDL_SetWindowSize(g_window, width, height);
    SDL_SyncWindow(g_window);
    Bench b(g_folder / "order", [&](Settings& s) {
        s.language = "de", s.menu_scale = size, s.aspect = Aspect::r21_9, s.frame_rate = FrameCap::fps120, s.stick_pointer = s.mouse_camera = true;
    });
    b.open();
    for (int p = 0; p < int(std::size(kPages)); ++p) {
        b.page(p);
        ImGuiWindow* const window = page_window();
        ImGui::SetScrollY(window, 0), b.frame(2);
        std::set<ImGuiID> been;
        std::set<std::string> wrong;
        float x = -1, y = -1;
        int steps = 0;
        for (; steps < 400; ++steps) {
            b.tap(SDL_SCANCODE_TAB), b.frame(2);
            if (GImGui->NavWindow != window || !GImGui->NavId) continue;  // (the tabs and the buttons above)
            if (!been.insert(GImGui->NavId).second) break;
            const ImRect at = ImGui::WindowRectRelToAbs(window, window->NavRectRel[0]);
            const float ax = window->NavRectRel[0].Min.x, ay = window->NavRectRel[0].Min.y;
            // (On a small screen the page scrolls with the buttons and the tabs above it, to which it comes round again.)
            const ImGuiTabBar* const tabs = GImGui->TabBars.GetByKey(window->GetID("pages"));
            if (tabs && at.Min.y < tabs->BarRect.Max.y) continue;
            // (Up only to the right: in a table's next column.)
            if (y >= 0 && ((ay < y - ImGui::GetFontSize() && ax <= x) || (std::fabs(ay - y) < 2 && ax < x))) wrong.insert("goes back up from " + std::to_string(int(y)) + " to " + std::to_string(int(ay)));
            x = ax, y = ay;
            if (at.Max.y > window->InnerRect.Max.y + 1 && at.GetHeight() < window->InnerRect.GetHeight()) wrong.insert("not to be seen at " + std::to_string(int(ay)));
            if (at.Min.y < window->InnerRect.Min.y - 1 && at.GetHeight() < window->InnerRect.GetHeight()) wrong.insert("above the page at " + std::to_string(int(ay)));
        }
        check(been.size() > 3 || p == 4, std::string(kPages[p]) + ": Tab reaches its items: " + std::to_string(been.size()));
        for (const std::string& m : wrong) check(false, std::string(kPages[p]) + " " + std::to_string(width) + " " + std::to_string(size) + "%, Tab: " + m);
    }
    b.menu->finish();
}

void test_finger_on_text() {
    SDL_SetWindowSize(g_window, 360, 640);
    SDL_SyncWindow(g_window);
    Bench b(g_folder / "finger", [](Settings& s) { s.language = "en-US", s.menu_scale = 150; });
    b.open();
    b.page(1);
    std::optional<ImVec2> at;
    for (int i = 0; i < 60; ++i) {
        at = place("Pausewhenthegame");
        if (at && at->y > 200 && at->y < 500) break;
        ImGui::SetScrollY(page_window(), page_window()->Scroll.y + 60), b.frame(2);
    }
    check(at.has_value(), "the tick box is found");
    if (at) {
        const bool was = applied().pause_unfocused;
        b.mouse(at->x, at->y, true), b.frame(2);
        b.button(at->x, at->y, true, true), b.frame(2);
        const bool pressed = applied().pause_unfocused;
        for (int k = 1; k < 6; ++k) b.mouse(at->x, at->y - 15 * float(k), true), b.frame();
        b.button(at->x, at->y - 75, false, true), b.frame(2);
        check(pressed == was && applied().pause_unfocused == was, "a finger that scrolls switches nothing, not for a moment");
        at = place("Pausewhenthegame");
        if (at) b.mouse(at->x, at->y, true), b.frame(2), b.button(at->x, at->y, true, true), b.frame(2), b.button(at->x, at->y, false, true), b.frame(2);
        check(applied().pause_unfocused != was, "a tap on the text switches it");
    }
    b.menu->finish();
}

// What a setting does is told without a mouse too: to a controller that comes to it, to a finger that taps it, and on the page
// itself where it is greyed out and a controller can't come to it.
void test_told_without_mouse() {
    const std::string told = "upto0.5%fasterorslowerthantheoriginal", why = "Onlywithvsynconandvariablerefreshoff.";
    SDL_SetWindowSize(g_window, 1280, 720);
    SDL_SyncWindow(g_window);
    {
        Bench b(g_folder / "told", [](Settings& s) { s.language = "en-US"; });
        b.open();
        b.page(1);
        b.mouse(1, 1), b.frame(2);
        bool found = false;
        for (int i = 0; i < 120 && !found; ++i) b.tap(SDL_SCANCODE_DOWN), b.frame(30), found = all_text().find(told) != std::string::npos;
        check(found, "what \"Keep step with the display\" does is told to a controller that comes to it");
        check(all_text().find(why) == std::string::npos, "... and nothing about vsync while it can be used");
        b.menu->finish();
    }
    SDL_SetWindowSize(g_window, 640, 360);
    SDL_SyncWindow(g_window);
    for (const bool variable : {false, true}) {
        Bench b(g_folder / "told", [&](Settings& s) { s.language = "en-US", s.variable_refresh = variable; });
        b.open();
        b.page(1);
        std::optional<ImVec2> at;
        for (int i = 0; i < 120; ++i) {
            at = place("Keepstepwiththedisplay");
            if (at && at->y > 120 && at->y < 240) break;
            ImGui::SetScrollY(page_window(), page_window()->Scroll.y + 30), b.frame(2);
        }
        check(at.has_value(), "the setting is on the page");
        if (!at) continue;
        check((all_text().find(why) != std::string::npos) == variable, "greyed out, the page says when it can be used");
        b.mouse(at->x, at->y, true), b.frame(2), b.button(at->x, at->y, true, true), b.frame(2), b.button(at->x, at->y, false, true), b.frame(30);
        check(all_text().find(told) != std::string::npos, "... and told to a finger that taps it");
        check(applied().follow_display != variable, "... which switches it only where it can be used");
        b.menu->finish();
    }
}

void test_worked() {
    SDL_SetWindowSize(g_window, 1280, 720);
    SDL_SyncWindow(g_window);
    {
        Bench b(g_folder / "worked", [](Settings& s) { s.language = "en-US"; });
        b.open();
        check(b.paused && place("Controllers").has_value() && all_text().size() > 400, "the letters drawn are found");
        // Ctrl+Page Down turns the page, to its top, and the arrows go on from there.
        const auto turn = [&](SDL_Scancode with) {
            g_keys[SDL_SCANCODE_LCTRL] = true;
            b.key(SDL_SCANCODE_LCTRL, true), b.frame();
            b.tap(with);
            g_keys[SDL_SCANCODE_LCTRL] = false;
            b.key(SDL_SCANCODE_LCTRL, false), b.frame(4);
        };
        ImGui::SetScrollY(page_window(), 300);
        b.frame(2);
        turn(SDL_SCANCODE_PAGEDOWN);
        check(place("Quality,allatonce").has_value() && page_window()->Scroll.y == 0, "Ctrl+Page Down: the next page, from its top");
        check(GImGui->NavId != 0, "an item of the new page has the focus");
        for (int i = 0; i < 60; ++i) b.tap(SDL_SCANCODE_DOWN);
        check(page_window()->Scroll.y > 0 && place("Close(Esc)").has_value(), "the arrows reach the page's end, Close stays");
        turn(SDL_SCANCODE_PAGEUP);
        check(place("Playeronecontroller").has_value(), "Ctrl+Page Up: the page before");
        // The mouse over everything: explanations within the window, no two items of one identity.
        for (int p = 0; p < 5; ++p) {
            b.page(p);
            std::set<std::string> wrong;
            for (int part = 0; part < 12; ++part) {
                ImGuiWindow* const window = page_window();
                for (float y = window->InnerRect.Min.y + 4; y < window->InnerRect.Max.y; y += 13)
                    for (const float x : {60.0f, 700.0f}) {
                        b.mouse(x, y), b.frame(2);
                        if (GImGui->HoveredIdPreviousFrameItemCount > 1) wrong.insert("two items of one identity at " + std::to_string(int(y)));
                    }
                if (window->Scroll.y >= window->ScrollMax.y) break;
                ImGui::SetScrollY(window, window->Scroll.y + window->InnerRect.GetHeight() * 0.9f), b.frame(2);
            }
            for (const std::string& m : wrong) check(false, std::string(kPages[p]) + ": " + m);
        }
        b.mouse(5, 5);
        // Two graphics cards of one name in the open list.
        b.page(1);
        ImGui::SetScrollY(page_window(), page_window()->ScrollMax.y), b.frame(2);
        if (const auto at = place("Thebestone"); at) {
            b.mouse(at->x, at->y), b.frame(2);
            b.button(at->x, at->y, true), b.frame(2), b.button(at->x, at->y, false), b.frame(4);
            const ImGuiWindow* const list = GImGui->OpenPopupStack.Size ? GImGui->OpenPopupStack[0].Window : nullptr;
            check(list, "the list of graphics cards opens");
            for (float y = list ? list->Pos.y : 0; list && y < list->Pos.y + list->Size.y; y += 5) {
                b.mouse(list->Pos.x + 40, y), b.frame(2);
                if (GImGui->HoveredIdPreviousFrameItemCount > 1) check(false, "two graphics cards of one name have one identity");
            }
            b.tap(SDL_SCANCODE_ESCAPE), b.frame(2);
        } else {
            check(false, "the graphics device is on the page");
        }
        // The pause key (a headset's, and what the Android app and the iPad send for headphones pulled out or a call):
        // it opens the menu, and never closes one, or the second of two would set the game going again.
        b.tap(SDL_SCANCODE_ESCAPE), b.frame(2);
        check(!b.menu->is_open() && !b.paused, "closed, the game runs");
        b.tap(SDL_SCANCODE_MEDIA_PAUSE), b.frame(2);
        check(b.menu->is_open() && b.paused, "the pause key opens the menu, and the game stands still");
        b.tap(SDL_SCANCODE_MEDIA_PAUSE), b.frame(2);
        check(b.menu->is_open() && b.paused, "pressed again it stays open");
        // A finger on a slider: sideways it is the slider's, up it is the page's, and the slider stays.
        b.page(2), b.page(0);
        ImGui::SetScrollY(page_window(), 0), b.frame(2);
        const auto on = place("50%");
        check(on.has_value(), "a slider at 50%");
        if (on) {
            b.mouse(on->x, on->y, true), b.button(on->x, on->y, true, true), b.frame(2);
            for (int i = 1; i <= 10; ++i) b.mouse(on->x + float(i) * 8, on->y, true), b.frame();
            b.button(on->x + 80, on->y, false, true), b.frame(2);
            check(b.base.stick_threshold > 52 && page_window()->Scroll.y == 0, "a finger drawn sideways moves the slider");
            const unsigned moved = b.base.stick_threshold;
            b.mouse(on->x - 200, on->y, true), b.button(on->x - 200, on->y, true, true), b.frame(2);
            for (int i = 1; i <= 10; ++i) b.mouse(on->x - 200, on->y - float(i) * 8, true), b.frame();
            b.button(on->x - 200, on->y - 80, false, true), b.frame(2);
            check(b.base.stick_threshold == moved, "a finger drawn up leaves the slider it began on");
            check(std::fabs(page_window()->Scroll.y - 80) < 2, "and moves the page with it: " + std::to_string(page_window()->Scroll.y));
        }
        // A control set by keyboard: the program's own key is refused with a word, the next is taken, and what became
        // of it is said on the page the player is looking at.
        b.page(0);
        for (int i = 0; i < 300 && !place("Pressakey").has_value(); ++i) {
            if (const auto add = place("Add"); add && add->y < 700) {
                b.mouse(add->x, add->y), b.frame(2);
                b.button(add->x, add->y, true), b.frame(), b.button(add->x, add->y, false), b.frame(2);
            } else {
                ImGui::SetScrollY(page_window(), page_window()->Scroll.y + 100), b.frame(2);
            }
        }
        check(place("Pressakey").has_value(), "Add waits for a key");
        b.tap(SDL_SCANCODE_F3), b.frame(2);
        check(place("F3isthisprogram'sownkey").has_value() && !applied().performance_overlay, "F3 is refused, and says so");
        b.tap(SDL_SCANCODE_W), b.frame(2);
        check(place("movedherefrom").has_value(), "W is taken, and where it was is said");
        check(b.base.controls[kCtlA].back().key == "W", "and it is A's");
        // A player's name closed over with F1 is kept.
        b.page(3);
        ImGui::SetScrollY(page_window(), 0), b.frame(2);
        if (const auto name = place("Name"); name) {
            b.mouse(name->x - 200, name->y), b.frame(2);
            b.button(name->x - 200, name->y, true), b.frame(), b.button(name->x - 200, name->y, false), b.frame(2);
            SDL_Event typed{};
            typed.type = SDL_EVENT_TEXT_INPUT, typed.text.windowID = SDL_GetWindowID(g_window), typed.text.text = "Toadette";
            b.send(typed), b.frame(2);
            b.tap(SDL_SCANCODE_F1), b.frame(2);
            check(!b.menu->is_open(), "F1 closes it while a name is typed");
            const auto players = nx::save::players(b.data);
            check(!players.empty() && players[0].name == "Toadette", "and the name is kept");
            b.open();
        } else {
            check(false, "the player's name is on the page");
        }
        // Kept while the menu is still open.
        SDL_Delay(2100);
        b.frame(3);
        SDL_Delay(200);
        check(load_settings(b.data).settings.stick_threshold == b.base.stick_threshold, "a change is in the file with the menu open");
        b.menu->finish();
    }
}

// The menu, just opened, and its question answer the first press, the question with its first answer, whatever the mouse
// did before; a key held since the game presses nothing.
void test_first_press() {
    SDL_SetWindowSize(g_window, 1280, 720);
    SDL_SyncWindow(g_window);
    Bench b(g_folder / "first_press", [](Settings& s) { s.language = "en-US"; });
    const auto held = [&](bool down, bool repeat) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, e.key.windowID = SDL_GetWindowID(g_window);
        e.key.scancode = SDL_SCANCODE_RETURN, e.key.key = SDLK_RETURN, e.key.down = down, e.key.repeat = repeat;
        b.send(e);
    };
    const auto click = [&](float x, float y) {
        b.mouse(x, y), b.frame(2);
        b.button(x, y, true), b.frame(2), b.button(x, y, false), b.frame(3);
    };
    b.open();
    check(GImGui->NavCursorVisible && GImGui->NavId, "the menu opens with something highlighted");
    for (const int way : {0, 1, 2}) {
        const auto quit = place("Quitthegame");
        if (!quit) return check(false, "Quit the game is there");
        click(quit->x, quit->y);
        check(GImGui->OpenPopupStack.Size == 1, "a click opens the question");
        if (way == 1) b.mouse(200, 600), b.frame(2), b.mouse(220, 610), b.frame(2);
        if (way == 2) click(5, 715);
        for (int i = 0; i < 40; ++i) held(true, true), b.frame();
        check(GImGui->OpenPopupStack.Size == 1, "Enter held since the game answers nothing");
        held(false, false), b.frame(2);
        b.tap(SDL_SCANCODE_RETURN), b.frame(2);
        check(GImGui->OpenPopupStack.Size == 0 && b.menu->is_open(), "the first press of Enter keeps playing, way " + std::to_string(way));
    }
    b.menu->finish();
}

// Keys, clicks, drags and window sizes at random: whatever a player does, the settings stay ones the file can hold and
// the menu lives on. (Not pressed: what opens a folder or a file dialog of the system's.)
void test_at_random() {
    std::mt19937 dice(8000);
    const auto roll = [&](unsigned n) { return dice() % n; };
    const std::pair<int, int> sizes[] = {{1280, 720}, {640, 360}, {2560, 1080}, {2400, 1080}, {800, 1280}, {320, 200}};
    for (const char* language : {"en-US", "de", "ja"}) {
        Bench b(g_folder / "random", [&](Settings& s) { s.language = language; });
        b.open();
        std::string wrong;
        const auto kept_out = [](ImGuiID id) {
            if (!id) return false;
            for (const char* name : {"Open the data folder", "Open the mods folder", "Import save", "Choose save file"})
                for (const ImGuiWindow* w : GImGui->Windows) {
                    if (id == ImHashStr((std::string("###") + name).c_str(), 0, w->ID)) return true;
                    for (int t = 0; t < GImGui->TabBars.GetMapSize(); ++t)
                        if (const ImGuiTabBar* bar = GImGui->TabBars.TryGetMapData(t))
                            for (const ImGuiTabItem& tab : bar->Tabs)
                                if (id == ImHashStr((std::string("###") + name).c_str(), 0, tab.ID)) return true;
                }
            return false;
        };
        for (int i = 0; i < 2500 && wrong.empty(); ++i) {
            const ImVec2 room = ImGui::GetIO().DisplaySize;
            const float x = float(roll(unsigned(room.x))), y = float(roll(unsigned(room.y)));
            const bool touch = roll(3) == 0;
            switch (roll(9)) {
                case 0: case 1: case 2: case 3:
                    b.mouse(x, y, touch), b.frame(2);
                    if (kept_out(GImGui->HoveredId)) break;
                    b.button(x, y, true, touch), b.frame();
                    if (roll(2))
                        for (int k = 1; k < 6; ++k) b.mouse(x + float(k) * (float(roll(60)) - 30), y + float(k) * (float(roll(60)) - 30), touch), b.frame();
                    b.button(x, y, false, touch), b.frame();
                    break;
                case 4: case 5: {
                    static constexpr SDL_Scancode keys[] = {SDL_SCANCODE_TAB, SDL_SCANCODE_DOWN, SDL_SCANCODE_UP, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
                                                            SDL_SCANCODE_RETURN, SDL_SCANCODE_SPACE, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_F1, SDL_SCANCODE_F3,
                                                            SDL_SCANCODE_W, SDL_SCANCODE_DELETE, SDL_SCANCODE_HOME, SDL_SCANCODE_END};
                    const SDL_Scancode key = keys[roll(unsigned(std::size(keys)))];
                    if ((key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_SPACE) && kept_out(GImGui->NavId)) break;
                    b.tap(key);
                    break;
                }
                case 6: b.page(int(roll(3))); break;
                case 7: {
                    SDL_Event e{};
                    e.type = SDL_EVENT_MOUSE_WHEEL, e.wheel.windowID = SDL_GetWindowID(g_window);
                    e.wheel.y = float(int(roll(7)) - 3), e.wheel.integer_y = int(e.wheel.y);
                    b.send(e), b.frame();
                    break;
                }
                default:
                    if (roll(20) == 0) {
                        const auto [w, h] = sizes[roll(unsigned(std::size(sizes)))];
                        SDL_SetWindowSize(g_window, w, h), SDL_SyncWindow(g_window), b.frame(2);
                    }
            }
            if (!b.menu->is_open()) b.menu->open(), b.frame(3);
            Settings back, now = b.base;
            std::string error;
            set_original_display(now, false);  // (the original picture to compare isn't kept)
            if (!parse_settings(settings_text(now), back, error) || !(back == now)) wrong = "a setting the file can't hold: " + error;
            if (!b.menu->is_open()) wrong = "the menu doesn't open again";
        }
        check(wrong.empty(), std::string(language) + ", at random: " + wrong);
        b.menu->finish();
    }
}

// What the command line set for the run: the menu obeys it, and the player's own press takes the setting back.
void test_overridden() {
    std::vector<std::string> errors;
    const auto run = [&](const std::vector<std::string>& args) { return parse_overrides(args, nullptr, errors); };
    {
        Bench b(g_folder / "volume", [](Settings& s) { s.volume = 80; }, run({"--volume", "20"}));
        check(applied().volume == 20, "--volume");
        b.menu->change_volume(5);
        check(applied().volume == 25 && b.base.volume == 25, "a press for more: from what is heard");
        b.menu->toggle_mute();
        check(applied().muted && applied().volume == 25, "the sound off keeps the volume");
        check(on_disk(b).muted && on_disk(b).volume == 25, "for the next start too");
        b.menu->change_volume(5);
        check(!applied().muted && applied().volume == 30, "a press for more: the sound is on again");
    }
    {
        Bench b(g_folder / "overlay", [](Settings& s) { s.language = "en-US"; }, run({"--set", "performance_overlay=on", "--set", "menu_scale=150"}));
        b.frame(3);
        check(all_text().find("frametimes:") != std::string::npos, "--set performance_overlay=on shows it");
        check(ImGui::GetStyle().FontScaleMain > 1.4f, "--set menu_scale");
        b.tap(SDL_SCANCODE_F3), b.frame(3);
        check(!applied().performance_overlay, "F3 turns it off all the same");
    }
    {
        Bench b(g_folder / "original", [](Settings& s) { s.language = "en-US", s.internal_scale = 200; });
        b.open();
        set_original_display(b.base, true);
        b.frame(3);
        check(all_text().find("Fromthenextstart") == std::string::npos, "the original picture to compare: nothing for the next start");
        set_original_display(b.base, false);
        b.frame(3);
        b.menu->finish();
    }
    {
        // The data folder gone while playing (a drive pulled out, a full disk): said, and saved once it is back.
        Bench b(g_folder / "gone", [](Settings& s) { s.language = "en-US", s.volume = 50; });
        const std::filesystem::path away = g_folder / "gone.away";
        std::error_code ec;
        std::filesystem::rename(b.data, away, ec);
        check(!ec && bool(std::ofstream(b.data) << "in the way"), "the folder is taken away");
        b.open();
        b.menu->change_volume(5);
        for (int i = 0; i < 100 && all_text().find("couldn'tbesaved") == std::string::npos; ++i) SDL_Delay(10), b.frame();
        check(all_text().find("couldn'tbesaved") != std::string::npos, "a settings file that can't be written is said");
        check(applied().volume == 55, "the change counts all the same");
        std::filesystem::remove(b.data, ec);
        std::filesystem::rename(away, b.data, ec);
        check(!ec && on_disk(b).volume == 55, "and is saved when the folder is back");
    }
    check(errors.empty(), "the options read");
}

// A build of the game the engine table doesn't know: said beside what then does nothing.
void test_other_build() {
    for (const bool other : {false, true}) {
        g_other_build = other;
        Bench b(g_folder / "build", [](Settings& s) { s.language = "en-US"; });
        b.open();
        b.page(1);
        check((all_text().find("Notavailablewiththisversion") != std::string::npos) == other, "a setting without effect is said, only then");
        b.menu->finish();
    }
    // Pressed all over with the mouse, such a setting stays as it is. (The buttons that set many at once do set them.)
    Bench b(g_folder / "build", [](Settings& s) {
        s.language = "en-US", s.aspect = Aspect::r21_9, s.frame_rate = FrameCap::fps120, s.mouse_camera = true;
    });
    b.open();
    const auto resting = [&] {
        std::map<std::string, std::string> values;
        std::istringstream lines(settings_text(b.base));
        for (std::string line; std::getline(lines, line);)
            if (const size_t at = line.find(" ="); at != std::string::npos)
                if (const auto need = need_of(line.substr(0, at)); need && *need != nx::game::Option::count) values[line.substr(0, at)] = line;
        return values;
    };
    const auto before = resting();
    check(before.size() > 15, "the settings that rest on the engine");
    std::set<std::string> changed;
    for (int p = 0; p < 3; ++p) {
        b.page(p);
        for (int part = 0; part < 40; ++part) {
            ImGuiWindow* const window = page_window();
            for (float y = window->InnerRect.Min.y + 6; y < window->InnerRect.Max.y; y += 14) {
                for (const float x : {40.0f, 260.0f, 1000.0f}) {
                    b.mouse(x, y), b.frame(2);
                    bool many = false;
                    for (const char* name : {"Light", "Balanced", "Best", "Original"}) many = many || GImGui->HoveredId == ImHashStr((std::string("###") + name).c_str(), 0, window->ID);
                    if (many) continue;
                    b.button(x, y, true), b.frame(), b.button(x, y, false), b.frame(3);
                    for (int i = 0; i < 3 && GImGui->OpenPopupStack.Size; ++i) {  // (the first of a list's lines)
                        if (const ImGuiWindow* const list = GImGui->OpenPopupStack[0].Window; !i && list && (list->Flags & ImGuiWindowFlags_ChildMenu) == 0 && !(list->Flags & ImGuiWindowFlags_Modal))
                            b.mouse(list->Pos.x + 20, list->Pos.y + 14), b.frame(2), b.button(list->Pos.x + 20, list->Pos.y + 14, true), b.frame(), b.button(list->Pos.x + 20, list->Pos.y + 14, false), b.frame(3);
                        else b.tap(SDL_SCANCODE_ESCAPE), b.frame(2);
                    }
                    if (!b.menu->is_open()) b.open(), b.page(p);
                }
            }
            if (window->Scroll.y >= window->ScrollMax.y) break;
            ImGui::SetScrollY(window, window->Scroll.y + window->InnerRect.GetHeight() * 0.9f), b.frame(2);
        }
        for (const auto& [key, line] : resting())
            if (before.at(key) != line) changed.insert(line);
    }
    for (const std::string& line : changed) check(false, "another build: a setting without effect can still be changed: " + line);
    check(!(b.base == default_settings()) && b.base.volume != default_settings().volume, "the others can");
    b.menu->finish();
    g_other_build = false;
}

// Photo mode from the menu: the menu goes, the game runs on, and the controls are the camera's until B or Escape.
void test_photo() {
    SDL_SetWindowSize(g_window, 1280, 720);
    SDL_SyncWindow(g_window);
    Bench b(g_folder / "photo", [](Settings& s) { s.language = "en-US"; });
    const auto begin = [&] {
        b.open();
        b.page(2), b.page(1);
        const auto at = place("Photomode");
        check(at.has_value(), "photo mode is on the Display page");
        if (!at) return;
        b.mouse(at->x, at->y), b.frame(2);
        b.button(at->x, at->y, true), b.frame(2), b.button(at->x, at->y, false), b.frame(2);
    };
    g_pad.buttons = host::kPadA;  // (still held from the menu)
    begin();
    check(g_photo && !b.menu->is_open() && !b.paused && b.menu->blocks_game_input(), "photo mode: the menu is gone, the game gets no input");
    b.frame(2);
    check(place("Photomode:").has_value(), "what the buttons do is said");
    b.frame(3);
    check(g_screenshots == 0, "the button that chose it saves no picture");
    g_pad = {}, g_pad.right_x = 0.5f, g_pad.right_trigger = 1.0f;
    g_keys[SDL_SCANCODE_W] = true;
    b.frame(2);
    check(g_photo_input.turn == 0.5f && g_photo_input.nearer == 1.0f && g_photo_input.up == 1.0f && g_photo_input.side == 0, "sticks, triggers and keys move the camera");
    g_keys[SDL_SCANCODE_W] = false;
    g_pad.buttons = host::kPadA;
    b.frame(5);
    check(g_screenshots == 1 && g_photo, "A saves one picture");
    g_pad.buttons = host::kPadB;
    b.frame(2);
    check(!g_photo && !b.menu->blocks_game_input(), "B ends it");
    g_pad = {};
    begin();
    b.tap(SDL_SCANCODE_ESCAPE);
    check(!g_photo && !b.menu->is_open(), "Escape ends it, and opens no menu");
    begin();
    b.menu->open(), b.frame(4);
    check(!g_photo && b.menu->is_open() && b.paused, "the menu opened: over");
    b.tap(SDL_SCANCODE_ESCAPE);
    g_scene = false;
    begin();
    b.frame(2);
    check(!b.menu->blocks_game_input() && place("Thereisnoscene").has_value(), "no scene: said, and over");
    g_scene = true;
    // A controller gone is said, though the game isn't set to pause for it.
    g_pad_there = true, b.frame(2);
    g_pad_there = false, b.frame(2);
    check(place("Acontrollerwasdisconnected").has_value() && !b.menu->is_open(), "a controller gone is said");
    b.menu->finish();
}

// The high contrast menu: every letter 7 to 1 and more against what it lies on.
void test_contrast() {
    Bench b(g_folder / "contrast", [](Settings& s) { s.language = "en-US", s.menu_contrast = true; });
    b.open();
    const auto light = [](const ImVec4& c) {
        const auto one = [](float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
        return 0.2126f * one(c.x) + 0.7152f * one(c.y) + 0.0722f * one(c.z);
    };
    const ImVec4* const colours = ImGui::GetStyle().Colors;
    for (const ImGuiCol text : {ImGuiCol_Text, ImGuiCol_TextDisabled})
        for (const ImGuiCol under : {ImGuiCol_WindowBg, ImGuiCol_PopupBg, ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_Button,
                                     ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Header, ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive,
                                     ImGuiCol_Tab, ImGuiCol_TabHovered, ImGuiCol_TabSelected, ImGuiCol_SliderGrab, ImGuiCol_TableHeaderBg}) {
            const float ratio = (light(colours[text]) + 0.05f) / (light(colours[under]) + 0.05f);
            check(ratio >= (text == ImGuiCol_Text ? 7.0f : 4.5f) && colours[under].w == 1.0f,
                  std::string("contrast of ") + ImGui::GetStyleColorName(text) + " on " + ImGui::GetStyleColorName(under) + ": " + std::to_string(ratio));
        }
    check(ImGui::GetStyle().FrameBorderSize >= 1.0f, "and borders");
    picture("contrast");
    b.menu->finish();
}

// The buttons by what the player's pad prints.
void test_pad_words() {
    using F = host::FaceLabel;
    for (const auto& [faces, wanted] : {std::pair{std::array{F::b, F::a, F::y, F::x}, "LandR:"}, {std::array{F::other, F::other, F::other, F::other}, "L1andR1:"},
                                       {std::array{F::a, F::b, F::x, F::y}, "LBandRB:"}}) {
        g_faces = faces;
        Bench b(g_folder / "pads", [](Settings& s) { s.language = "en-US"; });
        b.open();
        check(place(wanted).has_value(), std::string("the pages' buttons as printed: ") + wanted);
        b.menu->finish();
    }
    g_faces = {};
}

}  // namespace

int main(int argc, char** argv) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    if (!SDL_Init(SDL_INIT_VIDEO)) return std::fprintf(stderr, "no dummy video driver: %s\n", SDL_GetError()), 77;
    vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
    qilin::rt::set_build("menu test");
    g_window = SDL_CreateWindow("menu test", 1280, 720, SDL_WINDOW_RESIZABLE);
    g_folder = std::filesystem::temp_directory_path() / ("toad_menu_test_" + std::to_string(std::random_device{}()));
    g_pads = {{"k", "Pro Controller", 1, 12, false}};
    g_gpu.usable = {"Off-screen card", "Off-screen card"};
    g_gpu.fsr3_storage_images = true;
    if (argc > 4) {  // width height size% language...: only those pages, to be looked at
        test_drawn(std::atoi(argv[1]), std::atoi(argv[2]), unsigned(std::atoi(argv[3])), {argv + 4, argv + argc});
        test_said(std::atoi(argv[1]), std::atoi(argv[2]), unsigned(std::atoi(argv[3])), {argv + 4, argv + argc});
        test_opened(std::atoi(argv[1]), std::atoi(argv[2]), unsigned(std::atoi(argv[3])), {argv + 4, argv + argc});
    } else {
        std::vector<std::string> all;
        for (const char* code : {"en-US", "de", "fr", "es", "it", "nl", "pt-BR", "ru", "ja", "ko", "zh-Hans", "zh-Hant"}) all.emplace_back(code);
        test_worked();
        test_first_press();
        test_told_without_mouse();
        test_idle();
        test_warnings();
        for (const auto& [w, h, size] : {std::array{1280, 720, 100}, {640, 360, 200}, {360, 640, 75}, {1280, 720, 200}}) test_order(w, h, unsigned(size));
        test_finger_on_text();
        test_overridden();
        test_other_build();
        test_at_random();
        test_pad_words();
        test_photo();
        test_contrast();
        test_drawn(1280, 720, 100, all);
        test_drawn(640, 360, 100, all);
        test_drawn(1280, 720, 200, all);
        test_drawn(360, 640, 75, all);
        test_drawn(360, 640, 200, {"de", "ru", "ja"});
        test_drawn(640, 360, 200, {"fr", "en-US"});
        test_drawn(320, 200, 200, {"de", "fr", "zh-Hans"});
        test_opened(640, 360, 100, {"de", "ru"});
        test_opened(360, 640, 200, {"de"});
        test_opened(1280, 720, 200, {"fr"});
        test_said(1280, 720, 100, all);
        test_said(360, 640, 75, all);
        test_said(640, 360, 100, all);
        test_said(360, 640, 200, {"de", "ru"});
        test_said(320, 200, 200, {"de", "ru"});
        test_said(1280, 720, 200, all);
    }
    std::error_code ec;
    std::filesystem::remove_all(g_folder, ec);
    SDL_DestroyWindow(g_window);
    SDL_Quit();
    std::fprintf(stderr, failures ? "toad_settings_menu_test: %d failed\n" : "toad_settings_menu_test: all passed\n", failures);
    return failures ? 1 : 0;
}
