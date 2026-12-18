// The settings menu over the game: F1 or Escape (a controller: Back and Start
// together, which alone are the Switch's - and +) open and close it. It has Controls, Display, Sound and Console
// pages; while it's open the game is paused (when the program gives it a way to), and closing it saves the
// settings. A hint says how to open it for the first seconds of a run.
//
// Controls are set by pressing them: Add on a button's row, then the key or the pad's button. What the menu changes
// is applied as it changes (apply.hpp), except what only the next start takes, which the menu says.
//
// F3 switches the frame times, top left. F11 and Alt+Enter (the display's own) switch full screen; the menu keeps
// the setting in step with it.
//
// Dear ImGui (MIT) with its SDL3 backend for input and its Vulkan backend drawing over the picture (display.hpp's
// overlay). Everything here runs on the main thread. Runtime code: no std::format.
#pragma once

#include "qilin/host/menu_shortcut.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "nx/settings/settings.hpp"
#include "qilin/host/display.hpp"

namespace nx::settings {

// The settings the window itself takes: the picture, full screen and its display, the controllers, the input
// thresholds and rumble. For apply.hpp's Hooks::host (main thread).
void apply_to_display(qilin::host::Display& display, const Settings& s);

class Menu {
public:
    struct Game {
        // Pause the game (true) while the menu is open, and let it go again (false). Null: it runs on under the menu.
        std::function<void(bool)> pause;
        // Whether the game has paused since it was asked (the menu opens then). Null: at once.
        std::function<bool()> parked;
    };
    // `base`: the file's settings, which the menu changes and saves to `folder` (unless `writable` is false);
    // `overrides`: what the command line and the environment hold for this run, applied over them. Without a window
    // there is no menu (ok() is false); the game runs as before.
    Menu(qilin::host::Display& display, Settings& base, const Overrides& overrides, std::filesystem::path folder,
         Game game = {}, bool writable = true);
    ~Menu();
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    bool ok() const { return ok_; }
    // Open: the main loop shows the paused picture under it (present_again) and gives the game no input.
    bool is_open() const { return open_; }
    // Once per pass of the main loop, after the display's poll.
    void tick();
    bool quit_requested() const { return quit_; }
    // Leaving (the window closed, or the menu's Quit) with the menu open: its changes are saved as its close saves
    // them, or that visit's changes were lost.
    void save_if_open() {
        if (open_) save();
    }
    // Whether the bindings changed since the last call (the program's Remapper looks them up again).
    bool take_controls_changed();
    // Said in the hint's place for a while, and in the menu (the settings file's mistakes at start).
    void notify(const std::string& text, uint64_t ms = 20000);

private:
    qilin::MenuShortcut menu_shortcut_;
    bool handle(const void* sdl_event);
    void toggle();
    void close();
    void save();
    void apply_if_changed();
    void draw_menu();
    void controls_page();
    void load_lists();
    void display_page();
    void sound_page();
    void console_page();
    void draw_hint();
    void draw_frame_times();
    // The right stick's touch pointer, while it's on (handheld: the game draws none of its own).
    void draw_pointer(float x, float y);
    bool capture_ready();
    void bind(const Binding& b);
    void overridden_note(const char* key);

    qilin::host::Display& display_;
    Settings& s_;
    Overrides overrides_;
    std::filesystem::path folder_;
    Game game_;
    bool writable_ = true;
    Settings started_, last_applied_;  // what the game started with (restart notes), and what was last applied
    bool ok_ = false, opening_ = false, open_ = false, quit_ = false, close_asked_ = false;
    bool focus_next_ = false;  // focus the settings window at the next draw (each visit's first)
    bool sdl_backend_ = false, vulkan_backend_ = false;
    float dpi_ = 1.0f;
    bool hint_ = false, drawn_ = false, controls_changed_ = false;
    uint64_t hint_until_ = 0;  // SDL ticks (ms)
    std::string banner_;
    uint64_t banner_until_ = 0;
    // Setting a control by pressing it.
    int capture_ = -1;  // the Control being set, or -1
    uint64_t capture_until_ = 0;
    uint32_t capture_held_ = 0;  // the pad's buttons held when it began (they don't count)
    bool wait_release_ = false;  // after a pad button was taken: gamepad navigation back once it's let go
    std::string note_;           // said under the table (what moved where)
    std::vector<std::string> sound_devices_, monitors_;
    bool lists_loaded_ = false;
};

}  // namespace nx::settings
