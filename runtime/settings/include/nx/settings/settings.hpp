// The settings file: captaintoad.ini in the game's data folder (qilin/captaintoad, or TOAD_SAVE_DIR, else QILIN_SAVE_DIR, when set:
// docs/runtime-interfaces.md section 6): [display], [console], [controls]
// and [sound] sections, written with every key and its comments the first time the game runs. The settings menu
// (menu.hpp: F1 or Esc in the game) changes them and saves them back; the file can be edited by hand too. A line
// that can't be read doesn't stop the game: the lines that read are kept, the file as it was is copied to
// captaintoad.ini.bad and written again clean, and the player is told.
//
// The file carries its format's version (version = 4, before the first section). A file without one is read as
// version 1, the first. A newer file is read for the settings this build understands and left on disk as it was.
// An older file is read as it was meant and written again in this version (load_settings). Version 2:
// [display] anti_aliasing (off, fxaa, smaa) replaces version 1's smaa (true: smaa), with
// anisotropic_filtering and area_downscale.
//
// Pure: no window, no game. Runtime code: no std::format (macOS 10.15).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "nx/fsr3_config.hpp"
#include "nx/settings/controls.hpp"
#include "qilin/host/pad.hpp"
#include "qilin/host/picture.hpp"

namespace nx::settings {

inline constexpr int kFormatVersion = 4;

// Frames a second the presenter aims for. The game's logic steps at 60 Hz whatever this is (nx/game/pacing.h);
// above 60 the frames between steps are drawn with the cameras interpolated.
enum class FrameCap : uint8_t { fps30, fps60, fps120, fps144, fps240, unlocked };
// The picture's shape: the game's 16:9, a wider one (more at the sides, Hor+), or the window's. 16:10 is narrower
// than the game's own: the game keeps 16:9 and the presenter letterboxes it.
enum class Aspect : uint8_t { r16_9, r16_10, r21_9, r32_9, window };
// The HUD on a picture wider than 16:9: its sides at the screen's edges, or all of it in the 16:9 middle.
enum class Hud : uint8_t { edges, centre };
// The console's mode: docked (a 1920x1080 frame buffer, a Pro Controller; the game aims with its six-axis sensor)
// or handheld (1280x720, the touch screen: the mouse touches it).
enum class Mode : uint8_t { docked, handheld };
enum class Channels : uint8_t { stereo, surround };  // surround: 5.1
// Anti-aliasing of the picture, one at most: FXAA (cheap) or SMAA 1x.
enum class AntiAliasing : uint8_t { off, fxaa, smaa };
// The controller drawn over the picture for a touch screen: automatic is on a phone or tablet without a controller.
enum class TouchPad : uint8_t { automatic, on, off };

inline constexpr unsigned kMenuScaleMin = 75, kMenuScaleMax = 200;
inline constexpr int kWindowCentered = -32768;

struct Settings {
    std::shared_ptr<const Settings> enhanced_display;  // set only during Original comparison
    // [display]
    bool fullscreen = false;   // borderless, at the desktop's mode (F11 or Alt+Enter switch it)
#if defined(__ANDROID__) || defined(QILIN_IOS)  // (a call, a message over the game: it played on behind them)
    bool pause_unfocused = true;
#else
    bool pause_unfocused = false;
#endif
    bool pause_on_disconnect = false;  // a controller that played is gone: the menu opens, the game paused
    bool pause_asleep = true;          // the same after the computer slept
    // The window as last left (never in full screen): 0 x 0, 1280x720; kWindowCentered, centred.
    unsigned window_width = 0, window_height = 0;
    int window_x = kWindowCentered, window_y = kWindowCentered;
    bool window_maximized = false;
    std::string monitor;       // the display's name (empty: the main one)
    Aspect aspect = Aspect::r16_9;
    // The frame buffers' size in percent of the picture's on the display (100: the display's own). One of kScales, or 0:
    // auto, which is 100.
    unsigned internal_scale = 100;
    bool adaptive_resolution = false;  // the 3D scene smaller while the graphics card can't keep up
    unsigned draw_distance = 1;    // 3D camera far-clip multiplier
    unsigned field_of_view = 100;  // the 3D cameras' vertical field of view, percent of the game's (70-130)
    bool camera_shake = true;      // off: the picture doesn't shake with a blow or a fall
    Hud hud = Hud::edges;          // wider than 16:9 only; at 16:9 both are the game's own
    // The shadow maps' resolution in percent of the game's own: 100, 200 or 400.
    unsigned shadow_resolution = 100;
    FrameCap frame_rate = FrameCap::fps60;
    bool interpolate = true;   // above 60: cameras drawn between the game's steps
    bool interpolate_models = false;  // and the characters and objects
    qilin::host::Scaling scaling = qilin::host::Scaling::fit;
    bool smooth = true;        // bilinear; off: nearest pixel
    qilin::host::Look look = qilin::host::Look::plain;  // plain, or a CRT television's lines and stripes
    unsigned scanlines = 60, mask = 30;  // crt: the gaps' darkness and the stripes' strength, percent
    // The picture's colours (qilin/host/picture.hpp), 100 the game's own: percent.
    unsigned brightness = 100, contrast = 100, gamma = 100, saturation = 100;
    qilin::host::ColourAid colour_aid = qilin::host::ColourAid::off;
    AntiAliasing anti_aliasing = AntiAliasing::off;
    // Texture filtering at an angle: 0, the game's own; else 2, 4, 8 or 16 times.
    unsigned anisotropic_filtering = 0;
    // A frame buffer larger than the window shrunk by averaging each pixel's area (off: bilinear).
    bool area_downscale = true;
    bool read_in_place = true;  // ground shadows in one pass with the scene, where the GPU can and gains by it (a phone's)
    bool one_step = false;     // the picture enlarged to the display's size at once, not to the console's first
    bool fsr = false;          // AMD FSR 1 where the picture is shown larger than it's drawn
    unsigned sharpness = 80;   // FSR's sharpening, 0-100
    Fsr3Mode fsr3_mode = Fsr3Mode::off;
    bool fsr3_frame_generation = false;
    bool vsync = true;
    bool low_latency = true;   // with vsync: at most one frame waiting for the display
    bool late_start = false;   // each frame begun as late as it can be finished: newer controls in it (nx::pacing::LateStart). Not with a fixed vsync
    bool match_refresh = true; // fullscreen: a refresh that's a multiple of 60 Hz where the desktop's isn't
    bool variable_refresh = false;
    // The game's 60 goes by a display that is within half a percent of it (or of 120, 180, 240), its sound with it.
    bool follow_display = false;
    // At the start, in the background, also the effects no recorded run of the game has met: fewer hitches on a first
    // visit, for a minute of work on every core and more of the card's memory.
    bool prepare_all = false;
    bool game_first = true;    // the threads that make the pictures go ahead of other programs' (qilin/rt/game_priority.hpp)
    std::string gpu;           // the graphics device's name (empty: the best one)
    bool performance_overlay = false;  // frame rate and frame times in a corner (F3 switches it)
    bool overlay_simple = false;        // of it the frame rate alone
    unsigned menu_scale = 100;          // settings and runtime overlays, percent of their default scale
    bool menu_contrast = false;         // the menu white on black, with borders
    // [console]: what the game is told about the console
    Mode mode = Mode::handheld;
    // The game's VR mode (goggles; a picture for each eye) may be entered from its menu.
    bool vr_mode = false;
    // The card with a course's name goes as soon as the course is loaded, not after the game's 2.5 seconds.
    bool short_course_card = false;
    // The console's language, as nn::settings answers it (the region follows): "auto" (the computer's), or one of
    // kLanguages' codes. From the next start.
    std::string language = "auto";
    // The mods (<data>/mods) left out, their folders' names one after another with a / between (no name has one). From
    // the next start.
    std::string mods_off;
    std::string mods_order;    // the mods' names in the order they are laid over each other; one not named comes before
    // [controls]
    std::string controller1, controller2;  // device identities (Display::controllers); empty: automatic
    unsigned stick_threshold = 50, trigger_threshold = 50;  // percent, 5-95: past this a stick or trigger presses
    unsigned stick_deadzone = 25;  // percent of analogue travel ignored around the centre
    bool circular_sticks = false;
    unsigned stick_curve = 100;
    bool swap_sticks = false;
    TouchPad touch_controls = TouchPad::automatic;
    unsigned touch_size = 100, touch_opacity = 45;  // percent
    unsigned rumble_strength = 100;  // percent; 0 is off
    bool battery_warning = false;    // said over the game when a controller's battery is nearly empty
    bool motion_controls = true;     // a controller's own gyro and accelerometer are the six-axis sensor
    // A controller without motion sensors turns the six-axis sensor with its right stick while the game reads it as
    // one Joy-Con held sideways (the two-player mode: that has one stick, the host's left one).
    bool stick_motion = true;
    // The two-player mode with one controller: the keyboard is player one and the controller player two.
    bool keyboard_player = true;
    // The touch screen from the right stick (handheld): pointer_toggle's control turns it on and off, the stick moves
    // it at pointer_speed percent of the picture's width a second, pointer_touch's control touches. Docked the stick
    // turns the six-axis sensor instead while it's on.
    bool stick_pointer = false;
    Control pointer_toggle = kCtlRStick, pointer_touch = kCtlR;
    unsigned pointer_speed = 75;     // 10-300
    unsigned pointer_size = 100;     // percent, 100-400
    // Without a motion controller the mouse, its right button held, turns the six-axis sensor: gyro_sensitivity
    // hundredths of a turn for the mouse moved across the whole picture (5-100).
    bool mouse_gyro = true;
    unsigned gyro_sensitivity = 25;
    // The mouse turns the camera as the right stick does; mouse_sensitivity percent (10-400): 100 is a full
    // deflection for 40 counts of motion in one 60 Hz step.
    bool mouse_camera = false;
    bool mouse_camera_hold_middle = false;
    unsigned mouse_sensitivity = 100;
    unsigned camera_stick_sensitivity = 100;
    bool invert_camera_x = false, invert_camera_y = false;
    unsigned fast_speed = 4;   // fast forward: 2 to 4 times the game's own speed
    // Fast forward and the hidden HUD: pressed once for on and once more for off, instead of held.
    bool switch_held = false;
    // For hands that can't hold a button, or have one stick (kControlCount: none): a button that stays pressed until it is
    // pressed again, and one that makes the left stick the right one while it is held.
    Control kept_button = kControlCount, camera_button = kControlCount;
    std::vector<Binding> controls[kControlCount];
    // [sound]
    unsigned volume = 100;           // percent
    bool muted = false;              // the sound off, the volume kept
    unsigned music_volume = 100;     // of the game's own levels, percent
    unsigned effects_volume = 100;   // everything that isn't music
    bool mute_unfocused = false;
    bool mono = false;               // both ears the same sound
    int balance = 0;                 // -100 (left only) to 100 (right only)
    bool night_mode = false;         // loud moments quieter, quiet ones louder
    Channels channels = Channels::stereo;
    std::string sound_device;        // a playback device by name; empty: the system's default
    unsigned sound_latency_ms = 40;  // queued ahead of the device, 10-200

