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
// [display] anti_aliasing (off, fxaa, smaa) replaces version 1's smaa (true: smaa), with aa_ui,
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

inline constexpr unsigned kMenuScaleMin = 75, kMenuScaleMax = 200;
inline constexpr int kWindowCentered = -32768;

struct Settings {
    std::shared_ptr<const Settings> enhanced_display;  // set only during Original comparison
    // [display]
    bool fullscreen = false;   // borderless, at the desktop's mode (F11 or Alt+Enter switch it)
    bool pause_unfocused = false;
    bool pause_on_disconnect = false;  // a controller that played is gone: the menu opens, the game paused
    bool pause_asleep = true;          // the same after the computer slept
    // The window as last left (never in full screen): 0 x 0, 1280x720; kWindowCentered, centred.
    unsigned window_width = 0, window_height = 0;
    int window_x = kWindowCentered, window_y = kWindowCentered;
    bool window_maximized = false;
    std::string monitor;       // the display's name (empty: the main one)
    Aspect aspect = Aspect::r16_9;
    // The frame buffers' height in percent of the game's own (docked 1080, handheld 720); 0: auto, the window's height.
    // One of kScales (or 0).
    unsigned internal_scale = 100;
    unsigned draw_distance = 1;    // 3D camera far-clip multiplier
    unsigned field_of_view = 100;  // the 3D cameras' vertical field of view, percent of the game's (70-130)
    Hud hud = Hud::edges;          // wider than 16:9 only; at 16:9 both are the game's own
    // The shadow maps' resolution in percent of the game's own: 100, 200 or 400.
    unsigned shadow_resolution = 100;
    FrameCap frame_rate = FrameCap::fps60;
    bool interpolate = true;   // above 60: cameras drawn between the game's steps
    qilin::host::Scaling scaling = qilin::host::Scaling::fit;
    bool smooth = true;        // bilinear; off: nearest pixel
    qilin::host::Look look = qilin::host::Look::plain;  // plain, or a CRT television's lines and stripes
    unsigned scanlines = 60, mask = 30;  // crt: the gaps' darkness and the stripes' strength, percent
    AntiAliasing anti_aliasing = AntiAliasing::off;
    bool aa_ui = false;        // the anti-aliasing over the HUD and menus too (off: the 3D scene only)
    // Texture filtering at an angle: 0, the game's own; else 2, 4, 8 or 16 times.
    unsigned anisotropic_filtering = 0;
    // A frame buffer larger than the window shrunk by averaging each pixel's area (off: bilinear).
    bool area_downscale = true;
    bool fsr = false;          // AMD FSR 1 where the picture is shown larger than it's drawn
    unsigned sharpness = 80;   // FSR's sharpening, 0-100
    Fsr3Mode fsr3_mode = Fsr3Mode::off;
    bool fsr3_frame_generation = false;
    bool vsync = true;
    bool low_latency = true;   // with vsync: at most one frame waiting for the display
    bool match_refresh = true; // fullscreen: a refresh that's a multiple of 60 Hz where the desktop's isn't
    bool variable_refresh = false;
    std::string gpu;           // the graphics device's name (empty: the best one)
    bool performance_overlay = false;  // frame rate and frame times in a corner (F3 switches it)
    unsigned menu_scale = 100;          // settings and runtime overlays, percent of their default scale
    // [console]: what the game is told about the console
    Mode mode = Mode::handheld;
    // The console's language, as nn::settings answers it (the region follows): "auto" (the computer's), or one of
    // kLanguages' codes. From the next start.
    std::string language = "auto";
    // [controls]
    std::string controller1, controller2;  // device identities (Display::controllers); empty: automatic
    unsigned stick_threshold = 50, trigger_threshold = 50;  // percent, 5-95: past this a stick or trigger presses
    unsigned stick_deadzone = 25;  // percent of analogue travel ignored around the centre
    bool circular_sticks = false;
    unsigned stick_curve = 100;
    bool swap_sticks = false;
    unsigned rumble_strength = 100;  // percent; 0 is off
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
    std::vector<Binding> controls[kControlCount];
    // [sound]
    unsigned volume = 100;           // percent
    bool mute_unfocused = false;
    Channels channels = Channels::stereo;
    std::string sound_device;        // a playback device by name; empty: the system's default. From the next start.
    unsigned sound_latency_ms = 40;  // queued ahead of the device, 10-200. From the next start.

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
    {"fr", "French"}, {"fr-CA", "French (Canada)"}, {"de", "German"}, {"it", "Italian"}, {"es", "Spanish"},
    {"es-419", "Spanish (Latin America)"}, {"nl", "Dutch"}, {"pt", "Portuguese"}, {"pt-BR", "Portuguese (Brazil)"},
    {"ru", "Russian"}, {"ko", "Korean"}, {"zh-Hans", "Chinese (Simplified)"}, {"zh-Hant", "Chinese (Traditional)"},
    {"ja", "Japanese"}};
// A language code as kLanguages spells it ("EN-us" -> "en-US"), or empty if it isn't one.
std::string language_code(const std::string& text);

Settings default_settings();
// The picture's settings alone at their defaults: the window, full screen, the monitor, the graphics card, the pauses
// and the menu's own size stay as they are.
void default_picture(Settings& s);
// The bindings alone at their defaults; `by_label`: the face buttons as their labels say (the pad's A is the
// Switch's A) rather than by where they are (the pad's bottom button is the Switch's B, as on a Switch pad).
// `labels`: what the player's pad prints on its {south, east, west, north} buttons (Display::face_labels); a pad
// not lettered A, B, X and Y is taken as an Xbox pad. On a Nintendo pad the two come to the same.
void default_controls(Settings& s, bool by_label = false, const std::array<qilin::host::FaceLabel, 4>& labels = {});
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
struct Loaded {
    Settings settings;
    std::vector<std::string> problems;  // for the player (the menu's banner): short
    std::vector<std::string> log;       // for the log: everything
    bool writable = true;               // false: the file couldn't be read or written; the menu shouldn't save
    bool first_start = false;           // there was no file: the defaults were written
};
// Read <folder>/captaintoad.ini, or write the defaults there if it's missing.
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
struct Overrides {
    std::vector<std::string> said;  // human-readable overrides in the order they were parsed, for the log
    bool has_fullscreen = false, fullscreen = false;
    std::optional<std::string> monitor, gpu, sound_device;
    std::optional<bool> vsync, pause_unfocused;
    std::optional<unsigned> sound_latency_ms;
    std::shared_ptr<const Settings> bindings;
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
