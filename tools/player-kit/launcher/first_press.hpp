// The first press of Enter or of a controller's A does what the highlighted button says, and one held since before
// the window came (it started a game, or left it) does nothing. For main.cpp's loop; first_press_test.cpp tries it.
//
// ImGui takes no press while its highlight is hidden, and SetKeyboardFocusHere leaves it hidden, as a click does:
// "Play" had the keyboard, and the first Enter did nothing.
#pragma once

#include <SDL3/SDL.h>

#include <cstdint>

#include "imgui.h"

namespace qilin::launcher {

class FirstPress {
public:
    // The window came up or has the keyboard again: what is held then says so a moment later, looking like a press.
    void came(std::uint64_t now) { since_ = now, frames_ = 0, waiting_ = true; }

    // Whether ImGui is to be given `event`.
    bool passes(const SDL_Event& event) const {
        if (event.type != SDL_EVENT_KEY_DOWN) return true;
        if (event.key.repeat) return false;  // (ImGui repeats held keys by itself; to it these can be new presses)
        const SDL_Keycode key = event.key.key;
        return !waiting_ || (key != SDLK_RETURN && key != SDLK_KP_ENTER && key != SDLK_SPACE);
    }

    // Before each ImGui::NewFrame. `gamepad`: whether a controller works the window at all.
    void frame(std::uint64_t now, bool gamepad) {
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigNavCursorVisibleAlways = true;
        if (waiting_ && ++frames_ > 2 && now - since_ >= kSettled && !ImGui::IsKeyDown(ImGuiKey_GamepadFaceDown)) waiting_ = false;
        if (gamepad && !waiting_) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
        else io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    }

private:
    static constexpr std::uint64_t kSettled = 250;  // milliseconds
    std::uint64_t since_ = 0;
    int frames_ = 0;
    bool waiting_ = true;
};

}  // namespace qilin::launcher