    bool operator==(const Settings&) const = default;

    // Session state, never written to the INI. A failed recovery must not
    // let a later menu save or autosave discard the original file.
    bool save_allowed = true;
};

// The internal resolutions the menu offers, in percent (the file takes any of them, or auto).
inline constexpr unsigned kScales[] = {50, 75, 100, 150, 200, 300, 400};

// The languages the console offers this game, by their Switch codes (the file's and nx::set_language's), with the
// menu's names. "auto": the computer's own.
struct Language {
    const char* code;
    const char* name;
};
inline constexpr Language kLanguages[] = {
    {"auto", "The computer's language"}, {"en-US", "English (US)"}, {"en-GB", "English (UK)"},
    {"fr", "Français"}, {"fr-CA", "Français (Canada)"}, {"de", "Deutsch"}, {"it", "Italiano"}, {"es", "Español"},
    {"es-419", "Español (Latinoamérica)"}, {"nl", "Nederlands"}, {"pt", "Português"}, {"pt-BR", "Português (Brasil)"},
    {"ru", "Russkij (Russian)"}, {"ko", "Hangugeo (Korean)"}, {"zh-Hans", "Zhongwen (Simplified Chinese)"},
    {"zh-Hant", "Zhongwen (Traditional Chinese)"}, {"ja", "Nihongo (Japanese)"}};
// A language code as kLanguages spells it ("EN-us" -> "en-US"), or empty if it isn't one.
std::string language_code(const std::string& text);

Settings default_settings();
// The picture's settings alone at their defaults: the window, full screen, the monitor, the graphics card, the pauses
// and the menu's own size stay as they are.
void default_picture(Settings& s);
// The sound's settings alone at their defaults, but for the device: that is the player's computer.
void default_sound(Settings& s);
// The sticks, triggers, rumble, touch, motion and camera at their defaults: not the bindings, nor who plays with which
// controller.
void default_handling(Settings& s);
// The picture's quality in one choice: what costs the graphics card time, from little to much. The shape, frame rate,
// colours and look stay as they are.
enum class PicturePreset : uint8_t { light, balanced, best };
void set_picture_preset(Settings& s, PicturePreset preset);
// The names in mods_off, and one put into it or taken out.
std::vector<std::string> mods_left_out(const Settings& s);
void leave_mod_out(Settings& s, const std::string& name, bool out);
// The names in mods_order, and the order kept in it.
std::vector<std::string> mods_in_order(const Settings& s);
void order_mods(Settings& s, const std::vector<std::string>& names);
// The bindings alone at their defaults; `by_label`: the face buttons as their labels say (the pad's A is the
// Switch's A) rather than by where they are (the pad's bottom button is the Switch's B, as on a Switch pad).
// `labels`: what the player's pad prints on its {south, east, west, north} buttons (Display::face_labels); a pad
// not lettered A, B, X and Y is taken as an Xbox pad. On a Nintendo pad the two come to the same.
void default_controls(Settings& s, bool by_label = false, const std::array<qilin::host::FaceLabel, 4>& labels = {});
// The bindings and sticks for one hand on a controller: one stick walks, and turns the camera while a trigger is held.
void one_hand_controls(Settings& s, bool left);
// Assign an input to one control, returning its previous control or kControlCount.
Control assign_control_input(Settings& s, Control control, Binding input);
// Restore one control's positional defaults and return how many inputs were taken from other controls.
unsigned restore_control_defaults(Settings& s, Control control);

// ---- What the settings come to (apply.hpp sends these on) ---------------------------------------------------------

// Frames a second for nx::game::Settings::frame_rate: 30 ... 240, or kUnlockedFps.
inline constexpr int kUnlockedFps = 1000;
int frame_rate_of(const Settings& s);
// The display's shape (width / height) for nx::game::Settings::display_aspect: 0 for the game's own 16:9 (and for
// 16:10, which the game draws at 16:9), the ratio otherwise; Aspect::window takes `window_aspect` (0 if unknown),
// and so do 21:9 and 32:9 when the window's shape is within kAspectMatch of theirs.
inline constexpr float kAspectMatch = 0.03f;
float display_aspect_of(const Settings& s, float window_aspect);
// The frame buffer's height in units of the game's own (nx::game::Settings::render_scale), 0.25-4: auto is the
// window's height over the mode's own (1080 docked, 720 handheld), rounded to a quarter; 1 when the window's height
// is unknown. The engine sizes both frame buffers by it, each from its own size.
float internal_scale_of(const Settings& s, float window_height);
// The picture's area on a window of `width` x `height` pixels: the whole window when the display's shape is the
// window's (display_aspect_of), else the largest of that shape inside it (16:9 for the game's own). Both 0 when the
// window's size is unknown.
struct PictureArea {
    unsigned width = 0, height = 0;
};
PictureArea picture_area_of(const Settings& s, unsigned width, unsigned height);
// The internal resolution as a factor of the picture's area (nx::game::Settings::render_scale with a known picture):
// internal_scale / 100, and 1 (the display's own) for auto.
float internal_factor_of(const Settings& s);
// The mouse camera's counts for a full stick deflection (nx::game::Settings::mouse_counts_full).
float mouse_counts_of(const Settings& s);
int output_channels_of(const Settings& s);  // 2 or 6
qilin::host::Picture picture_of(const Settings& s);
// The CRT look's raster lines: a television's 480 (the game's 720 or 1080 leave no room for a gap between them).
inline constexpr uint32_t kCrtLines = 480;

const char* frame_cap_text(FrameCap c);  // "60", "unlocked"
const char* aspect_text(Aspect a);       // "16:9", "auto"
const char* hud_text(Hud h);             // "edges", "centre"
const char* anti_aliasing_text(AntiAliasing a);  // "off", "fxaa", "smaa"

// ---- The file ---------------------------------------------------------------------------------------------------

// Read settings from text. On a problem: false, with `error` saying what and where ("line 12: ...").
bool parse_settings(const std::string& text, Settings& out, std::string& error);
// The same, past its mistakes: every line that reads is taken, each that doesn't is said in `errors` and left at
// its default. `notes`: what isn't a mistake but is worth saying (a newer build's keys, skipped).
// `version`: the file's format version (1 without a version line).
Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors,
                                      std::vector<std::string>* notes = nullptr, int* version = nullptr,
                                      const Settings* base = nullptr);
