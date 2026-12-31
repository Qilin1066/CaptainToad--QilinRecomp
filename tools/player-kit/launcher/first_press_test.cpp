// first_press.hpp with ImGui and its SDL backend as main.cpp has them: SDL's own key events and a made-up controller,
// on SDL's dummy video driver (no window opens).
#include <SDL3/SDL.h>

#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "first_press.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) std::fprintf(stderr, "FAILED: %s\n", what), ++failures;
}

struct Launcher {
    SDL_Window* window = SDL_CreateWindow("first press", 640, 480, 0);
    qilin::launcher::FirstPress first;
    std::uint64_t now = 1000;
    bool focus = true;
    int played = 0, other = 0;

    Launcher() {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGui_ImplSDL3_InitForOther(window);
        first.came(now);
    }
    ~Launcher() {
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) t->SetTexID(ImTextureID_Invalid), t->SetStatus(ImTextureStatus_Destroyed);
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        SDL_DestroyWindow(window);
    }
    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;

    void send(const SDL_Event& e) {
        if (first.passes(e)) ImGui_ImplSDL3_ProcessEvent(&e);
    }
    void frames(int count) {
        for (; count; --count, now += 16) {
            SDL_Event e;
            while (SDL_PollEvent(&e)) send(e);
            ImGui_ImplSDL3_NewFrame();
            first.frame(now, true);
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ImVec2(640, 480));
            ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration);
            if (ImGui::Button("Other")) ++other;
            if (focus) ImGui::SetKeyboardFocusHere(), focus = false;
            if (ImGui::Button("Play")) ++played;
            ImGui::End();
            ImGui::Render();
            for (ImTextureData* t : ImGui::GetPlatformIO().Textures)
                if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates)
                    t->SetTexID(ImTextureID(1)), t->SetStatus(ImTextureStatus_OK);
        }
    }
    void key(SDL_Scancode code, SDL_Keycode name, bool down, bool repeat = false) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.windowID = SDL_GetWindowID(window), e.key.scancode = code, e.key.key = name;
        e.key.down = down, e.key.repeat = repeat;
        send(e);
    }
    void enter(bool down, bool repeat = false) { key(SDL_SCANCODE_RETURN, SDLK_RETURN, down, repeat); }
    void click_beside() {
        SDL_Event e{};
        e.type = SDL_EVENT_MOUSE_MOTION, e.motion.windowID = SDL_GetWindowID(window), e.motion.x = 500, e.motion.y = 400;
        send(e), frames(2);
        for (const bool down : {true, false}) {
            e = {};
            e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP, e.button.windowID = SDL_GetWindowID(window);
            e.button.button = SDL_BUTTON_LEFT, e.button.down = down, e.button.x = 500, e.button.y = 400;
            send(e), frames(2);
        }
    }
};

void keyboard() {
    Launcher l;
    l.frames(30);
    l.enter(true), l.frames(2), l.enter(false), l.frames(2);
    check(l.played == 1 && l.other == 0, "the first press of Enter plays");
    l.click_beside(), l.focus = true, l.frames(2);
    l.key(SDL_SCANCODE_SPACE, SDLK_SPACE, true), l.frames(2), l.key(SDL_SCANCODE_SPACE, SDLK_SPACE, false), l.frames(2);
    check(l.played == 2, "and of Space after a click");
    // Held as the window comes back from the game: the system repeats it, the first of those like a press.
    l.first.came(l.now);
    l.enter(true), l.frames(4);
    for (int i = 0; i < 60; ++i) l.enter(true, true), l.frames(1);
    l.enter(false), l.frames(4);
    check(l.played == 2, "Enter held since the game plays nothing");
    l.enter(true), l.frames(2), l.enter(false), l.frames(2);
    check(l.played == 3, "let go and pressed, it does");
}

void controller() {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD, desc.naxes = SDL_GAMEPAD_AXIS_COUNT, desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick* const pad = id ? SDL_OpenJoystick(id) : nullptr;
    if (!pad) return (void)std::printf("no made-up controllers in this SDL: not tried with one\n");
    const auto a = [&](bool down) { SDL_SetJoystickVirtualButton(pad, SDL_GAMEPAD_BUTTON_SOUTH, down), SDL_UpdateJoysticks(); };
    {
        Launcher l;
        l.frames(30);
        a(true), l.frames(3), a(false), l.frames(3);
        check(l.played == 1 && l.other == 0, "the first press of A plays");
        l.click_beside(), l.focus = true, l.frames(2);
        a(true), l.frames(3), a(false), l.frames(3);
        check(l.played == 2, "and after a click");
        // No frame is drawn while the game runs; the next one finds A down.
        a(true), l.now += 60000, l.first.came(l.now), l.frames(60), a(false), l.frames(3);
        check(l.played == 2, "A held since the game plays nothing");
        l.first.came(l.now), l.frames(3), a(true), l.frames(60), a(false), l.frames(3);
        check(l.played == 2, "nor when it is told a moment late");
        a(true), l.frames(3), a(false), l.frames(3);
        check(l.played == 3, "let go and pressed, it does");
    }
    SDL_CloseJoystick(pad);
    SDL_DetachVirtualJoystick(id);
}

}  // namespace

int main(int, char**) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::printf("SDL doesn't start here: %s\n", SDL_GetError());
        return 77;
    }
    keyboard();
    controller();
    SDL_Quit();
    if (!failures) std::printf("ok\n");
    return failures ? 1 : 0;
}
