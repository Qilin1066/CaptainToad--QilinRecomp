// The window and what's shown in it: SDL3 for the window and its events,
// Vulkan to present. Headless, it draws into an image of its own instead, for
// tests and for machines without a display.
//
// The picture is drawn into the window through a look (plain, or a CRT
// television), at a size the settings choose, after anti-aliasing and
// upscaling where they ask for them (SMAA, FSR 1), and anything drawn over
// it (the settings menu) after. F11 or Alt+Enter switch borderless full screen.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "qilin/host/pad.hpp"
#include "qilin/host/frame_times.hpp"
#include "qilin/host/picture.hpp"
#include "qilin/host/refresh_rate.hpp"
#include "qilin/host/touch_controls.hpp"
#include "qilin/host/vulkan.hpp"

namespace qilin::host {

// The code of a key by SDL's name for it, or of "Mouse Middle", "Mouse Back", "Mouse Forward", "Mouse WheelUp" and
// "Mouse WheelDown" (any case); -1: there is no such key.
int key_code_of(std::string_view name);

// What Display::present_image is to make of a picture first.
struct Enlarged {
    uint32_t width = 0, height = 0;  // 0: as it is
    bool srgb = false;
};

class Display {
public:
    struct Options {
        const char* title = "Captain Toad: Treasure Tracker";
        uint32_t width = 1280, height = 720;  // the window's, or the headless target's, size
        bool headless = false;
        bool fullscreen = false;              // borderless, at the desktop's mode
        // The window's place on the desktop (its top left corner), as last left; kCentered: centred on its display, as
        // it also is where no display shows that place any more. And whether it was maximized.
        static constexpr int kCentered = -32768;
        int x = kCentered, y = kCentered;
        bool maximized = false;
        bool first_size = false;              // the size is nobody's choice: made larger by the desktop's scale
        std::string monitor;                  // the display's name; empty or missing: the main one
        Picture picture;
        std::filesystem::path controller_history;
        bool native_touch = false;
    };
    explicit Display(const Options& options);
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    // Handle the window's events. False once the player has closed it.
    bool poll();
    // Every controller SDL lists is opened (the first listed can be a virtual
    // pad or a wheel's base, with the player's real one after it).
    // The buttons held on all of them together and the mouse's left button
    // (PadButton bits), as of the last poll.
    uint32_t buttons() const;
    // Physical mouse input also remains available to the settings controls.
    uint32_t buttons_for_menu() const;
    // For more than one player: the controllers in the order each first had a
    // button pressed (a controller nobody touches never joins; one unplugged
    // leaves its slot reserved, so the other player does not change places). How many have joined, and one's
    // buttons now (0 for a place nobody has).
    int joined_pads() const;
    struct Controller {
        std::string key, name;
        uint32_t id;
        int battery = -1;       // percent; -1: it has none, or doesn't say
        bool charging = false;  // on its cable
    };
    std::vector<Controller> controllers() const;
    struct ControllerCapabilities {
        int touchpads = 0;
        bool gyroscope = false, accelerometer = false, rumble = false;
    };
    struct ControllerDevice {
        std::string name, mapping, problem;
        uint16_t vendor = 0, product = 0;
        bool mapped = false, virtual_device = false;
        std::optional<ControllerCapabilities> capabilities;
    };
    static std::vector<ControllerDevice> controller_inventory(std::string& error);
    void set_player_controllers(const std::string& first, const std::string& second);
    // Up to four players' controllers (empty: automatic, by the order each joined).
    void set_player_controllers(const std::array<std::string, 4>& keys);
    void reset_player_order();
    bool pad_connected(int place) const;
    uint32_t pad_id(int place) const;  // SDL's number for that controller (0: none), as its events have it
    std::string player_controller_name(int place) const;
    // What the face buttons {south, east, west, north} of the controller used last (else the first) are printed
    // with; all unknown with none.
    std::array<FaceLabel, 4> face_labels() const;
    bool focused() const;
    // A focus loss during the last poll, including a loss followed by an immediate regain.
    bool focus_interrupted() const;
    // iPadOS, iOS and Android: the app isn't in front (the system's "will enter the
    // background" until "did enter the foreground").
    // Nothing is presented meanwhile (the system allows no GPU work there);
    // the caller should stop its own drawing too. Always false elsewhere.
    bool in_background() const;
    // Whether a keyboard or mouse was used after the last touch of the screen (HandsAt).
    bool keyboard_in_hand() const;
    // Whether the system has said since the last call that it is short of memory (a phone or tablet): what isn't needed
    // now should be given back, or it ends other apps, and in the background this one.
    bool take_low_memory();
    // The most pictures a second the game shows (0: as many as the screen does). An Android phone's screen can then run
    // at that rate, or at a multiple of it (GameActivity.java). Nothing elsewhere.
    void set_picture_rate(int rate);
    // Run as the app leaves the front, or the system ends it, before the system may stop it (which it does without
    // another word): what is only in memory is written there. Inside poll().
    void set_background_step(std::function<void()> step);
    // Whether the menu is open and whether the game stands still, once a pass: the mouse pointer goes out of the
    // picture while a controller is played, and the screen may go dark over a game left paused.
    void set_attended(bool in_menu, bool paused);
    // The monitor's refresh rate, exact where the driver provides a fraction. Zero when unknown or headless.
    DisplayRefresh refresh_fraction() const;
    // The same as the pictures' own times show it, once some seconds of them were seen (low latency, vsync and
    // VK_KHR_present_wait); refresh_fraction() else.
    DisplayRefresh measured_refresh() const;
    float refresh_rate() const;
    // The size a picture of this shape (and height in lines, for integer scaling) is shown at in the window (or the
    // headless target) as it is now, by the picture's scaling: what a pass before the present scales to.
    VkExtent2D shown_extent(float aspect, uint32_t lines) const;
    // The actual picture's viewport in drawable pixels, empty before the first present.
    VkRect2D presented_picture_rect() const;
    void set_input_thresholds(unsigned stick, unsigned trigger, unsigned deadzone, bool circular = false);
    void set_stick_response(unsigned curve, bool swap);
    void set_rumble_strength(unsigned percent);
    // Linux: controllers that are connected but that this account may not read, by name (looked for again at most
    // every three seconds). None elsewhere, nor while another controller works.
    const std::vector<std::string>& refused_pads();
    uint32_t pad_buttons(int place) const;
    // That controller's right stick (as right_stick, which is whichever controller's is pushed furthest).
    void pad_right_stick(int place, float& x, float& y) const;
    // A place's controller whole (-1: every controller together, the sticks pushed furthest).
    PadState pad_state(int place) const;
    // -1: the real Wii Remote used last, if there's one (merge_controllers).
    WiiRemoteState wii_remote(int place) const;
    // Every controller together (-1): whether that remote is the one played (its buttons, pointer, stick
    // and motion; the others' buttons count too), or lies idle while the others and the mouse play.
    bool wii_remote_leads() const;
    // A place's motion readings since the last call (its accelerometer and gyroscope, turned on
    // when it has them), oldest first; -1: the real Wii Remote played, else the first other controller with them.
    std::vector<MotionReading> take_motion(int place);
    // Drain into reusable storage, retaining up to `limit` of the newest valid readings.
    void take_motion(int place, std::vector<MotionReading>& out, size_t limit);
    // The mouse wheel's notches turned since the last call (away from the player: positive).
    float take_wheel();
    // A key by its SDL name ("X", "Space", "Left Shift"): a code for key_down,
    // or -1 if there's no such key. Whether it's held, as of the last poll
    // (never, headless).
    // (The mouse's middle and side buttons and the wheel's steps are keys here too: mouse_key.)
    int key_code(const char* name) const;
    bool key_down(int code) const;
    // Every key at once, by code: the keyboard as of the last poll, or null without the focus
    // (or headless), when no key is held. For a caller looking at many keys each pass, as
    // key_down asks for the window's focus each time.
    const bool* keys_down(int& count) const;
    // The right stick, -1 to 1 each way (y up), dead zone removed.
    void right_stick(float& x, float& y) const;
    // If the mouse moved over the window since the last poll: where, over the
    // picture last presented, -1 to 1 each way (y up; beyond 1 off the picture).
    // One that left the window points past the edge it left by (mouse_off_window).
    bool mouse_moved(float& x, float& y) const;
    // The primary finger, projected into the same picture coordinates as the mouse.
    bool touch(float& x, float& y) const;
    // The controller drawn over the picture (Options::native_touch): the fingers on it aren't touch()'s.
    TouchControls& touch_controls();
    // A phone's or tablet's own motion sensors, on while the controls on its
    // screen are shown and no controller is connected: then take_motion(0)
    // gives their readings. Called once a pass; false on a computer.
    bool device_motion();
    // Relative motion in window coordinates from the current poll, consumed once.
    bool take_mouse_delta(float& x, float& y);
    void set_mouse_delta_middle_only(bool on);
    // One request per focused, non-repeating F9 press, consumed by the caller.
    bool take_screenshot_request();
    void request_screenshot();  // (the menu's: F12, where no control has it)
    // Rumble, on or off: on every controller, or on the one at a place.
    void rumble(bool on);
    void rumble_pad(int place, bool on);
    // The console's two bands' amplitudes (0 to 1: the low band to the controller's heavy motor, the high band to
    // its light one), each scaled by the strength setting.
    void rumble_pad(int place, float low, float high);
    // Show a frame of RGBA8 pixels, at `aspect` (displayed width / height);
    // `lines`: the console picture's height in its own pixels (whole
    // multiples and the CRT's raster go by it). Black around it.
    void present(uint32_t width, uint32_t height, const uint8_t* rgba, float aspect, uint32_t lines);
    // A sized buffer must contain the complete frame. An incomplete frame leaves the previous picture visible.
    void present(uint32_t width, uint32_t height, std::span<const uint8_t> rgba, float aspect, uint32_t lines);
    // Show an image drawn on this display's GPU (in TRANSFER_SRC_OPTIMAL
    // layout, with sampled usage and a colour view, its work submitted to the
    // same queue before this call), the same way. It's left as it was given.
    // The display keeps the handles for present_again: the image must stay
    // alive, in that layout, until the next present, present_image, or release_present_image.
    // `enlarged`: what the picture was to be enlarged to first, filtered (and its values written as an sRGB format writes
    // them): that one's place in the window. Where enlarges_itself() is true it is drawn there in one step, else by way of
    // such a picture.
    // Returns true when the display accepted the picture for presentation.
    bool present_image(VkImage image, VkImageView view, uint32_t width, uint32_t height, float aspect, uint32_t lines,
                       const Enlarged& enlarged = {});
    // Whether a picture of this size, itself an enlarged one, needs nothing on its way to the window but to be drawn there: no
    // anti-aliasing, upscaling or CRT, and no whole multiples of its pixels.
    bool enlarges_itself(uint32_t width, uint32_t height, float aspect, uint32_t lines) const;
    // An image as present_image takes them, enlarged: in the same layout, the display's own, until the next picture.
    const Image& enlarge(VkImage image, VkImageView view, const Enlarged& to);
    // Whether present_image would go through at once. With vsync's low latency mode it waits until the last picture is on
    // the screen: that wait can be made here instead, `wait_us` of it at a time, and the controls read in between.
    bool last_picture_shown(uint32_t wait_us);
    // Wait for the display to finish sampling a borrowed image and drop its handles before the owner destroys it.
    // Pass no image to release whichever borrowed image was shown last.
    void release_present_image(VkImage image = VK_NULL_HANDLE);
    // Show the last picture again (for a menu over a paused game). Not
    // counted in frame_times().
    void present_again();
    // The intervals between new pictures presented (present and
    // present_image), over the last 20 s (frame_times.hpp).
    const FrameTimes& frame_times() const;
    // Start a fresh interval at the next new picture while retaining the previous timing samples.
    void break_frame_interval();
    // Fullscreen's mode, when it isn't the desktop's (or why it couldn't be
    // even): for the log. Empty otherwise.
    const std::string& mode_note() const;
    // Since the last call: frames presented and the time spent waiting to
    // present them (for the previous one to reach the screen, and for a
    // swapchain image): with vsync, mostly the wait for the display.
    struct PresentStats {
        uint32_t presents = 0;
        double wait_ms = 0;  // in all
    };
    PresentStats take_present_stats();
    Gpu& gpu();
    // After host::DeviceLost: a new graphics device, and all the display draws with made again on it. The window, the
    // controllers and the input stay. Everything made on gpu() must have been destroyed before; gpu() is then the new
    // one. Ends the program with the reason where there is no device to be had.
    void renew_device();
    // Before renew_device, where the driver may be away for longer (being updated): lets go of the lost device and waits
    // until a card can be drawn with again. The window stays, answers, and can be closed. `step` is run some hundred times
    // a second, with how often no card was there yet, and ends the wait by giving false. Without a window, which nobody
    // could close, 90 seconds at most.
    enum class CardWait { Back, Closed, None };
    CardWait wait_for_card(const std::function<bool(unsigned none_yet)>& step);
    // Headless: the last frame presented, as RGBA8 at the target's size.
    std::vector<uint8_t> read_back();
    const std::string& device_name() const;
    // FSR 1 needs compute shaders on the queue that draws.
    bool fsr_available() const;

