// The first start's question as a message box (ask.hpp).
#include "nx/save/ask.hpp"

#include <SDL3/SDL_messagebox.h>

namespace nx::save {

Chooser message_box_chooser() {
    return [](const std::vector<Found>& found) -> std::optional<size_t> {
        if (found.empty()) return std::nullopt;
        std::string text = "A Captain Toad: Treasure Tracker save is in " + found[0].label() +
                           ".\n\nBring it into this game? It is copied; the emulator's save stays as it is.";
        if (found.size() > 1)
            text += "\n\n" + std::to_string(found.size() - 1) +
                    " other save(s) found: the settings menu's \"Import save from emulator\" lists them all.";
        const SDL_MessageBoxButtonData buttons[] = {
            {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Skip import"},
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Bring it in"},
        };
        SDL_MessageBoxData box{};
        box.flags = SDL_MESSAGEBOX_INFORMATION;
        box.window = nullptr;
        box.title = "Save found";
        box.message = text.c_str();
        box.numbuttons = 2;
        box.buttons = buttons;
        int pressed = -1;
        // Closing the window or failing to show it leaves the offer available.
        if (!SDL_ShowMessageBox(&box, &pressed)) return kNotAsked;
        if (pressed == 1) return size_t(0);
        if (pressed == 0) return std::nullopt;
        return kNotAsked;
    };
}

}  // namespace nx::save