// The file's text, with comments explaining each part.
void set_original_display(Settings& s, bool original);
std::string settings_text(const Settings& s);
// The settings that aren't at their defaults, for the log and a report ("vsync = false"). A controller, sound device
// or display chosen is said without its name.
std::vector<std::string> changed_settings(const Settings& s);

std::filesystem::path settings_file(const std::filesystem::path& folder);  // <folder>/captaintoad.ini
// What went wrong, for the player: a text of the menu's (menu_text.hpp) with {0} and {1}.
struct Problem {
    const char* text;
    std::string first, second;
    std::string english() const;  // for the log
    std::string said() const;     // in the language in use
};
struct Loaded {
    Settings settings;
    std::vector<Problem> problems;  // for the player (the menu's banner): short
    std::vector<std::string> log;       // for the log: everything
    bool writable = true;               // false: the file couldn't be read or written; the menu shouldn't save
    bool first_start = false;           // there was no file: the defaults were written
    bool restored = false;              // the file was empty: read from the copy beside it
};
// Read <folder>/captaintoad.ini, or write the defaults there if it's missing. One that reads without a mistake is kept
// beside it as captaintoad.ini.last, read in its place when a power cut or a full disk left the file empty.
Loaded load_settings(const std::filesystem::path& folder);
// Write it back (through a temporary file, so a failure leaves the old one); false if it can't be written. Not written
// where nothing changed. A file changed by someone else since this program last read or wrote it is first kept beside
// it as captaintoad.ini.edited.
bool save_settings(const std::filesystem::path& folder, const Settings& s);

