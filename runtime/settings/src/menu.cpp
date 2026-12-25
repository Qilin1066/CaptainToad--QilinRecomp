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
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "nx/game/view.h"
#include "nx/hid/hid.hpp"
#include "nx/settings/apply.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/screen_dark.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"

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

// The question opened as `title`: true once the player says yes. "Keep mine" has the focus; Esc is the same.
bool confirmed(const char* title, const char* question) {
    bool yes = false;
    if (!ImGui::BeginPopupModal(title, nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove))
        return false;
    ImGui::TextUnformatted(question);
    if (ImGui::Button("Keep mine") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    if (ImGui::Button("Back to the defaults")) {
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
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (!window) return;
    host::watch_screen_dark();
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the settings file is the only file
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    follow_scale();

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
#if defined(__ANDROID__)
    // The phone's Back opens and closes the menu, as Esc does (it left the game, and the progress with it).
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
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
    if (!game_.pause || open_ || opening_) return;
    if (lost && s_.pause_on_disconnect) {
        toggle();
        notify("Paused: a controller was disconnected.");
    } else if (woke && s_.pause_asleep) {
        toggle();
        notify("Paused: the computer was asleep.");
    } else if (dark && s_.pause_asleep) {
        toggle();
        notify("Paused: the screen was turned off.");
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
            std::fprintf(stderr, "the settings can't be saved to %s\n", where.c_str());
            notify("Settings couldn't be saved to " + where + ". Reopen and close settings to retry.");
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
    if (s_ == last_edit_) return;
    last_edit_ = s_;
    const Settings now = effective(s_, overrides_);
    if (now == last_applied_) return;
    bool controls = false;
    for (unsigned c = 0; c < kControlCount; ++c) controls = controls || now.controls[c] != last_applied_.controls[c];
    controls_changed_ = controls_changed_ || controls;
    // Full screen is pushed to the window only when the setting itself changed: the window's own state (F11 with
    // --fullscreen or --windowed given, which the setting doesn't follow) isn't undone by another change.
    Settings applied = now;
    if (now.fullscreen == last_applied_.fullscreen) applied.fullscreen = display_.fullscreen();
    if (now.monitor != last_applied_.monitor) display_.move_to(now.monitor);
    last_applied_ = now;
    restart_notice_.clear();
    for (const auto& reason : restart_needed(started_, now)) {
        if (!restart_notice_.empty()) restart_notice_ += ", ";
        restart_notice_ += reason;
    }
    apply_settings(applied, Apply::change);
}

bool Menu::handle(const void* event) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(event);
    if (!ok_) return false;
    if (e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED)
        monitors_loaded_ = false;
    if ((e.type == SDL_EVENT_AUDIO_DEVICE_ADDED || e.type == SDL_EVENT_AUDIO_DEVICE_REMOVED) && !e.adevice.recording)
        sound_devices_loaded_ = false;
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
                                             display_.focused() && capture_ < 0 && !wait_release_, SDL_GetTicks());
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
            if (e.key.scancode == SDL_SCANCODE_ESCAPE || e.key.key == SDLK_AC_BACK) {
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
            if (!e.key.repeat && (e.key.key == SDLK_F1 || e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK)) {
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
    opening_deadline_ = SDL_GetTicks() + 250;
    if (game_.pause) game_.pause(true);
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
    release_button_ = 0;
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
    const Control previous = assign_control_input(s_, Control(capture_), b);
    if (previous != kControlCount)
        note_ = input_label(b, display_.face_labels()) + " moved here from " + control_label(previous) + ".";
    capture_ = -1;
    release_button_ = b.kind == Binding::kPad ? b.pad : 0;
    wait_release_ = true;
    apply_if_changed();
}

void Menu::follow_scale() {
    const float dpi = window_dpi(static_cast<SDL_Window*>(display_.sdl_window()));
    const unsigned zoom = std::clamp(s_.menu_scale, kMenuScaleMin, kMenuScaleMax);
    if (dpi == dpi_ && zoom == scaled_for_) return;
    dpi_ = dpi;
    scaled_for_ = zoom;
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.FontScaleMain = 1.25f * float(zoom) / 100.0f;
    style.FontScaleDpi = dpi;
    style.ScaleAllSizes(style.FontScaleMain * dpi);
    ImGui::GetStyle() = style;
}

void Menu::tick() {
    if (!ok_) return;
    poll_settings_write(false);
    poll_save_file();
    pause_for_interruptions();
    if (save_action_.valid() && save_action_.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
        finish_import();
    // The window's full screen (F11, Alt+Enter, the window manager) is the setting's.
    if (display_.take_fullscreen_changed() && !overridden(overrides_, "fullscreen") &&
        s_.fullscreen != display_.fullscreen()) {  // (the start's own switch to full screen rewrites nothing)
        s_.fullscreen = display_.fullscreen();
        last_applied_.fullscreen = s_.fullscreen;  // (already so: not applied again)
        save();
    }
    if (opening_ && (!game_.parked || game_.parked() || SDL_GetTicks() >= opening_deadline_)) {
        opening_ = false, open_ = true, hint_ = false;
        focus_next_ = true;  // (see draw: the window is focused at each visit's first frame)
        monitors_loaded_ = sound_devices_loaded_ = false;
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
    if (open_) {
        follow_scale();
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        if (!display_.focused())
            ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        ImGui::NewFrame();
        draw_menu();
        ImGui::Render();
        drawn_ = true;
        apply_if_changed();  // shown at once, under the menu
        if (close_asked_ && !quit_) {
            close_asked_ = false;
            close();
        }
        return;
    }
    if (hint_ && SDL_GetTicks() >= hint_until_) hint_ = false;
    const bool banner = SDL_GetTicks() < banner_until_;
    float pointer_x = 0, pointer_y = 0;
    const bool pointer = nx::hid::stick_pointer(pointer_x, pointer_y);
    if (hint_ || banner || s_.performance_overlay || pointer) {
        follow_scale();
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
    const VkRect2D picture = display_.presented_picture_rect();
    if (!picture.extent.width || !picture.extent.height) return;
    auto* window = static_cast<SDL_Window*>(display_.sdl_window());
    int w = 0, h = 0;
    if (!window || !SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sx = vp->Size.x / float(w), sy = vp->Size.y / float(h);
    const ImVec2 at(vp->Pos.x + (float(picture.offset.x) + (x + 1.0f) * 0.5f * float(picture.extent.width)) * sx,
                    vp->Pos.y + (float(picture.offset.y) + (1.0f - y) * 0.5f * float(picture.extent.height)) * sy);
    const float r = std::max(6.0f, float(picture.extent.height) * 0.012f * sy);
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
        ImGui::TextUnformatted("frame times: waiting for frames");
    } else {
        ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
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
    const float pad = 12.0f * dpi_ * float(scaled_for_) / 100.0f;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + vp->WorkSize.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    const float available = std::max(1.0f, vp->WorkSize.x - 2.0f * (pad + ImGui::GetStyle().WindowPadding.x));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + available);
    ImGui::TextUnformatted(SDL_GetTicks() < banner_until_ ? banner_.c_str() : kHint);
    ImGui::PopTextWrapPos();
    ImGui::End();
}

void Menu::overridden_note(const char* key) {
    if (!overridden(overrides_, key)) return;
    ImGui::SameLine();
    if (const auto* source = override_source(overrides_, key)) ImGui::TextDisabled("(this run: %s)", source->c_str());
    else ImGui::TextDisabled("(set for this run)");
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
    ImGui::PushTextWrapPos(0.0f);
    const bool paused = game_.parked && game_.parked();
    ImGui::TextUnformatted(paused ? "Captain Toad: Treasure Tracker - settings (the game is paused)"
                                 : "Captain Toad: Treasure Tracker - settings");
    ImGui::PopTextWrapPos();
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
        const float text_width = std::max(1.0f, vp->WorkSize.x - st.WindowPadding.x * 2.0f);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::min(text_width, ImGui::GetFontSize() * 28.0f));
        ImGui::TextUnformatted("Quit Captain Toad: Treasure Tracker? Progress since the game last saved is lost.");
        ImGui::PopTextWrapPos();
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
    ImGui::PushTextWrapPos(0.0f);
    if (!writable_) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "The settings file can't be written: changes last until the game closes.");
    if (!restart_notice_.empty()) ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "From the next start: %s.", restart_notice_.c_str());
    ImGui::PopTextWrapPos();
    if (ImGui::BeginTabBar("pages", ImGuiTabBarFlags_FittingPolicyScroll)) {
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
    for (const std::string& name : display_.refused_pads())
        ImGui::TextWrapped("%s: connected, but this account may not read it. Install the steam-devices package (or its udev "
                           "rules), then connect it again.", name.c_str());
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
    percent("Stick dead zone", s_.stick_deadzone, 0, 95);
    tooltip("Increase this if a stick moves the game while centred. This applies to movement, camera and pointer.");
    ImGui::Checkbox("Circular stick response", &s_.circular_sticks);
    tooltip("Measure the dead zone from the centre. Diagonal stick travel stays within a circle when using a controller or keys.");
    percent("Stick response curve", s_.stick_curve, 50, 300);
    tooltip("100% is linear. Lower values increase the response near the centre. Higher values give finer control.");
    ImGui::Checkbox("Swap left and right stick movement", &s_.swap_sticks);
    tooltip("Swap the analogue directions on controllers that have two sticks. Stick buttons stay assigned as shown below.");
    percent("Rumble strength", s_.rumble_strength, 0, 100);
    ImGui::SameLine();
    ImGui::BeginDisabled(devices.empty() || !s_.rumble_strength);
    if (ImGui::Button("Try it")) try_rumble(s_.rumble_strength);
    ImGui::EndDisabled();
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

    ImGui::SeparatorText("Camera");
    percent("Camera stick sensitivity", s_.camera_stick_sensitivity, 25, 200);
    ImGui::Checkbox("Invert horizontal camera", &s_.invert_camera_x);
    ImGui::Checkbox("Invert vertical camera", &s_.invert_camera_y);
    ImGui::Checkbox("Mouse turns the camera", &s_.mouse_camera);
    ImGui::BeginDisabled(!s_.mouse_camera);
    ImGui::Checkbox("Hold the middle mouse button to turn", &s_.mouse_camera_hold_middle);
    percent("Mouse camera sensitivity", s_.mouse_sensitivity, 10, 400);
    ImGui::EndDisabled();

    ImGui::SeparatorText("The Switch controller");
    ImGuiIO& io = ImGui::GetIO();
    const auto* alternate = overrides_.bindings.get();
    if (const auto* source = override_source(overrides_, "bindings"))
        ImGui::TextWrapped("Bindings for this run come from %s.", source->c_str());
    const bool capturing = capture_ >= 0;
    ImGui::BeginDisabled(capturing);
    if (!capturing && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_F)) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("Filter##binding-filter", "Button, key, or pad input", binding_filter_.data(),
                             binding_filter_.size(), ImGuiInputTextFlags_EscapeClearsAll);
    ImGui::Checkbox("Unbound controls only", &unbound_only_);
    if (binding_filter_[0] || unbound_only_) {
        ImGui::SameLine();
        if (ImGui::Button("Clear filters")) {
            binding_filter_.fill(0);
            unbound_only_ = false;
        }
    }
    ImGui::EndDisabled();
    const std::string_view query(binding_filter_.data());
    const std::array<host::FaceLabel, 4> labels = display_.face_labels();
    unsigned visible = 0;
    if (ImGui::BeginTable("bindings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn("Pressed by (click one to remove it)", ImGuiTableColumnFlags_WidthStretch, 0.55f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.15f);
        ImGui::TableHeadersRow();
        for (unsigned c = 0; c < kControlCount; ++c) {
            const auto& list = alternate ? alternate->controls[c] : s_.controls[c];
            const auto control = Control(c);
            if (capture_ != int(c)) {
                if (unbound_only_ && !list.empty()) continue;
                if (!query.empty()) {
                    std::string searchable = std::string(control_label(control)) + ' ' + control_name(control);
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
            ImGui::TextUnformatted(control_label(control));
            ImGui::TableNextColumn();
            if (capture_ == int(c)) {
                const uint64_t left = capture_until_ > SDL_GetTicks() ? (capture_until_ - SDL_GetTicks() + 999) / 1000 : 0;
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Press a key or a pad button... (Esc: cancel, %u s)",
                                   unsigned(left));
            } else {
                ImGui::BeginDisabled(alternate != nullptr || capture_ >= 0);
                if (list.empty()) ImGui::TextDisabled("unused");
                for (size_t i = 0; i < list.size(); ++i) {
                    ImGui::PushID(int(i));
                    const std::string label = input_label(list[i], labels);
                    if (i) {
                        const ImGuiStyle& style = ImGui::GetStyle();
                        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
                        const float width = ImGui::CalcTextSize(label.c_str(), nullptr, true).x + 2 * style.FramePadding.x;
                        if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
                    }
                    if (ImGui::SmallButton(label.c_str())) {
                        auto& saved = s_.controls[c];
                        saved.erase(saved.begin() + std::ptrdiff_t(i));
                        note_.clear();
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
                ImGui::EndDisabled();
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(alternate != nullptr || capture_ >= 0);
            if (ImGui::SmallButton("Add")) {
                capture_ = int(c);
                capture_until_ = SDL_GetTicks() + kCaptureMs;
                capture_held_ = display_.buttons_for_menu() & ~kMouseBits;
                note_.clear();
                // The mouse and the pad's navigation are the control's to take until it's set.
                io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableGamepad) | ImGuiConfigFlags_NoMouse;
            }
            const ImGuiStyle& style = ImGui::GetStyle();
            const float two_buttons = ImGui::GetItemRectSize().x + style.ItemSpacing.x +
                                      ImGui::CalcTextSize("Reset").x + 2 * style.FramePadding.x;
            if (two_buttons <= ImGui::GetContentRegionAvail().x) ImGui::SameLine();
            if (ImGui::SmallButton("Reset")) {
                const unsigned moved = restore_control_defaults(s_, control);
                note_ = std::string(control_label(control)) + " restored to its defaults.";
                if (moved) note_ += " Reassigned " + std::to_string(moved) + (moved == 1 ? " input." : " inputs.");
            }
            tooltip("Restore this control's positional defaults. Inputs assigned elsewhere move back to this control.");
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!visible && (!query.empty() || unbound_only_)) ImGui::TextDisabled("No controls match.");
    if (!note_.empty()) ImGui::TextUnformatted(note_.c_str());
    ImGui::BeginDisabled(alternate != nullptr || capture_ >= 0);
    // Asked first: one press put every binding back, with no way to undo it.
    if (ImGui::Button("Defaults: face buttons by position")) defaults_by_label_ = false, ImGui::OpenPopup("Back to the defaults?");
    tooltip("The pad's bottom button is the Switch's B and its right one A, where they are on a Switch controller.");
    ImGui::SameLine();
    if (ImGui::Button("Defaults: face buttons by label")) defaults_by_label_ = true, ImGui::OpenPopup("Back to the defaults?");
    tooltip("The buttons printed A, B, X and Y on the pad used last are the Switch's A, B, X and Y (on a Nintendo "
            "pad, the same as by position).");
    ImGui::EndDisabled();
    if (confirmed("Back to the defaults?", "Put every button back to its default inputs? The ones you set are lost.")) {
        if (defaults_by_label_) default_controls(s_, true, display_.face_labels());
        else default_controls(s_, false);
        note_.clear();
    }
    ImGui::TextDisabled("An input on one button moves there from another. The sticks are the Switch's sticks.");
    ImGui::TextDisabled("F1 or Esc (controller: Back + Start): this menu. F3: frame times. F9 or F12: save a "
                        "picture. F11 or Alt+Enter: full screen.");
}

void Menu::display_page() {
    bool original = bool(s_.enhanced_display);
    if (ImGui::Checkbox("Original", &original)) set_original_display(s_, original);
    if (original) {
        ImGui::TextWrapped("Resume the game to compare. Display settings that require a restart still apply. Untick Original to restore your settings.");
        return;
    }
    ImGui::Checkbox("Full screen", &s_.fullscreen);
    overridden_note("fullscreen");
    ImGui::BeginDisabled(!game_.pause);
    ImGui::Checkbox("Pause when the game window loses focus", &s_.pause_unfocused);
    ImGui::EndDisabled();
    overridden_note("pause_unfocused");
    ImGui::BeginDisabled(!game_.pause);
    ImGui::Checkbox("Pause when a controller is disconnected", &s_.pause_on_disconnect);
    ImGui::Checkbox("Pause after the computer slept or its screen went dark", &s_.pause_asleep);
    ImGui::EndDisabled();
    if (ImGui::BeginCombo("Display", s_.monitor.empty() ? "The main one" : s_.monitor.c_str())) {
        if (!monitors_loaded_) {
            monitors_ = display_.monitors();
            monitors_loaded_ = true;
        }
        if (ImGui::Selectable("The main one", s_.monitor.empty())) s_.monitor.clear();
        for (const std::string& m : monitors_)
            if (ImGui::Selectable(m.c_str(), s_.monitor == m)) s_.monitor = m;
        ImGui::EndCombo();
    }
    overridden_note("monitor");
    if (const auto& note = display_.mode_note(); !note.empty()) ImGui::TextWrapped("%s", note.c_str());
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
    char distance_label[24];
    std::snprintf(distance_label, sizeof distance_label, s_.draw_distance == 1 ? "Original (1x)" : "%ux", s_.draw_distance);
    if (ImGui::BeginCombo("Draw distance", distance_label)) {
        for (const unsigned distance : {1u, 2u, 4u, 8u, 16u}) {
            std::snprintf(distance_label, sizeof distance_label, distance == 1 ? "Original (1x)" : "%ux", distance);
            if (ImGui::Selectable(distance_label, s_.draw_distance == distance)) s_.draw_distance = distance;
        }
        ImGui::EndCombo();
    }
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
    static constexpr std::array<const char*, 2> kLooks = {"Plain", "CRT television"};
    choice("Look", s_.look, kLooks);
    if (s_.look == host::Look::crt) {
        percent("Scanlines", s_.scanlines, 0, 100);
        percent("Phosphor stripes", s_.mask, 0, 100);
        tooltip("The lines show best in a window or on a screen 1080 pixels high or more.");
    }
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
    overridden_note("vsync");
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
    if (const std::string& why = display_.gpu().preferred_why; !why.empty())
        ImGui::TextWrapped("The one chosen at the start %s.", why.c_str());
    overridden_note("gpu");
    percent("Menu and overlay size", s_.menu_scale, kMenuScaleMin, kMenuScaleMax);
    ImGui::Checkbox("Frame times (F3)", &s_.performance_overlay);
    ImGui::Separator();
    if (ImGui::Button("Picture back to the defaults")) ImGui::OpenPopup("Picture back to the defaults?");
    tooltip("The window, full screen, the display and the graphics device stay as they are.");
    if (confirmed("Picture back to the defaults?", "Put the picture's settings on this page back to their defaults? Some take effect at the "
                                                   "next start."))
        default_picture(s_);
}

void Menu::sound_page() {
    percent("Volume", s_.volume, 0, 100);
    overridden_note("volume");
    ImGui::Checkbox("Mute when another window has the focus", &s_.mute_unfocused);
    static constexpr std::array<const char*, 2> kChannels = {"Stereo", "5.1 surround"};
    choice("Speakers", s_.channels, kChannels);
    overridden_note("channels");
    if (ImGui::BeginCombo("Sound device", s_.sound_device.empty() ? "The system's default" : s_.sound_device.c_str())) {
        if (!sound_devices_loaded_ && SDL_GetTicks() >= sound_devices_next_load_) {
            sound_devices_ = host::AudioOut::playback_devices();
            sound_devices_loaded_ = true;
            // Starting the audio subsystem can emit device events of its own.
            sound_devices_next_load_ = SDL_GetTicks() + 500;
        }
        if (ImGui::Selectable("The system's default", s_.sound_device.empty())) s_.sound_device.clear();
        for (const std::string& name : sound_devices_)
            if (ImGui::Selectable(name.c_str(), s_.sound_device == name)) s_.sound_device = name;
        ImGui::EndCombo();
    }
    overridden_note("sound_device");
    int latency = int(s_.sound_latency_ms);
    if (ImGui::SliderInt("Sound latency", &latency, int(host::AudioOut::kLeastLatencyMs), int(host::AudioOut::kMostLatencyMs),
                         "%d ms", ImGuiSliderFlags_AlwaysClamp))
        s_.sound_latency_ms = unsigned(latency);
    tooltip("Sound queued ahead of the device: less is closer to the picture; too little for the PC, gaps.");
    overridden_note("sound_latency");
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

void Menu::help_section() {
    ImGui::SeparatorText("Help");
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
    if (ImGui::Button("Open the data folder")) {  // (saves, screenshots, the settings and the log are all in it)
        std::string url = "file://";
        const std::u8string generic = folder_.generic_u8string();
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
        help_note_ = SDL_OpenURL(url.c_str()) ? "" : "The system couldn't open the folder. It is " + qilin::utf8_path(folder_);
    }
    ImGui::SameLine();
#endif
    if (ImGui::Button("Save a screenshot")) display_.request_screenshot();  // (F12's: the game's picture, without the menu)
    ImGui::SameLine();
    if (ImGui::Button("Copy details for a report"))
        help_note_ = SDL_SetClipboardText(report_details().c_str()) ? "Copied: paste it into your report."
                                                                     : "The system refused the copy.";
    tooltip("The game's version, the system, the graphics card and the settings you changed.");
    if (!help_note_.empty()) ImGui::TextWrapped("%s", help_note_.c_str());
}

void Menu::save_import() {
    using namespace std::chrono_literals;
    ImGui::SeparatorText("Save data");
    const auto scan = [&] {
        save_choices_.clear();
        save_choice_ = 0;
        save_notice_.clear();
        try {
            save_search_ = std::async(std::launch::async, [data = folder_] {
                SaveSearch search;
                search.choices = save::find_emulator_saves(save::Environment::current());
                std::error_code error;
                auto backups = save::find_save_backups(data, error);
                std::ranges::move(backups, std::back_inserter(search.choices));
                if (error) search.problem = "Could not list local backups. " + error.message();
                return search;
            });
        } catch (const std::exception& e) {
            save_notice_ = e.what();
        }
    };
    if (ImGui::Button("Import save")) {
        if (!save_search_.valid() && !save_action_.valid()) scan();
        if (!save_action_.valid()) save_queue_ = save::import_queue(folder_);
        ImGui::OpenPopup("Import a save");
    }
    if (!ImGui::BeginPopupModal("Import a save", nullptr, ImGuiWindowFlags_AlwaysAutoResize |
                                                          ImGuiWindowFlags_NoSavedSettings)) return;
    if (save_search_.valid() && save_search_.wait_for(0ms) == std::future_status::ready) {
        try {
            auto search = save_search_.get();
            save_choices_ = std::move(search.choices);
            if (!search.problem.empty()) save_notice_ = std::move(search.problem);
            const auto choice = std::find_if(save_choices_.begin(), save_choices_.end(),
                                             [](const save::Found& found) { return found.valid; });
            if (choice != save_choices_.end()) save_choice_ = static_cast<size_t>(choice - save_choices_.begin());
        } catch (const std::exception& e) {
            save_notice_ = e.what();
        }
    }
    ImGui::TextWrapped("The selected save will replace the current save next time you start the game. "
                       "The game backs up your current save first.");
    if (save_queue_ == save::ImportQueue::ready) ImGui::TextUnformatted("A save import is queued.");
    if (save_queue_ == save::ImportQueue::incomplete) ImGui::TextWrapped("The queued import is incomplete. Clear the queue to try again.");
    if (save_action_.valid()) ImGui::TextUnformatted("Updating the save import queue…");
    else if (save_file_dialog_.valid()) ImGui::TextUnformatted("Waiting for a save file…");
    else if (save_search_.valid()) ImGui::TextUnformatted("Searching emulator folders and local backups…");
    else if (save_choices_.empty() && save_notice_.empty()) ImGui::TextUnformatted("No emulator saves or local backups found.");

    ImGui::BeginDisabled(save_action_.valid() || save_file_dialog_.valid());
    if (ImGui::Button("Choose save file")) choose_save_file();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(save_search_.valid() || save_action_.valid() || save_file_dialog_.valid());
    if (!save_choices_.empty()) {
        if (ImGui::BeginCombo("Save", save_choices_[save_choice_].label().c_str())) {
            for (size_t i = 0; i < save_choices_.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(save_choices_[i].label().c_str(), i == save_choice_)) save_choice_ = i;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        const save::Found& chosen = save_choices_[save_choice_];
        ImGui::TextWrapped("%s", qilin::utf8_path(chosen.folder).c_str());
        if (!chosen.valid) ImGui::TextUnformatted("This save is damaged. Choose another save.");
        ImGui::BeginDisabled(!chosen.valid);
        if (ImGui::Button("Import on next start")) {
            try {
                save_action_ = std::async(std::launch::async, [from = chosen, folder = folder_] {
                    return save::stage_import(from, folder);
                });
                save_notice_.clear();
            } catch (const std::exception& e) {
                save_notice_ = e.what();
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    ImGui::BeginDisabled(save_action_.valid());
    if (ImGui::Button("Refresh saves")) scan();
    if (save_queue_ != save::ImportQueue::empty) {
        ImGui::SameLine();
        if (ImGui::Button(save_queue_ == save::ImportQueue::ready ? "Cancel queued import" : "Clear incomplete import")) {
            try {
                save_action_ = std::async(std::launch::async, [folder = folder_] {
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
    if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void Menu::choose_save_file() {
    static constexpr SDL_DialogFileFilter filters[] = {{"Save files", "bin"}, {"All files", "*"}};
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
            save_action_ = std::async(std::launch::async, [file = std::move(path), data = folder_] {
                return queue_selected_save(file, data);
            });
        }
    } catch (const std::exception& error) {
        save_notice_ = error.what();
        if (!save_notice_.empty()) notify(save_notice_);
    }
}

void Menu::finish_import() {
    try {
        save_notice_ = save_action_.get().message;
    } catch (const std::exception& e) {
        save_notice_ = e.what();
    }
    save_queue_ = save::import_queue(folder_);
    if (!save_notice_.empty()) {
        std::fprintf(stderr, "save import: %s\n", save_notice_.c_str());
        notify(save_notice_);
    }
}

}  // namespace nx::settings
