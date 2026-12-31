// The settings menu over the game: F1 or Escape (a controller: Back and Start
// together, which alone are the Switch's - and +) open and close it. It has Controls, Display, Sound, Console and
// Mods pages; while it's open the game is paused (when the program gives it a way to), and closing it saves the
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
#include <map>
#include <string>
#include <vector>

#include "nx/settings/battery_watch.hpp"
#include "nx/settings/settings.hpp"
#include "nx/save/import.hpp"
#include "nx/save/players.hpp"
#include "nx/game/overrides.h"
#include "qilin/host/computer_sleep.hpp"
#include "qilin/host/display.hpp"

struct ImFont;

namespace nx::settings {

// The settings the window itself takes: the picture, full screen and its display, the controllers, the input
// thresholds and rumble. For apply.hpp's Hooks::host (main thread).
void apply_to_display(qilin::host::Display& display, const Settings& s);

class Menu {
public:
    // A mod of the player's (runtime/src's mod_files.hpp): its files, how many of them take the place of one of the
    // game's, and whether it would change the program too.
    struct Mod {
        std::string name;
        size_t files = 0, replacing = 0;
        bool code = false;
        std::vector<std::string> shares;  // the other mods that have one of its files too
    };
    struct Game {
        // Pause the game (true) while the menu is open, and let it go again (false). Null: it runs on under the menu.
        std::function<void(bool)> pause;
        // Whether the game has reached the pause point. The menu can still open while the game loads.
        std::function<bool()> parked;
        // The rest may be null too: what it would do isn't offered then.
        std::function<save::Result()> backup_save;  // copies the save now (on a thread of the menu's)
        // A new player, with a copy of this one's save or an empty one: its number (on a thread of the menu's).
        std::function<std::optional<int>(bool copy, std::string& error)> add_player;
        int player;  // whose save this run plays (0, nobody said: the first's)
        // The mods there are (on a thread of the menu's).
        std::function<std::vector<Mod>()> mods;
        std::function<void()> forget_pipelines;     // the graphics cache is deleted when the game ends
        // What a frame costs the graphics card and the drawing thread, in ms (0: not known), measured while `wanted`.
        std::function<std::pair<double, double>(bool wanted)> frame_cost;
        bool can_start_again;  // the program can be begun again for the settings only a start takes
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
    bool blocks_game_input() const { return open_ || opening_ || photo_; }
    // Around Display::renew_device: what the menu draws with given back, and made again on the new device.
    void device_lost();
    void device_renewed();
    // Once per pass of the main loop, after the display's poll.
    void tick();
    void draw_every_pass(bool on = true) { every_pass_ = on; }  // (tests: not only as often as a display could show it)
    bool quit_requested() const { return quit_; }
    bool start_again_requested() const { return quit_ && again_; }  // with it: and begun again
    // The player's volume controls: `step` percent more or less, or the sound off and on. Said over the game, and kept.
    void change_volume(int step);
    void toggle_mute();
    // The player's own button for it was pressed (the settings control).
    void open() {
        if (ok_ && !open_ && !opening_) toggle();
    }
    // Persist any pending edits and finish any save import the player asked for.
    void finish();
    // Whether the bindings changed since the last call (the program's Remapper looks them up again).
    bool take_controls_changed();
    // Said in the hint's place for a while, and in the menu (the settings file's mistakes at start).
    void notify(const std::string& text, uint64_t ms = 20000);
    // Why the game stands still, beside what else is said, until the next call; "": it goes on.
    void pause_note(const std::string& why) { pause_note_ = why; }
    // The same for what the player must not miss (a save that failed, a folder that can't be written): it stays its time
    // whatever is said meanwhile, above it. A later one about the same takes its place: a save that failed, then worked.
    enum class About : uint8_t { itself, saving };
    void warn(const std::string& text, uint64_t ms = 20000, About about = About::itself);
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
    void let_go(const char* key);
    void follow_scale();
    void follow_language();
    bool other_letters(const std::string& language);
    void new_frame();
    bool draw_due(bool open, uint64_t ms);
    void draw_menu();
    void controls_page();
    void display_page();
    void sound_page();
    void console_page();
    void mods_page();
    void save_import();
    void save_backup();
    void players_section();
    void load_players();
    std::string player_text(const save::Player& player) const;
    void open_folder(const std::filesystem::path& folder, std::string& note);
    void controller_test(const std::vector<qilin::host::Display::Controller>& devices);
    void watch_batteries();
    void choose_save_file();
    void poll_save_file();
    void finish_import();
    void draw_hint();
    void draw_frame_times();
    // The controller over the picture for a touch screen: shown now?
    bool place_touch_controls();
    void draw_touch_controls();
    void follow_finger();
    enum class Finger : uint8_t { away, down, moves_page } finger_ = Finger::away;
    unsigned dragged_ = 0;     // the window of ImGui's under the finger as it came down
    Settings before_finger_;   // the settings as it did
    bool page_turned_ = false;  // by a button, not yet drawn
    // The right stick's touch pointer, while it's on (handheld: the game draws none of its own).
    void draw_pointer(float x, float y);
    bool capture_ready();
    void bind(const Binding& b);
    void overridden_note(const char* key);
    void unavailable_note(const char* key);
    void explained(const char* text, const char* key);  // the last item's tooltip, and overridden_note
    void pause_for_interruptions();
    // Photo mode (nx::game::set_photo): the menu away, and the controllers and keys are the camera's.
    void begin_photo();
    void end_photo();
    void photo_controls();
    bool photo_ = false, photo_asked_ = false;
    uint32_t photo_held_ = 0;  // the buttons and keys down at the last pass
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
    struct Letters {
        std::vector<uint8_t> file;  // empty: none found
        ImFont* font = nullptr;
    };
    std::map<std::string, Letters> letters_;  // fonts of the computer's, by language
    std::vector<std::string> missing_letters_;             // the languages whose font lacks their letters after all
    std::string computer_language_;  // empty: to be asked
    std::string followed_;           // the setting the menu's words were last chosen by
    uint64_t next_draw_ = 0;         // SDL's nanoseconds: until then what was drawn last stays
    bool drew_open_ = false, every_pass_ = false;
    bool ok_ = false, opening_ = false, open_ = false, quit_ = false, again_ = false, close_asked_ = false;
    bool apply_again_ = false;    // this run's overrides changed, not the settings
    uint64_t edited_at_ = 0;      // when the menu changed something not yet written (0: nothing)
    uint64_t opening_deadline_ = 0;
    bool focus_next_ = false;  // focus the settings window at the next draw (each visit's first)
    bool start_drawing();
    bool sdl_backend_ = false, vulkan_backend_ = false;
    float dpi_ = 1.0f;
    unsigned scaled_for_ = 0;
    bool contrast_for_ = false;
    std::array<bool, 2> had_pad_{};      // the players' controllers at the last pass
    qilin::host::SleepWatch sleep_;
    std::string help_note_;
    bool hint_ = false, drawn_ = false, controls_changed_ = false;
    uint64_t hint_until_ = 0;  // SDL ticks (ms)
    qilin::host::FrameTimes::Summary frame_summary_;
    double frame_budget_ms_ = 0;
    std::pair<double, double> cost_{};  // the graphics card's and the drawing thread's milliseconds a frame
    uint64_t next_frame_summary_ = 0;
    struct Said {
        std::string text;
        uint64_t until = 0;  // SDL ticks (ms)
        About about = About::itself;
    };
    std::string said_now() const;  // all of it that still stands, "" for nothing
    bool saying() const;
    std::string banner_;
    uint64_t banner_until_ = 0;
    std::string pause_note_;  // (apart, so that a pause and its end take no other word away)
    std::vector<Said> warnings_;  // the oldest first
    // Setting a control by pressing it.
    int capture_ = -1;  // the Control being set, or -1
    uint64_t capture_until_ = 0;
    uint32_t capture_held_ = 0;  // the pad's buttons held when it began (they don't count)
    uint32_t release_button_ = 0;  // the newly bound pad button, if any
    bool wait_release_ = false;
    Remapper tester_;  // which controls are held, shown on the Controls page
    std::vector<Binding> tested_[kControlCount];
    BatteryWatch batteries_;
    std::future<std::vector<Mod>> mods_search_;
    std::vector<Mod> mods_;
    bool mods_loaded_ = false;
    int page_ = 0;  // the one shown
    std::string mods_note_;
    std::future<save::Result> backup_action_;
    std::string backup_note_, save_time_;
    std::filesystem::path saves_;  // the playing player's (save/players.hpp); the first's is folder_
    std::vector<save::Player> players_;
    int next_player_ = 1;          // chosen for the next start
    std::array<char, 64> player_name_{};
    std::future<std::string> player_action_;  // a player being added: empty, or why not
    std::string player_note_;
    std::array<char, 128> binding_filter_{};
    bool unbound_only_ = false;
    bool one_hand_left_ = false;       // which hand is being asked about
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