// save_settings on a thread of its own, for the menu: it runs on the thread that draws and presents, and a write
// (made durable with a sync: 10-150 ms on a hard disk) there stopped the picture each time F3, full screen or
// closing the menu saved. One write at a time; asked again meanwhile, only the newest settings are written next.
class SettingsWriter {
public:
    using Save = std::function<bool(const std::filesystem::path&, const Settings&)>;
    explicit SettingsWriter(std::filesystem::path folder, Save save = save_settings);
    ~SettingsWriter();  // waits for the write going on, if any (one asked but not begun is dropped)
    SettingsWriter(const SettingsWriter&) = delete;
    SettingsWriter& operator=(const SettingsWriter&) = delete;

    // Begins writing `s`, or keeps it for after the write going on. Doesn't wait.
    void write(const Settings& s);
    struct Done {
        Settings settings;  // the ones written (or not)
        bool ok = false;
    };
    // A write that ended since the last call (waiting for it with `wait`); the next one asked then begins.
    std::optional<Done> poll(bool wait = false);
    bool busy() const;  // a write going on or asked

private:
    void begin(Settings s);
    std::filesystem::path folder_;
    Save save_;
    std::future<bool> going_;
    Settings writing_;
    std::optional<Settings> next_;
};

// ---- For this run only: the command line and the environment ----------------------------------------------------