    // The picture's settings, from the next present.
    void set_picture(const Picture& p);
    const Picture& picture() const;
    bool fullscreen() const;
    void set_fullscreen(bool on);
    // True once after the window entered or left full screen, however it did
    // (F11, Alt+Enter, the menu, the window manager): for saving the setting.
    bool take_fullscreen_changed();
    // Where the window is, for the next start: in full screen, minimised or maximized, the place and size it had
    // before. False (and nothing changed) headless, or where it never stood on the desktop.
    bool window_geometry(int& x, int& y, uint32_t& width, uint32_t& height, bool& maximized) const;
    // Run `step` (one pass of the caller's loop, without polling) while the window is being moved or resized: Windows
    // holds poll() for as long as the mouse holds the title bar or an edge, and the game stood still with it.
    void set_live_resize(std::function<void()> step);
    // The displays connected, by name, and moving the window to one (empty: the main one).
    std::vector<std::string> monitors() const;
    struct MonitorMode {
        int width = 0, height = 0;
        uint32_t refresh_millihertz = 0;
    };
    struct Monitor {
        std::string name;
        bool primary = false;
        uint32_t content_scale_percent = 0;
        std::optional<MonitorMode> desktop, current;
        std::optional<std::array<int, 4>> bounds, usable_bounds;
    };
    struct MonitorInventory {
        std::string driver, error;
        std::vector<Monitor> devices;
    };
    static MonitorInventory monitor_inventory();
    void move_to(const std::string& monitor);

