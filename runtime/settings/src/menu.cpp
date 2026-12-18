// The settings menu (menu.hpp). Runtime code: no std::format.
#include "nx/settings/menu.hpp"

#include <utility>
#include <SDL3/SDL.h>
#include <imgui.h>
#include <cmath>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "nx/game/view.h"
#include "nx/hid/hid.hpp"
#include "nx/settings/apply.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/path.hpp"

namespace nx::settings {
namespace host = qilin::host;

namespace {

constexpr uint64_t kHintMs = 8000;     // how long the hint shows at the start
constexpr uint64_t kCaptureMs = 6000;  // how long a control waits to be pressed
constexpr const char* kHint = "F1 or Esc (controller: Back + Start): settings";
constexpr uint32_t kMouseBits = host::kPadClick | host::kPadMouseRight | host::kPadMouseMiddle;

// ImGui's Vulkan backend loads its functions through volk's loader.
VkInstance g_instance = VK_NULL_HANDLE;
PFN_vkVoidFunction load(const char* name, void*) { return vkGetInstanceProcAddr(g_instance, name); }
void check(VkResult r) {
    if (r < 0) std::fprintf(stderr, "settings menu: Vulkan error %d\n", int(r));
}

uint32_t lowest_bit(uint32_t v) { return v & (~v + 1); }

// The menu's scale: 1.25x, as the other recomps have it, times the display's own.
float menu_scale(SDL_Window* window) {
    float dpi = SDL_GetWindowDisplayScale(window);
    // ImGui's framebuffer scale already accounts for physical pixels per window coordinate.
    const float density = SDL_GetWindowPixelDensity(window);
    if (std::isfinite(density) && density > 0.0f) dpi /= density;
    if (!std::isfinite(dpi) || dpi <= 0.0f) return 1.0f;
#if defined(QILIN_IOS)
    dpi = std::max(1.0f, dpi);
#endif
    return dpi;
}// The style at that scale, made again from the start (ScaleAllSizes multiplies what is there).
void scale_style(float dpi) {
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.ScaleAllSizes(1.25f * dpi);
    style.FontScaleMain = 1.25f;
    style.FontScaleDpi = dpi;
    ImGui::GetStyle() = style;
}
void follow_scale(SDL_Window* window, float& dpi) {
    if (const float now = menu_scale(window); now != dpi) dpi = now, scale_style(now);
}

// A binding as the menu shows it, a key as the keyboard's layout labels it (the settings keep SDL's name for the
// key's place: the key labelled A on a French keyboard is "Q"). The layout's label where the menu's font has it
// (Latin-1), else SDL's name. A face button as the player's pad prints it (`labels`, Display::face_labels): the
// settings name them by place, as an Xbox pad does, so a Switch Pro Controller's A (its right button) is "pad:B".
std::string input_label(const Binding& b, const std::array<host::FaceLabel, 4>& labels) {
    if (b.kind == Binding::kPad && host::lettered_faces(labels)) {
        constexpr uint32_t places[4] = {host::kPadA, host::kPadB, host::kPadX, host::kPadY};
        constexpr const char* letters[] = {"?", "A", "B", "X", "Y"};
        for (size_t i = 0; i < 4; ++i)
            if (b.pad == places[i]) return std::string("Pad ") + letters[static_cast<size_t>(labels[i])];
    }
    if (b.kind != Binding::kKey) return binding_label(b);
    const SDL_Scancode place = SDL_GetScancodeFromName(b.key.c_str());
    const char* label = place == SDL_SCANCODE_UNKNOWN ? nullptr : SDL_GetKeyName(SDL_GetKeyFromScancode(place, SDL_KMOD_NONE, false));
    if (!label || !*label) return binding_label(b);
    for (const char* at = label; *at;)
        if (SDL_StepUTF8(&at, nullptr) > 0xFF) return binding_label(b);
    return label;
}

// A percent slider over an unsigned setting.
bool percent(const char* label, unsigned& value, int lo, int hi, const char* format = "%d%%") {
    int v = int(value);
    if (!ImGui::SliderInt(label, &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) return false;
    value = unsigned(v);
    return true;
}
template <typename E, size_t N>
bool choice(const char* label, E& value, const std::array<const char*, N>& names) {
    int v = int(value);
    if (!ImGui::Combo(label, &v, names.data(), int(N))) return false;
    value = E(v);
    return true;
}
void tooltip(const char* text) {
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", text);
}

}  // namespace

void apply_to_display(host::Display& display, const Settings& s) {
    display.set_picture(picture_of(s));
    if (display.fullscreen() != s.fullscreen) display.set_fullscreen(s.fullscreen);
    display.set_player_controllers(s.controller1, s.controller2);
    display.set_input_thresholds(s.stick_threshold, s.trigger_threshold, 25);
    display.set_rumble_strength(s.rumble_strength);
}

Menu::Menu(host::Display& display, Settings& base, const Overrides& overrides, std::filesystem::path folder, Game game,
           bool writable)
    : display_(display), s_(base), overrides_(overrides), folder_(std::move(folder)), game_(std::move(game)),
      writable_(writable) {
    started_ = last_applied_ = effective(s_, overrides_);
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (!window) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the settings file is the only file
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    dpi_ = menu_scale(window);
    scale_style(dpi_);

    sdl_backend_ = ImGui_ImplSDL3_InitForVulkan(window);
    // Every controller works the menu, not only the first one SDL lists.
    if (sdl_backend_) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    host::Gpu& gpu = display.gpu();
    g_instance = gpu.instance;
    if (!sdl_backend_ || !ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, load)) {
        std::fprintf(stderr, "the settings menu can't start (its SDL or Vulkan side)\n");
        return;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = gpu.instance;
    ii.PhysicalDevice = gpu.physical;
    ii.Device = gpu.device;
    ii.QueueFamily = gpu.family;
    ii.Queue = gpu.queue;
    ii.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    ii.MinImageCount = std::max(2u, display.swap_image_count());
    ii.ImageCount = ii.MinImageCount;
    ii.UseDynamicRendering = true;
    VkFormat format = display.swap_format();
    if (format != VK_FORMAT_UNDEFINED) {
        auto& rendering = ii.PipelineInfoMain.PipelineRenderingCreateInfo;
        rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
    }
    ii.CheckVkResultFn = check;
    vulkan_backend_ = ImGui_ImplVulkan_Init(&ii);
    if (!vulkan_backend_) {
        std::fprintf(stderr, "the settings menu can't start (its Vulkan side)\n");
        return;
    }
    display.set_overlay([this, format](VkCommandBuffer cb) mutable {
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
    display.set_event_hook([this](const void* e) { return handle(e); });
    ok_ = true;
    hint_ = true;
    hint_until_ = SDL_GetTicks() + kHintMs;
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

bool Menu::take_controls_changed() {
    const bool was = controls_changed_;
    controls_changed_ = false;
    return was;
}

void Menu::save() {
    if (!writable_) return;
    if (!save_settings(folder_, s_)) {
        const std::string where = qilin::utf8_path(settings_file(folder_));
        std::fprintf(stderr, "the settings can't be saved to %s\n", where.c_str());
        // On screen too (the console isn't seen from the launcher): a full disk, or the file held by a sync client or
        // a virus scanner, and the player thought the changes kept.
        notify("The settings couldn't be saved to " + where + ": they last until the game closes. Change one again to retry.");
    }
}

void Menu::apply_if_changed() {
    const Settings now = effective(s_, overrides_);
    if (now == last_applied_) return;
    bool controls = false;
    for (unsigned c = 0; c < kControlCount; ++c) controls = controls || now.controls[c] != last_applied_.controls[c];
    controls_changed_ = controls_changed_ || controls;
    // Full screen is pushed to the window only when the setting itself changed: the window's own state (F11 with
    // --fullscreen or --windowed given, which the setting doesn't follow) isn't undone by another change.
    Settings applied = now;
    if (now.fullscreen == last_applied_.fullscreen) applied.fullscreen = display_.fullscreen();
    last_applied_ = now;
    apply_settings(applied, Apply::change);
}

bool Menu::handle(const void* event) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(event);
    if (!ok_) return false;
    const bool lost_focus = e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
                            e.type == SDL_EVENT_DID_ENTER_BACKGROUND;
    if (lost_focus) {
        menu_shortcut_.clear();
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
                                             display_.focused() && capture_ < 0 && !wait_release_);
    }
    if (capture_ >= 0 && lost_focus) {
        capture_ = -1;
        wait_release_ = true;
        note_ = "Binding cancelled: the window lost focus.";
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
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                capture_ = -1, wait_release_ = true, note_.clear();
            } else if (name && *name && !key_reserved(name)) {
                bind({Binding::kKey, 0, name});
            }
        }
        return true;
    }
    const bool shown = open_ || opening_;
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
            // Give an active editor or popup the first chance to handle Escape.
            if (e.key.key == SDLK_ESCAPE && open_ &&
                (ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))) break;
            if (!e.key.repeat && (e.key.key == SDLK_F1 || e.key.key == SDLK_ESCAPE)) {
                toggle();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F3) {  // the frame-time readout, kept in the settings
                s_.performance_overlay = !s_.performance_overlay;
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
    if (!sync_backend && (open_ || e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED))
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

void Menu::toggle() {
    if (open_ || opening_) {
        close();
        return;
    }
    opening_ = true;
    if (game_.pause) game_.pause(true);  // the game parks; tick() opens the menu then
}

void Menu::close() {
    if (open_) {
        apply_if_changed();
        save();
    }
    if (open_) ImGui::SetWindowFocus(nullptr);
    open_ = opening_ = false;
    capture_ = -1;
    drawn_ = false;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
    wait_release_ = false;
    if (game_.pause) game_.pause(false);
}

bool Menu::capture_ready() {
    if (SDL_GetTicks() < capture_until_) return true;
    capture_ = -1;
    wait_release_ = true;
    note_ = "Nothing was pressed: unchanged.";
    return false;
}

void Menu::bind(const Binding& b) {
    note_.clear();
    // An input presses one control: taken from another it had.
    for (unsigned c = 0; c < kControlCount; ++c) {
        auto& list = s_.controls[c];
        if (!std::erase(list, b)) continue;
        if (int(c) != capture_) note_ = input_label(b, display_.face_labels()) + " moved here from " + control_label(Control(c)) + ".";
    }
    s_.controls[capture_].push_back(b);
    capture_ = -1;
    wait_release_ = true;
    apply_if_changed();
}

void Menu::tick() {
    if (!ok_) return;
    // The window's full screen (F11, Alt+Enter, the window manager) is the setting's.
    if (display_.take_fullscreen_changed() && !overridden(overrides_, "fullscreen") &&
        s_.fullscreen != display_.fullscreen()) {  // (the start's own switch to full screen rewrites nothing)
        s_.fullscreen = display_.fullscreen();
        last_applied_.fullscreen = s_.fullscreen;  // (already so: not applied again)
        save();
    }
    if (opening_ && (!game_.parked || game_.parked())) {
        opening_ = false, open_ = true, hint_ = false;
        focus_next_ = true;  // (see draw: the window is focused at each visit's first frame)
        lists_loaded_ = false;
        ImGui::GetIO().ClearEventsQueue();
        ImGui::GetIO().ClearInputKeys();
        ImGui::GetIO().ClearInputMouse();
    }
    ImGuiIO& io = ImGui::GetIO();
    if (open_ && capture_ >= 0 && capture_ready()) {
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
    if (wait_release_ && display_.buttons_for_menu() == 0) {
        io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
        wait_release_ = false;
    }
    if (open_) {
        follow_scale(static_cast<SDL_Window*>(display_.sdl_window()), dpi_);
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        if (!display_.focused())
            ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        ImGui::NewFrame();
        draw_menu();
        ImGui::Render();
        drawn_ = true;
        apply_if_changed();  // shown at once, under the menu
        if (close_asked_ || quit_) {
            close_asked_ = false;
            if (quit_) {
                apply_if_changed();
                save();
            } else {
                close();
            }
        }
        return;
    }
    if (hint_ && SDL_GetTicks() >= hint_until_) hint_ = false;
    const bool banner = SDL_GetTicks() < banner_until_;
    float pointer_x = 0, pointer_y = 0;
    const bool pointer = nx::hid::stick_pointer(pointer_x, pointer_y);
    if (hint_ || banner || s_.performance_overlay || pointer) {
        follow_scale(static_cast<SDL_Window*>(display_.sdl_window()), dpi_);
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        if (!display_.focused())
            ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        ImGui::NewFrame();
        if (hint_ || banner) draw_hint();
        if (s_.performance_overlay) draw_frame_times();
        if (pointer) draw_pointer(pointer_x, pointer_y);
        ImGui::Render();
        drawn_ = true;
        return;
    }
    drawn_ = false;
}

void Menu::draw_pointer(float x, float y) {
    // The picture's place in the window: its shown size, centred (as the display places it), in ImGui's units.
    auto* window = static_cast<SDL_Window*>(display_.sdl_window());
    int w = 0, h = 0;
    if (!window || !SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) return;
    float aspect = display_aspect_of(s_, float(w) / float(h));
    if (!(aspect > 0.0f)) aspect = 16.0f / 9.0f;
    // (The frame buffer is a multiple of the picture's area on the window, nx::game::pick_scale: placed as that.)
    const VkExtent2D e = display_.shown_extent(aspect, std::max(picture_area_of(s_, unsigned(w), unsigned(h)).height, 1u));
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float to_ui = vp->Size.x / float(w);
    const float left = (float(w) - float(e.width)) * 0.5f, top = (float(h) - float(e.height)) * 0.5f;
    const ImVec2 at(vp->Pos.x + (left + (x + 1.0f) * 0.5f * float(e.width)) * to_ui,
                    vp->Pos.y + (top + (1.0f - y) * 0.5f * float(e.height)) * to_ui);
    const float r = std::max(6.0f, float(e.height) * 0.012f * to_ui);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddCircleFilled(at, r, IM_COL32(255, 255, 255, 170));
    dl->AddCircle(at, r, IM_COL32(20, 20, 20, 230), 0, 2.0f);
    dl->AddCircleFilled(at, r * 0.3f, IM_COL32(230, 40, 40, 230));
}

void Menu::draw_frame_times() {
    const host::FrameTimes::Summary s = display_.frame_times().summary();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + 8.0f, vp->WorkPos.y + 8.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##frame times", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    if (s.frames == 0) {
        ImGui::TextUnformatted("frame times: waiting for frames");
    } else {
        ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
        ImGui::Text("1%% low %.1f  0.1%% low %.1f", s.low1_fps, s.low01_fps);
        ImGui::Text("worst %.1f ms", s.worst_ms);
        std::array<float, 240> samples;
        const auto recent = display_.frame_times().recent(samples);
        ImGui::PlotLines("##ft", recent.data(), int(recent.size()), 0, nullptr, 0.0f, 50.0f, ImVec2(240.0f, 48.0f));
    }
    ImGui::End();
}

void Menu::draw_hint() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float pad = 12.0f;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + vp->WorkSize.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(SDL_GetTicks() < banner_until_ ? banner_.c_str() : kHint);
    ImGui::End();
}

void Menu::overridden_note(const char* key) {
    if (!overridden(overrides_, key)) return;
    std::string by;
    for (const std::string& said : overrides_.said) by += (by.empty() ? "" : ", ") + said;
    ImGui::SameLine();
    ImGui::TextDisabled("(this run: %s)", by.c_str());
    tooltip("The command line or the environment sets this for this run; the file keeps what the menu sets.");
}

void Menu::draw_menu() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::SetNextWindowBgAlpha(0.88f);
    // close() clears ImGui's focus, and ImGui focuses a window by itself only when it is new or missed a frame:
    // with no frames between visits the window would open unfocused, and a controller or the keyboard can't move in it
    // (ToyCommander issue 11). So it is focused at the first frame of every visit.
    if (std::exchange(focus_next_, false)) ImGui::SetNextWindowFocus();
    ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(game_.pause ? "Captain Toad: Treasure Tracker - settings (the game is paused)"
                                       : "Captain Toad: Treasure Tracker - settings");
    const ImGuiStyle& st = ImGui::GetStyle();
    const float buttons = ImGui::CalcTextSize("Close (Esc)").x + ImGui::CalcTextSize("Quit the game").x +
                          4 * st.FramePadding.x + st.ItemSpacing.x;
    const float available = ImGui::GetContentRegionAvail().x;
    const float offset = available - buttons;
    if (offset >= ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x + st.ItemSpacing.x)
        ImGui::SameLine(ImGui::GetCursorPosX() + offset);
    if (ImGui::Button("Close (Esc)")) close_asked_ = true;  // tick() closes it, once the frame is built
    if (available >= buttons) ImGui::SameLine();
    // Asked first: the button sits beside Close, where a controller's press or a slip of the mouse lands, and quitting
    // loses what the game hasn't saved.
    if (ImGui::Button("Quit the game")) ImGui::OpenPopup("Quit the game?");
    if (ImGui::BeginPopupModal("Quit the game?", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        ImGui::TextUnformatted("Quit Captain Toad: Treasure Tracker? Progress since the game last saved is lost.");
        if (ImGui::Button("Keep playing") || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();  // (the controller's first press keeps playing)
        ImGui::SameLine();
        if (ImGui::Button("Quit")) {
            quit_ = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::Separator();
    if (!writable_) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "The settings file can't be written: changes last until the game closes.");
    const std::vector<std::string> later = restart_needed(started_, effective(s_, overrides_));
    if (!later.empty()) {
        std::string list;
        for (const std::string& l : later) list += (list.empty() ? "" : ", ") + l;
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "From the next start: %s.", list.c_str());
    }
    if (ImGui::BeginTabBar("pages")) {
        if (ImGui::BeginTabItem("Controls")) {
            controls_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Display")) {
            display_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Sound")) {
            sound_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Console")) {
            console_page();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    if (!banner_.empty() && SDL_GetTicks() < banner_until_) ImGui::TextWrapped("%s", banner_.c_str());
    ImGui::End();
}

void Menu::controls_page() {
    ImGui::SeparatorText("Controllers");
    const auto devices = display_.controllers();
    if (devices.empty()) ImGui::TextDisabled("None connected: the keyboard and mouse play.");
    std::string* const chosen[2] = {&s_.controller1, &s_.controller2};
    const auto select_pad = [&](const char* label, int player) {
        std::string& selected = *chosen[player];
        std::string preview = selected.empty() ? "Automatic" : "Saved controller (disconnected)";
        for (const auto& device : devices)
            if (device.key == selected) preview = device.name;
        if (ImGui::BeginCombo(label, preview.c_str())) {
            if (ImGui::Selectable("Automatic", selected.empty())) selected.clear();
            for (const auto& device : devices) {
                const bool taken = *chosen[1 - player] == device.key;
                ImGui::PushID(int(device.id));
                ImGui::BeginDisabled(taken);
                if (ImGui::Selectable(device.name.c_str(), selected == device.key)) selected = device.key;
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    };
    select_pad("Player one controller", 0);
    select_pad("Player two controller", 1);
    if (ImGui::Button("Reset automatic player order")) display_.reset_player_order();
    percent("Stick press threshold", s_.stick_threshold, 5, 95);
    percent("Trigger press threshold", s_.trigger_threshold, 5, 95);
    percent("Rumble strength", s_.rumble_strength, 0, 100);
    ImGui::Checkbox("Motion controls", &s_.motion_controls);
    tooltip("A controller with motion sensors (DualSense, DualShock 4, Switch Pro, Joy-Con) is the Switch's motion sensor. "
            "The Recentre control (below) faces it ahead again.");
    ImGui::Checkbox("Right stick turns the motion sensor (two players)", &s_.stick_motion);
    tooltip("A controller without motion sensors aims with its right stick while the game reads it as one Joy-Con held "
            "sideways, as in the two-player mode.");
    ImGui::Checkbox("Keyboard is player one when there's one controller", &s_.keyboard_player);
    tooltip("The two-player mode with a single controller: the keyboard plays the first player, the controller the second.");

    ImGui::SeparatorText("Touch screen and motion");
    ImGui::TextDisabled("The mouse is the touch screen: its left button touches.");
    ImGui::Checkbox("Right stick pointer", &s_.stick_pointer);
    tooltip("A button switches the right stick to a pointer on the touch screen; another touches while it's on.");
    ImGui::BeginDisabled(!s_.stick_pointer);
    const auto button_choice = [&](const char* label, Control& c, Control other) {
        if (ImGui::BeginCombo(label, control_label(c))) {
            for (unsigned b = 0; b < kControlCount; ++b) {
                if (!is_button(Control(b)) || Control(b) == other) continue;
                if (ImGui::Selectable(control_label(Control(b)), c == Control(b))) c = Control(b);
            }
            ImGui::EndCombo();
        }
    };
    button_choice("Pointer on and off", s_.pointer_toggle, s_.pointer_touch);
    button_choice("Pointer touch", s_.pointer_touch, s_.pointer_toggle);
    percent("Pointer speed", s_.pointer_speed, 10, 300);
    ImGui::EndDisabled();
    ImGui::Checkbox("Mouse turns the motion sensor (right button held)", &s_.mouse_gyro);
    ImGui::BeginDisabled(!s_.mouse_gyro);
    percent("Motion sensitivity", s_.gyro_sensitivity, 5, 100, "%d");
    tooltip("Hundredths of a turn for the mouse moved across the whole picture.");
    ImGui::EndDisabled();
    ImGui::Checkbox("Mouse turns the camera", &s_.mouse_camera);
    ImGui::BeginDisabled(!s_.mouse_camera);
    percent("Camera sensitivity", s_.mouse_sensitivity, 10, 400);
    ImGui::EndDisabled();

    ImGui::SeparatorText("The Switch controller");
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::BeginTable("bindings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn("Pressed by (click one to remove it)", ImGuiTableColumnFlags_WidthStretch, 0.55f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.15f);
        ImGui::TableHeadersRow();
        const std::array<host::FaceLabel, 4> labels = display_.face_labels();
        for (unsigned c = 0; c < kControlCount; ++c) {
            ImGui::PushID(int(c));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(control_label(Control(c)));
            ImGui::TableNextColumn();
            if (capture_ == int(c)) {
                const uint64_t left = capture_until_ > SDL_GetTicks() ? (capture_until_ - SDL_GetTicks() + 999) / 1000 : 0;
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Press a key or a pad button... (Esc: cancel, %u s)",
                                   unsigned(left));
            } else {
                auto& list = s_.controls[c];
                if (list.empty()) ImGui::TextDisabled("unused");
                for (size_t i = 0; i < list.size(); ++i) {
                    ImGui::PushID(int(i));
                    if (i) ImGui::SameLine();
                    if (ImGui::SmallButton(input_label(list[i], labels).c_str())) {
                        list.erase(list.begin() + std::ptrdiff_t(i));
                        note_.clear();
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(capture_ >= 0);
            if (ImGui::SmallButton("Add")) {
                capture_ = int(c);
                capture_until_ = SDL_GetTicks() + kCaptureMs;
                capture_held_ = display_.buttons_for_menu() & ~kMouseBits;
                note_.clear();
                // The mouse and the pad's navigation are the control's to take until it's set.
                io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableGamepad) | ImGuiConfigFlags_NoMouse;
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!note_.empty()) ImGui::TextUnformatted(note_.c_str());
    if (ImGui::Button("Defaults: face buttons by position")) default_controls(s_, false), note_.clear();
    tooltip("The pad's bottom button is the Switch's B and its right one A, where they are on a Switch controller.");
    ImGui::SameLine();
    if (ImGui::Button("Defaults: face buttons by label")) default_controls(s_, true, display_.face_labels()), note_.clear();
    tooltip("The buttons printed A, B, X and Y on the pad used last are the Switch's A, B, X and Y (on a Nintendo "
            "pad, the same as by position).");
    ImGui::TextDisabled("An input on one button moves there from another. The sticks are the Switch's sticks.");
    ImGui::TextDisabled("F1 or Esc (controller: Back + Start): this menu. F3: frame times. F11 or Alt+Enter: full screen.");
}

// The monitors and sound devices, once a visit: for the Display page and the Sound page alike (loaded only on the
// Display page, the Sound page's device list was empty until that page had been opened, and with Original ticked).
void Menu::load_lists() {
    if (lists_loaded_) return;
    monitors_ = display_.monitors();
    sound_devices_ = host::AudioOut::playback_devices();
    lists_loaded_ = true;
}

void Menu::display_page() {
    load_lists();
    bool original = bool(s_.enhanced_display);
    if (ImGui::Checkbox("Original", &original)) set_original_display(s_, original);
    if (original) {
        ImGui::TextWrapped("Resume the game to compare. Display settings that require a restart still apply. Untick Original to restore your settings.");
        return;
    }
    ImGui::Checkbox("Full screen", &s_.fullscreen);
    overridden_note("fullscreen");
    if (ImGui::BeginCombo("Display", s_.monitor.empty() ? "The main one" : s_.monitor.c_str())) {
        if (ImGui::Selectable("The main one", s_.monitor.empty())) s_.monitor.clear(), display_.move_to({});
        for (const std::string& m : monitors_)
            if (ImGui::Selectable(m.c_str(), s_.monitor == m)) s_.monitor = m, display_.move_to(m);
        ImGui::EndCombo();
    }
    static constexpr std::array<const char*, 5> kAspects = {"16:9 (the game's own)", "16:10 (16:9 with bars)", "21:9",
                                                             "32:9", "The window's"};
    choice("Aspect ratio", s_.aspect, kAspects);
    overridden_note("aspect");
    tooltip("Wider than 16:9 shows more of the level at the sides. 21:9 and 32:9 take the display's exact shape when "
            "it is close (3440x1440, 2560x1080).");
    static constexpr std::array<const char*, 2> kHud = {"At the screen's edges", "In the 16:9 middle"};
    ImGui::BeginDisabled(s_.aspect == Aspect::r16_9 || s_.aspect == Aspect::r16_10);
    choice("HUD", s_.hud, kHud);
    ImGui::EndDisabled();
    tooltip("Wider than 16:9: the HUD's sides at the edges of the screen, or all of it in the middle. Never stretched. "
            "Changes at once.");
    {
        int pick = 0;  // auto, then kScales
        for (size_t i = 0; i < std::size(kScales); ++i)
            if (kScales[i] == s_.internal_scale) pick = int(i) + 1;
        std::array<std::string, std::size(kScales) + 1> names;
        names[0] = "Auto (the window's height)";
        // Percent of the picture's size on the display, as the setting is: the sizes from the window's picture (a
        // 2560x1440 one's 100% is 2560x1440, not the 1920x1080 it said), the Switch's own without a window.
        unsigned pw = s_.mode == Mode::handheld ? 1280 : 1920, ph = s_.mode == Mode::handheld ? 720 : 1080;
        if (auto* shown = static_cast<SDL_Window*>(display_.sdl_window()); shown) {
            int sw = 0, sh = 0;
            if (SDL_GetWindowSizeInPixels(shown, &sw, &sh) && sw > 0 && sh > 0) {
                const PictureArea a = picture_area_of(effective(s_, overrides_), unsigned(sw), unsigned(sh));
                if (a.width && a.height) pw = a.width, ph = a.height;
            }
        }
        for (size_t i = 0; i < std::size(kScales); ++i) {
            char text[48];
            const unsigned w = pw, h = ph;
            std::snprintf(text, sizeof text, "%u%% (%ux%u)", kScales[i], w * kScales[i] / 100, h * kScales[i] / 100);
            names[i + 1] = text;
        }
        if (ImGui::BeginCombo("Internal resolution", names[size_t(pick)].c_str())) {
            for (size_t i = 0; i < names.size(); ++i)
                if (ImGui::Selectable(names[i].c_str(), int(i) == pick)) s_.internal_scale = i ? kScales[i - 1] : 0;
            ImGui::EndCombo();
        }
        overridden_note("internal_scale");
        tooltip("The game's resolution, in percent of the picture's size on the display (100%: the display's own; "
                "auto is 100%). With integer scaling, a whole multiple of it, so the picture shrinks to the display by "
                "whole pixels. Higher is sharper and needs a faster GPU.");
        // What the frame buffer will be: the picture's size on the window times the factor, limited by the effect
        // textures' memory at the widest shapes (nx::game::pick_scale, as the engine picks it at the start).
        int iw = 0, ih = 0;
        auto* window = static_cast<SDL_Window*>(display_.sdl_window());
        const bool sized = window && SDL_GetWindowSizeInPixels(window, &iw, &ih) && iw > 0 && ih > 0;
        const Settings e = effective(s_, overrides_);
        if (sized) {
            const PictureArea a = picture_area_of(e, unsigned(iw), unsigned(ih));
            const float aspect = float(a.width) / float(a.height);
            const bool whole = e.scaling == host::Scaling::integer;
            const nx::game::ScalePick k = nx::game::pick_scale(aspect, a.height, internal_factor_of(e), whole,
                                                               nx::game::kMaxTexturePool,
                                                               display_.gpu().properties.limits.maxImageDimension2D);
            const nx::game::DisplayPlan p = nx::game::plan_display(aspect, k.scale);
            ImGui::Text("x%.*f of the picture's %ux%u: %ux%u", whole ? 0 : 2, double(k.factor), a.width, a.height,
                        p.width, p.height);
            if (k.limited)
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f),
                                   "Limited from x%.*f: the game's effect textures need more memory than there is.",
                                   whole ? 0 : 2, double(k.asked));
        }
    }
    percent("Field of view", s_.field_of_view, 70, 130);
    {
        static constexpr unsigned kShadow[] = {100, 200, 400};
        static constexpr std::array<const char*, 3> kShadowNames = {"The game's own", "Double", "Quadruple"};
        int pick = 0;
        for (int i = 0; i < 3; ++i)
            if (kShadow[i] == s_.shadow_resolution) pick = i;
        if (ImGui::Combo("Shadow resolution", &pick, kShadowNames.data(), 3)) s_.shadow_resolution = kShadow[pick];
        tooltip("The shadow maps' size, from the game's own: sharper shadow edges, a little more GPU work.");
    }
    static constexpr std::array<const char*, 6> kCaps = {"30", "60 (the game's own)", "120", "144", "240", "Unlocked"};
    choice("Frame rate", s_.frame_rate, kCaps);
    overridden_note("frame_rate");
    ImGui::BeginDisabled(frame_rate_of(s_) <= 60);
    ImGui::Checkbox("Interpolate between the game's frames", &s_.interpolate);
    ImGui::EndDisabled();
    overridden_note("interpolate");
    tooltip("The game plays at its own 60 steps a second; faster frame rates draw the cameras between them.");
    static constexpr std::array<const char*, 3> kScaling = {"Integer (sharpest)", "Fit", "Stretch"};
    choice("Scaling", s_.scaling, kScaling);
    ImGui::Checkbox("Smooth", &s_.smooth);
    ImGui::SameLine();
    ImGui::Checkbox("Area downscaling", &s_.area_downscale);
    tooltip("A picture drawn larger than the window is shrunk by averaging (off: bilinear).");
    static constexpr std::array<const char*, 5> kFsr3 = {"Off", "Native AA", "Quality", "Balanced", "Performance"};
    ImGui::BeginDisabled(!display_.gpu().fsr3_storage_images);
    choice("FSR 3", s_.fsr3_mode, kFsr3);
    tooltip("Temporal anti-aliasing or upscaling. Takes effect on restart.");
    ImGui::BeginDisabled(s_.fsr3_mode == Fsr3Mode::off);
    ImGui::Checkbox("FSR 3 frame generation", &s_.fsr3_frame_generation);
    tooltip("Set the frame cap to half the display refresh rate, such as 30 FPS on a 60 Hz display. Takes effect on restart.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    const bool use_fsr3 = s_.fsr3_mode != Fsr3Mode::off && display_.gpu().fsr3_storage_images;
    // One anti-aliasing at most: a single choice.
    static constexpr std::array<const char*, 3> kAntiAliasing = {"Off", "FXAA (cheap)", "SMAA 1x"};
    ImGui::BeginDisabled(use_fsr3);
    choice("Anti-aliasing", s_.anti_aliasing, kAntiAliasing);
    ImGui::SameLine();
    ImGui::BeginDisabled(s_.anti_aliasing == AntiAliasing::off);
    ImGui::Checkbox("Over the HUD too", &s_.aa_ui);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    {
        static constexpr unsigned kLevels[] = {0, 2, 4, 8, 16};
        static constexpr std::array<const char*, 5> kNames = {"The game's own", "2x", "4x", "8x", "16x"};
        int pick = 0;
        for (int i = 0; i < 5; ++i)
            if (kLevels[i] == s_.anisotropic_filtering) pick = i;
        if (ImGui::Combo("Anisotropic filtering", &pick, kNames.data(), 5)) s_.anisotropic_filtering = kLevels[pick];
    }
    ImGui::BeginDisabled(use_fsr3 || !display_.fsr_available());
    ImGui::Checkbox("FSR 1", &s_.fsr);
    ImGui::EndDisabled();
    ImGui::BeginDisabled(use_fsr3 || !s_.fsr);
    percent("FSR sharpness", s_.sharpness, 0, 100);
    ImGui::EndDisabled();
    ImGui::Checkbox("Vsync", &s_.vsync);
    ImGui::SameLine();
    ImGui::BeginDisabled(!s_.vsync);
    ImGui::Checkbox("Low latency", &s_.low_latency);
    ImGui::EndDisabled();
    ImGui::Checkbox("Match the refresh to 60 Hz (full screen)", &s_.match_refresh);
    ImGui::Checkbox("Variable refresh (G-Sync, FreeSync, VRR)", &s_.variable_refresh);
    const std::vector<std::string>& gpus = display_.gpu().usable;
    if (ImGui::BeginCombo("Graphics device", s_.gpu.empty() ? "The best one" : s_.gpu.c_str())) {
        if (ImGui::Selectable("The best one", s_.gpu.empty())) s_.gpu.clear();
        for (const std::string& g : gpus)
            if (ImGui::Selectable(g.c_str(), s_.gpu == g)) s_.gpu = g;
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("Now: %s", display_.device_name().c_str());
    ImGui::Checkbox("Frame times (F3)", &s_.performance_overlay);
}

void Menu::sound_page() {
    load_lists();
    percent("Volume", s_.volume, 0, 100);
    overridden_note("volume");
    ImGui::Checkbox("Mute when another window has the focus", &s_.mute_unfocused);
    static constexpr std::array<const char*, 2> kChannels = {"Stereo", "5.1 surround"};
    choice("Speakers", s_.channels, kChannels);
    overridden_note("channels");
    if (ImGui::BeginCombo("Sound device", s_.sound_device.empty() ? "The system's default" : s_.sound_device.c_str())) {
        if (ImGui::Selectable("The system's default", s_.sound_device.empty())) s_.sound_device.clear();
        for (const std::string& name : sound_devices_)
            if (ImGui::Selectable(name.c_str(), s_.sound_device == name)) s_.sound_device = name;
        ImGui::EndCombo();
    }
    int latency = int(s_.sound_latency_ms);
    if (ImGui::SliderInt("Sound latency", &latency, int(host::AudioOut::kLeastLatencyMs), int(host::AudioOut::kMostLatencyMs),
                         "%d ms", ImGuiSliderFlags_AlwaysClamp))
        s_.sound_latency_ms = unsigned(latency);
    tooltip("Sound queued ahead of the device: less is closer to the picture; too little for the PC, gaps.");
}

void Menu::console_page() {
    int mode = int(s_.mode);
    ImGui::RadioButton("Docked", &mode, int(Mode::docked));
    tooltip("A 1920x1080 picture (or the internal resolution's) and a Pro Controller: the game aims with the motion sensor.");
    ImGui::SameLine();
    ImGui::RadioButton("Handheld", &mode, int(Mode::handheld));
    tooltip("1280x720 and the touch screen: the mouse touches it. A change while playing docks or undocks the console, "
            "as on a Switch.");
    s_.mode = Mode(mode);
    overridden_note("mode");
    const char* shown = s_.language.c_str();
    for (const Language& l : kLanguages)
        if (s_.language == l.code) shown = l.name;
    if (ImGui::BeginCombo("Language", shown)) {
        for (const Language& l : kLanguages)
            if (ImGui::Selectable(l.name, s_.language == l.code)) s_.language = l.code;
        ImGui::EndCombo();
    }
    overridden_note("language");
    tooltip("The console's language, and the region that goes with it. From the next start.");
}

}  // namespace nx::settings