// What the command line and the environment say for this run, over the file (never saved). The command line wins
// over the environment.
//   --fullscreen, --windowed
//   --docked, --handheld            TOAD_HANDHELD=1|0
//   --fps <30|60|120|144|240|unlocked>   TOAD_FPS
//   --interpolate, --no-interpolate      TOAD_INTERPOLATE=1|0
//   --aspect <16:9|16:10|21:9|32:9|auto|window> TOAD_ASPECT
//   --scale <percent|auto>              TOAD_SCALE
//   --volume <0-100>                    TOAD_VOLUME
//   --surround, --stereo, --channels <2|6> TOAD_CHANNELS=2|6
//   --language <code|auto>              TOAD_LANGUAGE
//   --hud <edges|centre>                TOAD_HUD
//   --shadows <100|200|400>             TOAD_SHADOWS (the shadow map's size, percent of the game's)
//   --set <key>=<value>                 TOAD_SET="<key>=<value>;..." (any other key of the settings file)
struct Overrides {
    std::vector<std::string> said;  // human-readable overrides in the order they were parsed, for the log
    bool has_fullscreen = false, fullscreen = false;
    std::optional<std::string> monitor, gpu, sound_device;
    std::optional<bool> vsync, pause_unfocused;
    std::optional<unsigned> sound_latency_ms;
    std::shared_ptr<const Settings> bindings;
    std::vector<std::pair<std::string, std::string>> others;  // --set, in their order
    bool has_mode = false;
    Mode mode = Mode::handheld;
    bool has_frame_rate = false;
    FrameCap frame_rate = FrameCap::fps60;
    bool has_interpolate = false, interpolate = true;
    bool has_aspect = false;
    Aspect aspect = Aspect::r16_9;
    bool has_scale = false;
    unsigned internal_scale = 100;
    bool has_volume = false;
    unsigned volume = 100;
    bool has_channels = false;
    Channels channels = Channels::stereo;
    bool has_language = false;
    std::string language;
    bool has_hud = false;
    Hud hud = Hud::edges;
    bool has_shadows = false;
    unsigned shadow_resolution = 100;
    std::map<std::string, std::size_t, std::less<>> source_lines;  // setting name -> latest entry in said
};
// `args`: the program's arguments (without its name); options it doesn't know are left for others (--game).
// `getenv`: the environment (std::getenv; a test gives its own). Mistakes are said in `errors` and skipped.
using GetEnv = const char* (*)(const char* name);
Overrides parse_overrides(const std::vector<std::string>& args, GetEnv getenv, std::vector<std::string>& errors);
Overrides read_run_overrides(const std::vector<std::string>& args, std::vector<std::string>& errors);
// The settings the run uses: `base` (the file's, which the menu edits and saves) with the overrides over it.
Settings effective(const Settings& base, const Overrides& o);
// The setting's names the overrides hold for this run ("frame_rate", ...), for the menu to say so.
bool overridden(const Overrides& o, const char* key);
const std::string* override_source(const Overrides& o, std::string_view key);

}  // namespace nx::settings
