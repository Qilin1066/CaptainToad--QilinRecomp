// The first start's question as a message box (ask.hpp).
#include "nx/save/ask.hpp"

#include <utility>

#include <SDL3/SDL_messagebox.h>

#include "qilin/fill.hpp"

namespace nx::save {

Chooser message_box_chooser(std::function<std::string(const char*)> translate) {
    return [to_player = std::move(translate)](const std::vector<Found>& found) -> std::optional<size_t> {
        if (found.empty()) return std::nullopt;
        const auto say = [&](const char* english) { return to_player ? to_player(english) : std::string(english); };
        std::string text = qilin::fill(say("A Captain Toad: Treasure Tracker save is in {0}.\n\n"
                                           "Bring it into this game? It is copied; the emulator's save stays as it is."),
                                       found[0].label());
        if (found.size() > 1)
            text += "\n\n" + qilin::fill(say("Other saves found: {0}. Import save in the settings (Console page) lists them all."),
                                         std::to_string(found.size() - 1));
        const std::string title = say("Save found"), skip = say("Skip import"), take = say("Bring it in");
        const SDL_MessageBoxButtonData buttons[] = {
            {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, skip.c_str()},
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, take.c_str()},
        };
        SDL_MessageBoxData box{};
        box.flags = SDL_MESSAGEBOX_INFORMATION;
        box.window = nullptr;
        box.title = title.c_str();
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
