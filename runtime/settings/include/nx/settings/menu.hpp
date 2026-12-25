// The settings menu over the game: F1 or Escape (a controller: Back and Start
// together, which alone are the Switch's - and +) open and close it. It has Controls, Display, Sound and Console
// pages; while it's open the game is paused (when the program gives it a way to), and closing it saves the
// settings. A hint says how to open it for the first seconds of the first start.
//
// Controls are set by pressing them: Add on a button's row, then the key or the pad's button. What the menu changes
// is applied as it changes (apply.hpp), except what only the next start takes, which the menu says.
//
// F12 saves the picture as F9 does, unless a control has it. F3 switches the frame times, top left. F11 and Alt+Enter (the display's own) switch full screen; the menu keeps
// the setting in step with it.
//
// Dear ImGui (MIT) with its SDL3 backend for input and its Vulkan backend drawing over the picture (display.hpp's
// overlay). Everything here runs on the main thread. Runtime code: no std::format.
#pragma once

#include "qilin/host/menu_shortcut.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <string>
#include <vector>

#include "nx/settings/settings.hpp"
#include "nx/save/import.hpp"
#include "qilin/host/computer_sleep.hpp"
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
        // Whether the game has reached the pause point. The menu can still open while the game loads.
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
    bool blocks_game_input() const { return open_ || opening_; }
    // Once per pass of the main loop, after the display's poll.
    void tick();
    bool quit_requested() const { return quit_; }
    // Persist any pending edits and finish any save import the player asked for.
    void finish();
    // Whether the bindings changed since the last call (the program's Remapper looks them up again).
    bool take_controls_changed();
    // Said in the hint's place for a while, and in the menu (the settings file's mistakes at start).
    void notify(const std::string& text, uint64_t ms = 20000);
    // The first start: how to open the menu, said for a few seconds. (Someone who has settings has seen it.)
    void show_hint();
    // The controller `id`'s `buttons` as the game may see them: Back and Start kept from it on their way to the menu.
    uint32_t game_pad_buttons(uint32_t id, uint32_t buttons);

private:
    qilin::MenuShortcut menu_shortcut_;
    bool handle(const void* sdl_event);
    void toggle();
    void close();
    void save();
    void poll_settings_write(bool wait);
    void apply_if_changed();
    void follow_scale();
    void draw_menu();
    void controls_page();
    void display_page();
    void sound_page();
    void console_page();
    void save_import();
    void choose_save_file();
    void poll_save_file();
    void finish_import();
    void draw_hint();
    void draw_frame_times();
    // The right stick's touch pointer, while it's on (handheld: the game draws none of its own).
    void draw_pointer(float x, float y);
    bool capture_ready();
    void bind(const Binding& b);
    void overridden_note(const char* key);
    void pause_for_interruptions();
    bool key_bound(const char* name) const;
    void help_section();
    std::string report_details() const;

    qilin::host::Display& display_;
    Settings& s_;
    Overrides overrides_;
    std::filesystem::path folder_;
    Game game_;
    bool writable_ = true;
    Settings started_, last_applied_, last_edit_, last_saved_;
    Settings last_asked_;     // the newest given to the writer
    SettingsWriter writer_;  // (after folder_)
    std::string restart_notice_;
    bool ok_ = false, opening_ = false, open_ = false, quit_ = false, close_asked_ = false;
    uint64_t opening_deadline_ = 0;
    bool focus_next_ = false;  // focus the settings window at the next draw (each visit's first)
    bool sdl_backend_ = false, vulkan_backend_ = false;
    float dpi_ = 1.0f;
    unsigned scaled_for_ = 0;
    std::array<bool, 2> had_pad_{};      // the players' controllers at the last pass
    qilin::host::SleepWatch sleep_;
    std::string help_note_;
    bool hint_ = false, drawn_ = false, controls_changed_ = false;
    uint64_t hint_until_ = 0;  // SDL ticks (ms)
    qilin::host::FrameTimes::Summary frame_summary_;
    double frame_budget_ms_ = 0;
    uint64_t next_frame_summary_ = 0;
    std::string banner_;
    uint64_t banner_until_ = 0;
    // Setting a control by pressing it.
    int capture_ = -1;  // the Control being set, or -1
    uint64_t capture_until_ = 0;
    uint32_t capture_held_ = 0;  // the pad's buttons held when it began (they don't count)
    uint32_t release_button_ = 0;  // the newly bound pad button, if any
    bool wait_release_ = false;
    std::string note_;           // said under the table (what moved where)
    std::array<char, 128> binding_filter_{};
    bool unbound_only_ = false;
    bool defaults_by_label_ = false;  // which defaults are being asked about
    std::vector<std::string> sound_devices_, monitors_;
    bool monitors_loaded_ = false, sound_devices_loaded_ = false;
    uint64_t sound_devices_next_load_ = 0;
    struct SaveSearch {
        std::vector<save::Found> choices;
        std::string problem;
    };
    std::future<SaveSearch> save_search_;
    std::future<save::Result> save_action_;
    std::future<std::string> save_file_dialog_;
    std::vector<save::Found> save_choices_;
    size_t save_choice_ = 0;
    save::ImportQueue save_queue_ = save::ImportQueue::empty;
    std::string save_notice_;
};

}  // namespace nx::settings