    // For a UI drawn over the picture: the SDL window (SDL_Window*), the
    // window images' format and count. Null and 0 when headless.
    void* sdl_window() const;
    VkFormat swap_format() const;
    uint32_t swap_image_count() const;
    // Called with every SDL event (an SDL_Event*) before the display's own
    // handling; true: taken, the display ignores it.
    void set_event_hook(std::function<bool(const void* sdl_event)> hook);
    // Called inside each present's drawing (dynamic rendering into the window
    // image, after the picture), to draw over it.
    void set_overlay(std::function<void(VkCommandBuffer)> overlay);

private:
    void fullscreen_on(bool on, uint32_t display);  // (set_fullscreen and move_to: the mode chosen on that display)
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Before SDL starts (the display does this with the program's folder): a gamecontrollerdb.txt in
// `folder` (a UTF-8 path ending in its separator, as SDL_GetBasePath gives) is read as SDL starts.
// Its lines (SDL_GameControllerDB's, or a mapping tool's) give controllers SDL has no layout for
// one, so they can play. SDL_GAMECONTROLLERCONFIG_FILE in the environment, if set, wins. True if
// there is one.
bool use_controller_db(const char* folder);

// The window's pixel format, of those its surface offers: one that stores the picture's values as they
// are (UNORM: the picture is gamma-encoded already, and an _SRGB format would encode it again) in
// sRGB's colour space; 8 bits a channel where offered, else 10 or 16 (a display offering only those);
// failing those, the first in sRGB's colour space, else the first. UNDEFINED if none is offered.
// Android gave the window another surface to draw on: the next picture shown makes its images for that. Any thread
// (GameActivity's surfaceCreated calls it; SDL's events don't say it for sure).
void surface_replaced();

VkSurfaceFormatKHR choose_surface_format(const std::vector<VkSurfaceFormatKHR>& formats);

// The present mode, of those the surface offers: with vsync FIFO; without, on a variable-refresh
// display immediate (so the display keeps following the pictures), else mailbox (no tearing), else
// immediate, else FIFO after all.
VkPresentModeKHR present_mode(const std::vector<VkPresentModeKHR>& modes, bool vsync, bool variable_refresh);

// A controller's key (controllers() and the settings' choice), from `family` (its kind and serial,
// or its name where it has none) and a number telling identical ones apart: the number it had when
// last opened at the same SDL path (`path`: its USB port, where SDL gives one) if none of those
// `open` has it; else, where only one of its family is remembered and it is free, that one's number
// (the same controller on another port); else the lowest free (one without a serial, or among several
// remembered, skipping the remembered numbers). So two identical controllers without serials, unplugged
// and plugged in again in the other order, keep their places. `last_paths`: each key's path when last opened.
std::string controller_key(const std::string& family, const char* path, const std::vector<std::string>& open,
                           const std::map<std::string, std::string>& last_paths);

// Every controller together (place -1): each controller, and whose parts are played. A real Wii Remote
// (`remote`) is played, its pointer, stick and motion taken, while it's in use: used in the last
// kRemoteIdleNs, or more recently than every other controller and the keyboard and mouse
// (`others_used`), or nothing used at all yet. One lying idle no longer takes those from the others
// (the mouse aims, the others' motion is read); they're its own again as soon as it's used.
// Times are SDL_GetTicksNS's; 0: not used yet.
inline constexpr uint64_t kRemoteIdleNs = 5'000'000'000;
struct MergingPad { bool remote = false; uint64_t used = 0; bool motion = false; };
struct MergedControllers {
    int remote = -1;     // the real Wii Remote used last (-1: none)
    bool leads = false;  // and it's played
    int motion = -1;     // whose motion is read: the remote played, else the first other with sensors
};
MergedControllers merge_controllers(const std::vector<MergingPad>& pads, uint64_t others_used, uint64_t now);
// A real Wii Remote's sensors show it in hand: turning faster than about 30 degrees a second, or its
// acceleration over a quarter of gravity from where it last lay still (`rest`, which then follows it).
// One at rest reads under both, with its sensors' noise.
struct RemoteRest { bool known = false; float accel[3] = {0, 0, 0}; };
bool remote_moving(RemoteRest& rest, const MotionReading& now, bool gyro_sample = true);

// The mouse left a w x h window (pixels) from (x, y): it's taken to point past the window's edge
// nearest that, by a quarter of the picture's size (pic_w x pic_h) more, so off the picture
// however it's placed, as a Wii Remote pointed away from the screen.
void mouse_off_window(float& x, float& y, float w, float h, float pic_w, float pic_h);
// Whether a poll reports the mouse as moved (`moved`: it moved or left in this poll). A poll
// without the focus reports nothing but keeps it (`kept`) for the next poll with the focus.
bool mouse_report(bool focused, bool moved, bool& kept);

}  // namespace qilin::host
