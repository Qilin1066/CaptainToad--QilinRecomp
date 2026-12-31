// The window and presentation (display.hpp).
//
// Each present draws into the window's image (or, headless, the target)
// with dynamic rendering: black, then the picture through its look in the
// rectangle the scaling gives, then the overlay. Before that, the passes on the
// picture itself (post.hpp: SMAA, FSR 1), where the settings ask for them. One present is in flight at
// a time (the fence is waited for before the next is recorded), so the one
// descriptor set is rewritten for each.
#include "qilin/host/display.hpp"
#include "qilin/host/game_mode.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/refresh_meter.hpp"
#include "qilin/host/refresh_rate.hpp"
#include "qilin/host/rumble.hpp"
#include "qilin/host/touch.hpp"
#include "qilin/host/controller_history.hpp"
#include "qilin/host/analog.hpp"
#include <array>
#include <atomic>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "phone_parts.hpp"
#include "post.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/motion_clock.hpp"
#include "qilin/host/pacing.hpp"
#include "qilin/host/show_watch.hpp"
#include "qilin/host/twin_press.hpp"
#include "qilin/host/viewport.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/host/window_icon.hpp"
#include "qilin/host/window_place.hpp"
#include "qilin/rt/long_frame.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/program_name.hpp"
#include "shaders.inc"

#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <unistd.h>
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace qilin::host {

static void stay_beside_other_windows();

namespace {
struct GamepadButton {
    SDL_GamepadButton sdl;
    uint32_t bit;
};
static constexpr GamepadButton kGamepadButtons[] = {
    {SDL_GAMEPAD_BUTTON_DPAD_UP, kPadUp},         {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kPadDown},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kPadLeft},     {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kPadRight},
    {SDL_GAMEPAD_BUTTON_SOUTH, kPadA},            {SDL_GAMEPAD_BUTTON_EAST, kPadB},
    {SDL_GAMEPAD_BUTTON_WEST, kPadX},             {SDL_GAMEPAD_BUTTON_NORTH, kPadY},
    {SDL_GAMEPAD_BUTTON_START, kPadStart},        {SDL_GAMEPAD_BUTTON_BACK, kPadBack},
    {SDL_GAMEPAD_BUTTON_GUIDE, kPadGuide},        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kPadLB},
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kPadRB},  {SDL_GAMEPAD_BUTTON_LEFT_STICK, kPadL3},
    {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kPadR3},     {SDL_GAMEPAD_BUTTON_MISC1, kPadMisc},
    {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, kPadP1},   {SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, kPadP2},
    {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, kPadP3},   {SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, kPadP4},
    {SDL_GAMEPAD_BUTTON_TOUCHPAD, kPadTouchpad},
};

// Keep a completed squeeze for one update; a trigger still held uses
// the current pressure instead of the highest pressure seen this poll.
int sampled_trigger(SDL_Gamepad* pad, SDL_GamepadAxis axis, int peak) {
    const int current = SDL_GetGamepadAxis(pad, axis);
    return current > 0 ? current : peak;
}

bool accepts_event(const SDL_Event& event, SDL_WindowID window) {
    if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST)
        return event.window.windowID == window;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return event.key.windowID == window;
    case SDL_EVENT_TEXT_INPUT: return event.text.windowID == window;
    case SDL_EVENT_TEXT_EDITING: return event.edit.windowID == window;
    case SDL_EVENT_TEXT_EDITING_CANDIDATES: return event.edit_candidates.windowID == window;
    case SDL_EVENT_MOUSE_MOTION: return event.motion.windowID == window;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: return event.button.windowID == window;
    case SDL_EVENT_MOUSE_WHEEL: return event.wheel.windowID == window;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_CANCELED: return !event.tfinger.windowID || event.tfinger.windowID == window;
    default: return true;
    }
}

constexpr VkFormat kFrameFormat = VK_FORMAT_R8G8B8A8_UNORM;

std::atomic<bool> g_surface_replaced{false};

#if !defined(QILIN_IOS)
VkSurfaceKHR make_sdl_surface(VkInstance instance, void* window) {
    g_surface_replaced.store(false);  // (the one it is made on)
    VkSurfaceKHR s = VK_NULL_HANDLE;
    if (!SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, &s))
        die("cannot create a Vulkan surface for the window: %s. Install the newest graphics driver and start the computer again",
            SDL_GetError());
    return s;
}
// The same for a window whose surface was lost: null where it has none to give just now (Android takes the window away
// as the app goes to the background, often before SDL has said so, and gives another on the way back).
VkSurfaceKHR try_sdl_surface(VkInstance instance, SDL_Window* window) {
    g_surface_replaced.store(false);  // (the one it is made on)
    VkSurfaceKHR s = VK_NULL_HANDLE;
    return SDL_Vulkan_CreateSurface(window, instance, nullptr, &s) ? s : VK_NULL_HANDLE;
}
#else
// iPadOS and iOS: the window is a Metal one, and its surface is made from its
// layer here, so SDL never looks for a Vulkan library of its own (MoltenVK
// is linked in, and SDL's search would find volk's names first). A surface
// made again (recreate_surface) is the same view's.
SDL_MetalView g_metal_view = nullptr;
VkSurfaceKHR make_metal_surface(VkInstance instance, void* window) {
    if (!g_metal_view) g_metal_view = SDL_Metal_CreateView(static_cast<SDL_Window*>(window));
    if (!g_metal_view) die("cannot make a Metal view for the window: %s", SDL_GetError());
    VkMetalSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
    ci.pLayer = static_cast<const CAMetalLayer*>(SDL_Metal_GetLayer(g_metal_view));
    if (!ci.pLayer) die("the window's Metal view has no layer: %s", SDL_GetError());
    VkSurfaceKHR s = VK_NULL_HANDLE;
    check(vkCreateMetalSurfaceEXT(instance, &ci, nullptr, &s), "vkCreateMetalSurfaceEXT");
    return s;
}
#endif

void need_format(const Gpu& gpu, VkFormat f, VkFormatFeatureFlags want, const char* what) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &p);
    if ((p.optimalTilingFeatures & want) != want) die("%s: the GPU can't use format %d for that", what, static_cast<int>(f));
}

// The mouse's inputs that can be bound as keys are, at the end of SDL's scancodes (none is that high).
constexpr const char* kMouseKeys[] = {"Mouse Middle", "Mouse Back", "Mouse Forward", "Mouse WheelUp", "Mouse WheelDown"};
constexpr int kFirstMouseKey = SDL_SCANCODE_COUNT - int(std::size(kMouseKeys));
static_assert(kFirstMouseKey > 500);
constexpr SDL_MouseButtonFlags kMouseKeyButtons[] = {SDL_BUTTON_MMASK, SDL_BUTTON_X1MASK, SDL_BUTTON_X2MASK};

struct Push {
    float lines[2];
    float scanlines, mask;
    float rows[3][4];
    float power;
};

VkShaderModule module(const Gpu& gpu, const uint32_t* words, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = words;
    VkShaderModule m;
    check(vkCreateShaderModule(gpu.device, &ci, nullptr, &m), "vkCreateShaderModule");
    return m;
}

// What the display found and did (the controllers, the window), for the log: a player's report has it, where it only
// went to a console nobody saw.
void say(const char* format, ...) {
    char line[1024];
    va_list a;
    va_start(a, format);
    std::vsnprintf(line, sizeof line, format, a);
    va_end(a);
    note("%s", line);
}

// SDL asks Windows to keep the screen lit, not the computer awake, whose own count runs on: controllers don't stop it, and
// a laptop could go to sleep in the middle of a course. On the thread of SDL's own request, which this one takes in.
void stay_awake([[maybe_unused]] bool on) {
#if defined(_WIN32)
    SetThreadExecutionState(on ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);
#endif
}

// What SDL itself has to say (a controller it can't open, a display driver that fails): in the log with the rest, where
// it went to a console nobody saw. One said again and again is said once.
void SDLCALL log_sdl(void*, int, SDL_LogPriority, const char* message) {
    static std::mutex lock;
    static std::string last;
    {
        const std::lock_guard hold(lock);
        if (last == message) return;
        last = message;
    }
    say("SDL: %s", message);
}

#if defined(__linux__) && !defined(__ANDROID__)
// Controllers that are connected but that this account may not read, by name: SDL says nothing about such a one.
std::vector<std::string> unreadable_pads() {
    std::string list;
    if (std::FILE* const f = std::fopen("/proc/bus/input/devices", "r")) {  // (no size to read it by)
        char part[4096];
        for (size_t got; (got = std::fread(part, 1, sizeof part, f)) > 0;) list.append(part, got);
        std::fclose(f);
    }
    std::vector<std::string> names;
    for (const ListedPad& pad : listed_pads(list))
        if (access(("/dev/input/" + pad.event).c_str(), R_OK) != 0 && errno == EACCES) names.push_back(pad.name);
    return names;
}
#endif

// Every joystick SDL sees, and whether it knows its layout (a gamepad).
void list_controllers() {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&n);
    if (n == 0) say("controllers: none found (keyboard and mouse only). One plugged in later is picked up.");
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetJoystickNameForID(ids[i]);
        say("controllers: \"%s\" (vendor %04x, product %04x)%s", name ? name : "?", SDL_GetJoystickVendorForID(ids[i]),
            SDL_GetJoystickProductForID(ids[i]),
            SDL_IsGamepad(ids[i]) ? "" : ": SDL doesn't know its button layout, so it can't be used as a pad (its line in a "
                                         "gamecontrollerdb.txt next to the program gives it one)");
    }
    SDL_free(ids);
#if defined(__linux__) && !defined(__ANDROID__)
    // (One SDL reads another way, through its hidraw device, is in its list all the same.)
    if (n > 0) return;
    for (const std::string& name : unreadable_pads())
        say("controllers: \"%s\" is connected, but this account may not read it, so it isn't used (the steam-devices package "
            "has the udev rules that allow it)", name.c_str());
#endif
}

// Every display with its name as the settings keep it: SDL's, and where displays share one (two
// monitors of the same model), " (2)", " (3)" ... after the second's and later ones', so that each
// can be chosen (by its name alone, the first was always the one taken).
std::vector<std::pair<SDL_DisplayID, std::string>> named_displays(std::string* error = nullptr) {
    std::vector<std::pair<SDL_DisplayID, std::string>> out;
    std::vector<std::string> names;
    int n = 0;
    const std::unique_ptr<SDL_DisplayID, decltype(&SDL_free)> ids(SDL_GetDisplays(&n), SDL_free);
    if (ids) {
        names.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            const char* name = SDL_GetDisplayName(ids.get()[i]);
            names.emplace_back(name ? name : "");
        }
        number_display_names(names);
        out.reserve(names.size());
        for (std::size_t i = 0; i < names.size(); ++i) out.emplace_back(ids.get()[i], std::move(names[i]));
    } else if (error) *error = SDL_GetError();
    return out;
}

SDL_DisplayID display_named(const std::string& name) {
    if (name.empty()) return SDL_GetPrimaryDisplay();
    SDL_DisplayID found = 0;
    for (const auto& [id, named] : named_displays())
        if (!found && named == name) found = id;
    if (!found) {
        say("the settings' display \"%s\" isn't connected: using the main one", name.c_str());
        return SDL_GetPrimaryDisplay();
    }
    return found;
}

struct ControllerSelection {
    explicit ControllerSelection(uint64_t keyboard_and_mouse) : others_used(keyboard_and_mouse) {}

    void add(size_t index, MergingPad pad) {
        if (pad.remote) {
            if (remote < 0 || pad.used > remote_used) {
                remote = static_cast<int>(index);
                remote_used = pad.used;
                remote_motion = pad.motion;
            }
            return;
        }
        others_used = std::max(others_used, pad.used);
        if (pad.motion && (motion < 0 || pad.used > motion_used)) {
            motion = static_cast<int>(index);
            motion_used = pad.used;
        }
    }

    MergedControllers result(uint64_t now) const {
        // An event stamped later than this poll is fresh. Subtract only when the sample precedes it.
        const bool leads = remote >= 0 &&
                           (remote_used >= others_used ||
                            (remote_used && (remote_used >= now || now - remote_used < kRemoteIdleNs)));
        if (leads) return {remote, true, remote_motion ? remote : -1};
        return {remote, false, motion};
    }

    uint64_t others_used, remote_used = 0, motion_used = 0;
    int remote = -1, motion = -1;
    bool remote_motion = false;
};

}  // namespace

static bool motion_expired(uint64_t sample, uint64_t now);

struct Display::Impl {
    std::array<bool, SDL_SCANCODE_COUNT> tapped_keys{};
    std::array<bool, SDL_SCANCODE_COUNT> consumed_keys{};
    SDL_MouseButtonFlags consumed_mouse = 0;
    SDL_MouseButtonFlags touch_mouse_buttons = 0;
    SDL_MouseButtonFlags menu_mouse_buttons = 0;
    uint32_t menu_pad_buttons = 0;
    PrimaryTouch touch;
    TouchControls touch_controls;
#if defined(QILIN_ANDROID)
    PhoneRumble phone_rumble{say};
#endif
#if defined(QILIN_ANDROID) || defined(QILIN_IOS)
    PhoneMotion phone_motion{say};
#endif
    bool previous_focus = false;
    std::optional<bool> event_focus;
    std::array<bool, SDL_SCANCODE_COUNT> game_keys{};

    Options options;
    Picture picture;
    Colours colours;  // computed from the normalized picture settings
    SDL_Window* window = nullptr;
    Gpu gpu;
    Post post;  // SMAA and FSR 1 before the look
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swap_format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkSemaphore> rendered;  // one per swapchain image
    // Gpu::present_fences: each image's last present's fence, so that its `rendered` semaphore is
    // signalled again, or destroyed with the old swapchain, only once that present is done with it.
    // Without them (or once one doesn't come: bounded, then off) the device's idleness stands in.
    std::vector<VkFence> presented;
    bool present_fences = false;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    Buffer staging, readback;
    Image frame;      // the uploaded frame
    bool upload_pending = false;
    Image target;     // headless: what's presented
    bool need_rebuild = false;
    bool fullscreen_changed = false;  // (take_fullscreen_changed)
    bool vsync_built = true;  // the present mode the swapchain has: vsync's (FIFO) or not
    bool vrr_built = false;   // ... and chosen for a variable-refresh display (present_mode)
    bool modes_switchable = false;  // both modes on this swapchain: a present changes from one to the other
    VkPresentModeKHR free_present_mode = VK_PRESENT_MODE_FIFO_KHR;  // the one without vsync
    std::string swap_note;    // the swapchain as last said in the log
    ShowWatch watch;          // pictures that don't reach the window
    std::string last_answer = "nothing yet";  // why the last one didn't
    WindowPlace window_place;           // (window_geometry)
    SDL_DisplayID mode_display = 0;  // whose full screen mode was chosen (fullscreen_on)
    PointerRest pointer_rest;
    ScreenRest screen_rest;
    bool in_menu = false, paused = false;  // (set_attended)
    bool turning = false;  // the middle button turns the camera: the mouse's motion alone, its pointer where it was
    float turning_x = 0, turning_y = 0;  // (in the window)
    void follow_turning(bool focus);
    bool pointer_hidden = false, screen_may_sleep = false;
    std::thread::id loop_thread;
    bool app_watched = false;
    std::function<void()> on_background;  // set_background_step
    static bool SDLCALL app_event_watch(void* user, SDL_Event* event);
    void note_place();
    void stop_rumble();
    void rest();
    std::function<void()> live_step;  // set_live_resize
    bool in_live_step = false;
    SDL_EventFilter live_watch = nullptr;  // its event watch, once added
#if defined(QILIN_ANDROID)
    bool surface_suboptimal = false;
    VkSurfaceTransformFlagBitsKHR surface_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    std::chrono::steady_clock::time_point next_surface_check{};
#endif
    // iPadOS and Android: the app isn't in front (in the background, or the system's view
    // over it). Nothing is drawn or submitted then (in_background).
    bool surface_left = false;  // Android, back in front: the surface belongs to a window that is gone
    bool background = false;
    bool low_memory = false;  // take_low_memory
    // Rebuilds for a suboptimal swapchain since the window last changed size:
    // a few, then it is used as it is (a surface that stays suboptimal would
    // otherwise cost a rebuild, with a wait for the GPU, every frame).
    unsigned suboptimal_rebuilds = 0;
    FailingFor swapchain_refused;  // (build_swapchain)
    bool drawn_before = false;     // the window had a pixel format once, on this device or one before it
    unsigned surfaces_lost = 0;  // in a row, each within five seconds of the last
    std::chrono::steady_clock::time_point losing_since{};    // the first of them
    std::chrono::steady_clock::time_point surface_made{};    // the last time it was made again
    std::chrono::steady_clock::time_point surface_asked{}, surface_gone_since{};  // none to be had: last asked, since when
    std::chrono::steady_clock::time_point hidden_next{};  // minimised: the next present's time
    bool acquire_stuck = false;  // the last acquire got no image in time (show)
    // With vsync and VK_KHR_present_wait: each present has an id, and the next
    // frame waits until the one before is on screen, so at most one waits in
    // the queue (a frame less latency than a full FIFO queue). 0: none yet on
    // this swapchain.
    uint64_t present_id = 0, waitable_id = 0;
    // What last_picture_shown() found out of `waitable_id`: that it is on the screen, or that it has taken too long.
    struct Awaited {
        uint64_t id = 0;
        bool shown = false, late = false;
        std::chrono::steady_clock::time_point since{};
    } awaited;
    bool waits_for_last() const {
        return gpu.present_wait && vsync_built && picture.low_latency && waitable_id && !acquire_stuck;
    }
    PresentStats present_stats;
    uint32_t buttons = 0;
    struct Pad {
        SDL_Gamepad* pad = nullptr;
        SDL_JoystickID id = 0;
        std::string key;
        uint32_t tapped = 0;
        int trigger_tap_l = 0, trigger_tap_r = 0;
        uint32_t analog_held = 0;
        RumbleOutput rumble;
        uint32_t buttons = 0;
        float stick_x = 0, stick_y = 0;
        PadState state;
        struct BufferedMotion {
            uint64_t event_ns;
            MotionReading sample;
        };
        std::deque<BufferedMotion> motion;
        std::optional<uint64_t> last_motion_event;
        MotionReading pending;              // accelerometer and gyroscope arrive as separate events
        MotionClock motion_clock;
        uint64_t accel_event_ns = 0, gyro_event_ns = 0;
        bool accel_ready = false;
        WiiRemoteState wii;
        bool gyro = false;
        bool awaiting_release = false;
        LastPress press;
        bool pressed = false;  // a button seen since it was opened (said once; it has joined)
        uint64_t used = 0;     // when last in use (SDL_GetTicksNS; 0: not yet)
        RemoteRest rest;       // a real Wii Remote: where it last lay still
        WiiRemoteState::Dot aimed;  // and where it last pointed

        RemoteRest nunchuk_rest;
        bool nunchuk_accel_enabled = false;
        uint64_t motion_retry_at = 0;
        uint64_t nunchuk_event_ns = 0;

        bool fresh_motion(uint64_t now) const {
            return state.motion && last_motion_event && !motion_expired(*last_motion_event, now);
        }

        WiiRemoteState remote_state(uint64_t now) const {
            WiiRemoteState result = wii;
            if (motion_expired(nunchuk_event_ns, now)) std::fill_n(result.nunchuk_accel, 3, 0.0f);
            return result;
        }

        void reset_motion() {
            motion.clear();
            last_motion_event.reset();
            pending = {};
            motion_clock = {};
            accel_event_ns = gyro_event_ns = nunchuk_event_ns = 0;
            accel_ready = false;
            rest = nunchuk_rest = {};
            std::fill_n(wii.nunchuk_accel, 3, 0.0f);
        }
        uint32_t consumed_buttons = 0, menu_tapped = 0;
    };
    std::vector<Pad> pads;                // every controller, as opened
    uint64_t next_pad_scan = 0;
    std::set<SDL_JoystickID> unopenable_pads;  // SDL lists them but won't open them: said once
    bool pad_topology_changed = false;
    HandsAt hands;
    uint64_t others_used = 0;  // the keyboard and mouse: when last in use
    uint64_t polled = 0;       // the last poll (SDL_GetTicksNS)
    // Every controller together: which real Wii Remote is played, and whose motion is read (pad indices; -1: none).
    MergedControllers merged() const {
        ControllerSelection selection(others_used);
        const uint64_t now = SDL_GetTicksNS();
        for (size_t i = 0; i < pads.size(); ++i) {
            const Pad& p = pads[i];
            selection.add(i, {p.wii.present, p.used, p.fresh_motion(now)});
        }
        return selection.result(polled);
    }
    std::vector<std::string> refused;  // (Linux: refused_pads)
    uint64_t refused_at = 0;
    unsigned stick_threshold = 50, trigger_threshold = 50, stick_deadzone = 25, rumble_strength = 100;
    bool circular_sticks = false;
    unsigned stick_curve = 100;
    bool swap_sticks = false;
    std::array<std::string, 4> selected;
    std::vector<std::string> joined;   // in the order each first had a button pressed
    ControllerPaths last_paths;
    bool controller_history_warned = false;
    bool log_input = false;    // TOAD_INPUT_LOG: every change of the buttons
    uint32_t logged = 0;

    // Every controller is played with: the first SDL lists can be a virtual pad or a wheel's base.
    void refresh_motion_sensors(Pad& entry, uint64_t now, bool remapped = false) {
        bool retry = false;
        const auto enable = [&](SDL_SensorType sensor, bool wanted) {
            if (!wanted || !SDL_GamepadHasSensor(entry.pad, sensor)) return false;
            if (SDL_GamepadSensorEnabled(entry.pad, sensor) ||
                SDL_SetGamepadSensorEnabled(entry.pad, sensor, true)) return true;
            retry = true;
            return false;
        };
        const bool gyro = enable(SDL_SENSOR_GYRO, true);
        const bool motion = enable(SDL_SENSOR_ACCEL, entry.wii.present || gyro);
        const bool nunchuk = entry.wii.present && SDL_GamepadHasSensor(entry.pad, SDL_SENSOR_ACCEL_L);
        const bool nunchuk_accel = enable(SDL_SENSOR_ACCEL_L, nunchuk);
        if (remapped || gyro != entry.gyro || motion != entry.state.motion ||
            nunchuk_accel != entry.nunchuk_accel_enabled || nunchuk != entry.wii.nunchuk) entry.reset_motion();
        if (motion && !entry.state.motion) say("controllers: its motion sensors are on");
        entry.gyro = entry.wii.motion_plus = gyro;
        entry.state.motion = motion;
        entry.wii.nunchuk = nunchuk;
        entry.nunchuk_accel_enabled = nunchuk_accel;
        entry.motion_retry_at = retry ? now + 1000 : 0;
    }

    void open_pad(SDL_JoystickID id) {
        for (const Pad& p : pads)
            if (p.id == id) return;
        SDL_Gamepad* pad = SDL_OpenGamepad(id);
        if (!pad) {
            // Said once per controller: the scan asks again every second (a pad another program holds for
            // itself filled the log with a line a second).
            if (unopenable_pads.insert(id).second)
                say("controllers: can't open \"%s\": %s", SDL_GetGamepadNameForID(id) ? SDL_GetGamepadNameForID(id) : "?", SDL_GetError());
            return;
        }
        char guid[33]{};
        SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid, sizeof guid);
        const bool native_wii = SDL_GetGamepadVendor(pad) == 0x057e &&
                                (SDL_GetGamepadProduct(pad) == 0x0306 || SDL_GetGamepadProduct(pad) == 0x0330) &&
                                SDL_GetNumGamepadTouchpads(pad) > 0;
        const char* identity = SDL_GetGamepadSerial(pad);
        // SDL's Wii GUID changes with the extension. Its Bluetooth identity stays the same.
        std::string key = native_wii ? "wii:s:" : std::string(guid) + ":s:";
        if (native_wii && (!identity || !*identity)) {
            identity = SDL_GetGamepadPath(pad);
            key = "wii:p:";
        }
        if (!identity || !*identity) { identity = SDL_GetGamepadName(pad); key = std::string(guid) + ":n:"; }
        // Hex keeps serials/paths safe in the ini format, including #, commas and spaces.
        constexpr char hex[] = "0123456789abcdef";
        if (identity) for (const unsigned char* at = reinterpret_cast<const unsigned char*>(identity); *at; ++at) {
            key += hex[*at >> 4]; key += hex[*at & 15];
        }
        std::vector<std::string> open;
        for (const Pad& existing : pads) open.push_back(existing.key);
        const char* path = SDL_GetGamepadPath(pad);
        const std::string token = path && *path ? controller_path_fingerprint(path) : std::string();
        key = controller_key(key, token.c_str(), open, last_paths);
        if (!token.empty()) last_paths[key] = token;
        Pad entry;
        entry.pad = pad; entry.id = id; entry.key = key;
        // Motion sensors (a DualSense or DualShock 4, a Switch Pro Controller, Joy-Cons, the
        // iPad's game controllers that have them): on, for the Wii Remote's motion.
        entry.wii.present = native_wii;
        refresh_motion_sensors(entry, SDL_GetTicks());
        entry.pressed = std::find(joined.begin(), joined.end(), key) != joined.end();
        pads.push_back(std::move(entry));
        pad_topology_changed = true;
        const char* name = SDL_GetGamepadName(pad);
        say("controllers: \"%s\" connected (press a button to check it)", name ? name : "a controller");
    }
    void close_pad(SDL_JoystickID id) {
        for (size_t i = 0; i < pads.size(); ++i)
            if (pads[i].id == id) {
                const char* name = SDL_GetGamepadName(pads[i].pad);
                say("controllers: \"%s\" disconnected", name ? name : "the controller");
                SDL_RumbleGamepad(pads[i].pad, 0, 0, 0);
                SDL_CloseGamepad(pads[i].pad);
                pads.erase(pads.begin() + static_cast<std::ptrdiff_t>(i));
                pad_topology_changed = true;
                return;
            }
    }
    void close_disconnected_pads() {
        for (size_t i = pads.size(); i > 0;) {
            --i;
            if (!SDL_GamepadConnected(pads[i].pad)) close_pad(pads[i].id);
        }
    }

    void remember_bound_controllers() {
        if (options.controller_history.empty()) return;
        for (const Pad& pad : pads) {
            if (std::find(selected.begin(), selected.end(), pad.key) == selected.end()) continue;
            const auto remembered = last_paths.find(pad.key);
            if (remembered == last_paths.end()) continue;
            if (!remember_controller_path(options.controller_history, pad.key, remembered->second) && !controller_history_warned) {
                say("controllers: could not save the controller binding history");
                controller_history_warned = true;
            }
        }
    }

    void refresh_gamepads(bool force_scan) {
        close_disconnected_pads();
        if (force_scan || SDL_GetTicks() >= next_pad_scan) open_all_pads();
        // A remove and add can describe the same controller changing modes.
        // Give it a chance to reclaim its identity before filling vacancies.
        if (!pad_topology_changed) return;
        pad_topology_changed = false;
        remember_bound_controllers();
        fill_automatic_places();
        update_player_lights();
    }

    void open_all_pads() {
        next_pad_scan = SDL_GetTicks() + 1000;
        int n = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n; ++i) open_pad(ids[i]);
            // A controller gone is forgotten: plugged in again, it is a new one.
            std::erase_if(unopenable_pads, [&](SDL_JoystickID gone) { return std::find(ids, ids + n, gone) == ids + n; });
            SDL_free(ids);
        }
    }
    void update_player_lights() {
        std::array<Pad*, 4> assigned{};
        for (size_t place = 0; place < assigned.size(); ++place)
            assigned[place] = pad_at(static_cast<int>(place));
        for (const Pad& pad : pads)
            if (std::find(assigned.begin(), assigned.end(), &pad) == assigned.end())
                SDL_SetGamepadPlayerIndex(pad.pad, -1);
        for (size_t place = 0; place < assigned.size(); ++place)
            if (assigned[place]) SDL_SetGamepadPlayerIndex(assigned[place]->pad, static_cast<int>(place));
    }

    void fill_automatic_places() {
        const auto automatic = [&](const std::string& key) {
            return std::find(selected.begin(), selected.end(), key) == selected.end();
        };
        const auto find_pad = [&](const std::string& key) {
            return std::find_if(pads.begin(), pads.end(), [&](const Pad& pad) { return pad.key == key; });
        };
        auto places = std::count(selected.begin(), selected.end(), std::string{});
        size_t first_waiting = 0;
        while (first_waiting != joined.size() && places > 0) {
            if (automatic(joined[first_waiting])) --places;
            ++first_waiting;
        }
        // Keep connected pads in place, and give each hole to the first waiting pad.
        for (size_t slot = 0; slot < first_waiting; ++slot) {
            if (!automatic(joined[slot]) || find_pad(joined[slot]) != pads.end()) continue;
            const auto waiting = std::find_if(joined.begin() + first_waiting, joined.end(), [&](const std::string& key) {
                return automatic(key) && find_pad(key) != pads.end();
            });
            if (waiting == joined.end()) break;
            joined[slot] = std::move(*waiting);
            joined.erase(waiting);
        }
    }

    void join_pad(const Pad& pad) {
        if (std::find(joined.begin(), joined.end(), pad.key) == joined.end()) joined.push_back(pad.key);
        fill_automatic_places();
        update_player_lights();
    }
    Pad* pad_at(int place) {
        if (place < 0 || place >= static_cast<int>(selected.size())) return nullptr;
        const std::string* key = &selected[static_cast<size_t>(place)];  // (not a copy: a pass asks for each place twice)
        // Saved bindings can contain duplicates. The first explicit port owns the pad.
        if (!key->empty() && std::find(selected.begin(), selected.begin() + place, *key) != selected.begin() + place)
            return nullptr;
        if (key->empty()) {
            // The automatic places take the controllers that joined, in order, past those chosen.
            int automatic = 0;
            for (int p = 0; p < place; ++p) automatic += selected[static_cast<size_t>(p)].empty();
            for (const std::string& joined_key : joined) {
                if (std::find(selected.begin(), selected.end(), joined_key) != selected.end()) continue;
                if (automatic-- == 0) { key = &joined_key; break; }
            }
        }
        if (key->empty()) return nullptr;
        for (Pad& pad : pads) if (pad.key == *key) return &pad;
        return nullptr;
    }

    float stick_x = 0, stick_y = 0;
    float wheel = 0;  // notches since take_wheel
    bool moved = false;
    bool focus_interrupted = false;
    bool screenshot_requested = false;
    bool moved_unfocused = false;  // (seen while another window had the focus: reported when it's back)
    float mouse_x = 0, mouse_y = 0;  // window pixels
    float mouse_dx = 0, mouse_dy = 0;
    bool mouse_delta_middle_only = false;
    VkRect2D pointer_picture{};  // the picture's place, last present
    bool pointer_reproject = false;

    void set_pointer_picture(const VkRect2D& rect) {
        pointer_reproject |= rect.offset.x != pointer_picture.offset.x || rect.offset.y != pointer_picture.offset.y ||
                             rect.extent.width != pointer_picture.extent.width || rect.extent.height != pointer_picture.extent.height;
        pointer_picture = rect;
    }
    std::function<bool(const void*)> hook;
    std::function<void(VkCommandBuffer)> overlay;

    // The picture's drawing.
    VkShaderModule vert = VK_NULL_HANDLE;
    VkShaderModule fragments[2] = {};  // by Look
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    VkFormat pipeline_format = VK_FORMAT_UNDEFINED;
    VkPipeline pipelines[6] = {};  // by Look, then with the player's own colours; the plain ones that write sRGB

    // What was shown last, for present_again.
    VkImage last_image = VK_NULL_HANDLE;  // null: the uploaded frame
    VkImageView last_view = VK_NULL_HANDLE;
    Enlarged last_enlarged;
    uint32_t last_w = 0, last_h = 0, last_lines = 0;
    float last_aspect = 16.0f / 9.0f;
    bool shown_any = false;
    bool headless_pixels_ready = false;
    bool readback_current = false;
    FrameTimes times;
    std::string mode_note;  // what fullscreen chose, and why (even_mode)
    mutable DisplayRefresh refresh_cache;
    mutable uint64_t check_refresh_at = 0;
    mutable RefreshMeter refresh_meter;
    std::chrono::steady_clock::time_point last_new{};  // when the last new picture was presented
    bool counting = false;                            // last_new is set
    void count_new() {  // a new picture was presented
        const auto now = std::chrono::steady_clock::now();
        if (counting) times.add(std::chrono::duration<double, std::milli>(now - last_new).count());
        else times.break_sequence();
        last_new = now, counting = true;
    }

    void make_device();
    void drop_device(bool lost);
    // The lost device's, until there is another: with the last one the system unloads the driver, and a thread of the
    // driver's own that is still ending then runs into code that is gone (seen in one of four runs of render_test).
    VkInstance lost_instance = VK_NULL_HANDLE;
    bool show(VkImage src, VkImageView view, uint32_t sw, uint32_t sh, float aspect, uint32_t lines, const Enlarged& enlarge_to = {});
    bool one_step(VkExtent2D target, VkExtent2D picture_size, float aspect, uint32_t lines) const;
    void enlarge(VkImage src, VkImageView view, const Enlarged& to);  // into `enlarged`; nothing in flight
    void sample(VkSampler sampler, VkImageView view);              // the look's source
    Image enlarged;
    void show_pixels(uint32_t width, uint32_t height, const uint8_t* rgba, std::size_t size, float aspect, uint32_t lines);

    void make_drawing() {
        vert = module(gpu, kPresentVert, sizeof kPresentVert);
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 1;
        sli.pBindings = &b;
        check(vkCreateDescriptorSetLayout(gpu.device, &sli, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        check(vkCreatePipelineLayout(gpu.device, &pli, nullptr, &layout), "vkCreatePipelineLayout");
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 1;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &size;
        check(vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &dpool), "vkCreateDescriptorPool");
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout;
        check(vkAllocateDescriptorSets(gpu.device, &ai, &set), "vkAllocateDescriptorSets");
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &linear), "vkCreateSampler");
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &nearest), "vkCreateSampler");
    }

    void destroy_pipelines() {
        for (VkPipeline& p : pipelines) {
            if (p) vkDestroyPipeline(gpu.device, p, nullptr);
            p = VK_NULL_HANDLE;
        }
    }

    void set_pipeline_format(VkFormat format) {
        if (format == pipeline_format) return;
        destroy_pipelines();
        pipeline_format = format;
        look_pipeline(picture.look == Look::crt, colours.own);
    }

    VkPipeline look_pipeline(bool crt_enabled, bool own_colours, bool encode = false) {
        VkPipeline& pipeline = pipelines[encode ? 4 + own_colours : crt_enabled + 2 * own_colours];
        if (pipeline) return pipeline;
        VkShaderModule& frag = fragments[crt_enabled];
        if (!frag)
            frag = crt_enabled ? module(gpu, kCrtFrag, sizeof kCrtFrag) : module(gpu, kPlainFrag, sizeof kPlainFrag);
        VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = frag;
        stages[1].pName = "main";
        const VkBool32 values[] = {own_colours, encode};
        const VkSpecializationMapEntry entries[] = {{0, 0, sizeof values[0]}, {1, sizeof values[0], sizeof values[1]}};
        const VkSpecializationInfo constants{2, entries, sizeof values, values};
        stages[1].pSpecializationInfo = &constants;
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &att;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &pipeline_format;
        VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        pci.stageCount = 2;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &ds;
        pci.layout = layout;
        check(vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipeline), "vkCreateGraphicsPipelines");
        return pipeline;
    }

    void destroy_views() {
        for (VkImageView v : swap_views) vkDestroyImageView(gpu.device, v, nullptr);
        swap_views.clear();
    }

    // The window's surface is gone (the display driver restarted, the window
    // moved to a display another adapter drives): a new one, and a swapchain
    // on it at the next present.
    // Waits for `fences` (some of `presented`) to be signalled: false, and the fences no longer used,
    // if they aren't within a second (a driver that never signals them).
    bool wait_presented(const VkFence* fences, uint32_t n) {
        if (!present_fences || n == 0) return false;
        const VkResult r = vkWaitForFences(gpu.device, n, fences, VK_TRUE, 1'000'000'000);
        if (r == VK_SUCCESS) return true;
        if (r != VK_TIMEOUT) check(r, "vkWaitForFences");
        present_fences = false;
        say("display: a present's fence never came: presents are no longer fenced");
        return false;
    }
    // Every present done with its semaphores (before they or the swapchain go).
    void wait_all_presented() { wait_presented(presented.data(), uint32_t(presented.size())); }
    // One signalled fence for each of `n` images.
    void make_present_fences(size_t n) {
        if (!present_fences) return;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (; presented.size() > n; presented.pop_back()) vkDestroyFence(gpu.device, presented.back(), nullptr);
        while (presented.size() < n) check(vkCreateFence(gpu.device, &fi, nullptr, &presented.emplace_back()), "vkCreateFence");
    }

    // Leaves no surface (and the next picture asks again) while the window has none to give.
    void recreate_surface() {
        const auto now = std::chrono::steady_clock::now();
        const bool left = std::exchange(surface_left, false);
        if (surface && !left) {
            // Seconds since the last: another loss, not the same one again (each used to count for the whole run
            // until a picture was shown, and a display driver restarting takes some seconds: five tries went at once).
            if (now - surface_made > std::chrono::seconds(5)) surfaces_lost = 0;
            if (!surfaces_lost++) losing_since = now;
            if (surfaces_lost > 5) {
                if (now - losing_since > std::chrono::seconds(30))
                    give_up_drawing("the window's surface", "the window's Vulkan surface was lost again and again for half a minute: the display driver may have stopped");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        check(vkDeviceWaitIdle(gpu.device), "vkDeviceWaitIdle before surface recreation");
        wait_all_presented();
        destroy_views();
        if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        if (surface) vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
        need_rebuild = true;
        suboptimal_rebuilds = 0;
        waitable_id = 0, awaited = {};
#if defined(QILIN_IOS)
        surface = make_metal_surface(gpu.instance, window);
#else
        surface = try_sdl_surface(gpu.instance, window);
        if (!surface) {
            // (Asked again after a second's break, the time starts anew: the game stood still in the background.)
            if (now - surface_asked > std::chrono::seconds(1)) surface_gone_since = now;
            surface_asked = now;
            if (now - surface_gone_since > std::chrono::seconds(10))
                give_up_drawing("the window's surface", "the window's Vulkan surface was lost and can't be made again: %s", SDL_GetError());
            return;
        }
#endif
        VkBool32 can = VK_FALSE;
        const VkResult supports = vkGetPhysicalDeviceSurfaceSupportKHR(gpu.physical, gpu.family, surface, &can);
        if (supports == VK_ERROR_SURFACE_LOST_KHR) {  // (gone again already, as when an app is left while it comes back: asked for at the next picture)
            vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
            if (now - surface_asked > std::chrono::seconds(1)) surface_gone_since = now;
            surface_asked = now;
            if (now - surface_gone_since > std::chrono::seconds(10)) give_up_drawing("the window's surface", "the window's Vulkan surface is lost again as soon as it is made");
            return;
        }
        check(supports, "vkGetPhysicalDeviceSurfaceSupportKHR");
        if (!can)
            give_up_drawing("the window's surface", "%s can't show the window any more (it is on a display another graphics adapter drives?)",
                            gpu.name.c_str());
        surface_made = std::chrono::steady_clock::now();
        if (!left && surfaces_lost <= 6)
            say(surfaces_lost < 6 ? "the window's surface was lost: made again" : "the window's surface keeps being lost: trying for half a minute");
    }

    // Minimised, nothing is shown and a present returns at once: wait as a
    // 59.94 Hz display would, so the main loop doesn't spin (the menu is
    // otherwise paced by the display).
    void wait_hidden() {
        constexpr auto kPeriod = std::chrono::nanoseconds(16'683'350);
        const auto now = std::chrono::steady_clock::now();
        hidden_next += kPeriod;
        if (hidden_next <= now) hidden_next = now + kPeriod;  // do not burst through missed ticks
        std::this_thread::sleep_until(hidden_next);
    }

    bool surface_ready(VkResult result, const char* operation) {
        if (result == VK_ERROR_SURFACE_LOST_KHR) {
            recreate_surface();
            return false;
        }
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_INCOMPLETE) {
            need_rebuild = true;
            return false;
        }
        check(result, operation);
        return true;
    }

    // The surface offers nothing to draw with. For a window that was drawn in before (its display unplugged, the driver
    // being changed) this picture isn't shown and the next asks again, for ten seconds of asking, as for images
    // refused; it ended the game at the first.
    bool nothing_offered(const char* what) {
        if (!drawn_before) die("%s", what);
        if (swapchain_refused.failed(std::chrono::steady_clock::now()) > std::chrono::seconds(10)) give_up_drawing("the window's surface", "%s", what);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));  // (nothing else paces the pictures meanwhile)
        return false;
    }

    VkExtent2D surface_extent(const VkSurfaceCapabilitiesKHR& caps) const {
        int w = 0, h = 0;
        if (!SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) return {};
        if (caps.currentExtent.width != UINT32_MAX) return caps.currentExtent;
        const auto within = [](int v, uint32_t least, uint32_t most) { return std::clamp(static_cast<uint32_t>(v), least, most); };
        return {within(w, caps.minImageExtent.width, caps.maxImageExtent.width),
                within(h, caps.minImageExtent.height, caps.maxImageExtent.height)};
    }

#if defined(QILIN_ANDROID)
    bool check_suboptimal_surface() {
        // Android can keep reporting SUBOPTIMAL while its compositor handles rotation.
        // Recheck the surface at a bounded rate in case its size or transform settled
        // after the last build and SDL has no further window event for it.
        const auto now = std::chrono::steady_clock::now();
        if (now < next_surface_check) return true;
        next_surface_check = now + std::chrono::milliseconds(250);

        VkSurfaceCapabilitiesKHR caps;
        if (!surface_ready(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu.physical, surface, &caps),
                           "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) return false;
        const VkExtent2D current = surface_extent(caps);
        need_rebuild = caps.currentTransform != surface_transform ||
                       current.width != surface_size.width || current.height != surface_size.height;
        return true;
    }
    VkExtent2D surface_size{};  // the surface's as the swapchain was made (`extent` may be it turned)
#endif

    bool build_swapchain() {
        need_rebuild = true;
        if (!surface) {
            recreate_surface();
            if (!surface) return false;
        }
        VkSurfaceCapabilitiesKHR caps;
        if (!surface_ready(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu.physical, surface, &caps),
                           "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) return false;
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return nothing_offered("the window's surface can't be drawn into");
        uint32_t n = 0;
        if (!surface_ready(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu.physical, surface, &n, nullptr), "vkGetPhysicalDeviceSurfaceFormatsKHR")) return false;
        if (!n) return nothing_offered("the window's surface offers no pixel format");
        std::vector<VkSurfaceFormatKHR> formats(n);
        if (!surface_ready(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu.physical, surface, &n, formats.data()), "vkGetPhysicalDeviceSurfaceFormatsKHR")) return false;
        if (!n) return nothing_offered("the window's surface offers no pixel format");
        formats.resize(n);
        VkSurfaceFormatKHR chosen = choose_surface_format(formats);
        // Keep the overlay format when available to avoid rebuilding its pipeline.
        // Only in the colour space chosen (else the plain one): the first entry with the format could
        // be its HDR10 or extended-range one, and the whole picture was shown in the wrong colours.
        if (overlay && swap_format != VK_FORMAT_UNDEFINED && chosen.format != swap_format) {
            for (VkColorSpaceKHR space : {chosen.colorSpace, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}) {
                const auto current = std::find_if(formats.begin(), formats.end(), [&](const auto& format) {
                    return format.format == swap_format && format.colorSpace == space;
                });
                if (current != formats.end()) {
                    chosen = *current;
                    break;
                }
            }
        }
        swap_format = chosen.format, drawn_before = true;
        need_format(gpu, swap_format, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, "the window's pixel format");
        extent = surface_extent(caps);
#if defined(QILIN_ANDROID)
        surface_size = extent;
#endif
        if (!extent.width || !extent.height) return false;  // minimised
        uint32_t mn = 0;
        if (!surface_ready(vkGetPhysicalDeviceSurfacePresentModesKHR(gpu.physical, surface, &mn, nullptr), "vkGetPhysicalDeviceSurfacePresentModesKHR")) return false;
        if (!mn) return nothing_offered("the window's surface offers no present mode");
        std::vector<VkPresentModeKHR> modes(mn);
        if (!surface_ready(vkGetPhysicalDeviceSurfacePresentModesKHR(gpu.physical, surface, &mn, modes.data()), "vkGetPhysicalDeviceSurfacePresentModesKHR")) return false;
        if (!mn) return nothing_offered("the window's surface offers no present mode");
        modes.resize(mn);
        const VkPresentModeKHR free_mode = present_mode(modes, false, picture.variable_refresh);
        const VkPresentModeKHR mode = present_mode(modes, picture.vsync, picture.variable_refresh);
        vsync_built = picture.vsync, vrr_built = picture.variable_refresh;
        // Both modes on one swapchain where the driver can switch between them at a present
        // (VK_EXT_swapchain_maintenance1, which present_fences stands for): turning vsync off and on
        // made the swapchain again each time, a wait for the whole GPU and a picture lost; now the next
        // present says the mode.
        uint32_t least_images = caps.minImageCount;
        modes_switchable = false;
        VkPresentModeKHR both[2] = {mode, mode == VK_PRESENT_MODE_FIFO_KHR ? free_mode : VK_PRESENT_MODE_FIFO_KHR};
        if (present_fences && free_mode != VK_PRESENT_MODE_FIFO_KHR && vkGetPhysicalDeviceSurfaceCapabilities2KHR) {
            const auto query = [&](VkPresentModeKHR asked, uint32_t& images, std::vector<VkPresentModeKHR>* compatible) {
                VkSurfacePresentModeEXT which{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT};
                which.presentMode = asked;
                VkPhysicalDeviceSurfaceInfo2KHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &which};
                info.surface = surface;
                VkPresentModeKHR listed[16];
                VkSurfacePresentModeCompatibilityEXT compat{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT};
                compat.presentModeCount = 16;
                compat.pPresentModes = listed;
                VkSurfaceCapabilities2KHR caps2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &compat};
                if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(gpu.physical, &info, &caps2) != VK_SUCCESS) return false;
                images = caps2.surfaceCapabilities.minImageCount;
                if (compatible) compatible->assign(listed, listed + std::min<uint32_t>(compat.presentModeCount, 16));
                return true;
            };
            std::vector<VkPresentModeKHR> compatible;
            uint32_t first = 0, second = 0;
            if (query(both[0], first, &compatible) && std::find(compatible.begin(), compatible.end(), both[1]) != compatible.end() &&
                query(both[1], second, nullptr)) {
                modes_switchable = true;
                least_images = std::max({least_images, first, second});
            }
        }
        VkSwapchainPresentModesCreateInfoEXT switchable{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT};
        switchable.presentModeCount = 2;
        switchable.pPresentModes = both;
        VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        if (modes_switchable) sci.pNext = &switchable;
        sci.surface = surface;
        sci.minImageCount = least_images;
        if (caps.maxImageCount && sci.minImageCount > caps.maxImageCount) sci.minImageCount = caps.maxImageCount;
        if (sci.minImageCount < (caps.maxImageCount ? caps.maxImageCount : UINT32_MAX)) ++sci.minImageCount;
        sci.imageFormat = chosen.format;
        sci.imageColorSpace = chosen.colorSpace;
        sci.imageExtent = extent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        // Android's compositor turns the picture to the screen (an identity
        // pre-transform): the game doesn't draw it rotated, and with the
        // surface's own currentTransform (a phone's 90 degrees in landscape)
        // it was shown sideways and stretched. The desktops' is identity.
        sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                               : caps.currentTransform;
        // The surface's size is told as its own transform turns it on some drivers, with the window's size the other way
        // round: an identity pre-transform's picture is the window's shape.
        constexpr VkSurfaceTransformFlagsKHR kTurned = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
                                                       VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR |
                                                       VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
        int w = 0, h = 0;
        if (sci.preTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && (caps.currentTransform & kTurned) &&
            SDL_GetWindowSizeInPixels(window, &w, &h) && w > 0 && h > 0 && (w > h) != (extent.width > extent.height) &&
            extent.height <= caps.maxImageExtent.width && extent.width <= caps.maxImageExtent.height)
            std::swap(extent.width, extent.height), sci.imageExtent = extent;
        // A pre-transform other than the surface's own makes Android answer every acquire and
        // present with VK_SUBOPTIMAL_KHR: it is what is wanted, so that answer asks for no
        // rebuild (each one waits for the GPU: three hitches after every rotation or resume), unless
        // the surface has really changed (check_suboptimal_surface).
        if (sci.preTransform != caps.currentTransform) suboptimal_rebuilds = 3;
#if defined(QILIN_ANDROID)
        surface_transform = caps.currentTransform;
        surface_suboptimal = sci.preTransform != caps.currentTransform;
        next_surface_check = {};
#endif
        // Opaque, where the surface has it (not every one does: some Android ones only inherit).
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
            for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                                  VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
                if (caps.supportedCompositeAlpha & a) {
                    sci.compositeAlpha = a;
                    break;
                }
        sci.presentMode = mode;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = swapchain;
        check(vkDeviceWaitIdle(gpu.device), "vkDeviceWaitIdle before swapchain recreation");
        VkSwapchainKHR next = VK_NULL_HANDLE;
        VkResult made = vkCreateSwapchainKHR(gpu.device, &sci, nullptr, &next);
        if (made != VK_SUCCESS && modes_switchable && made != VK_ERROR_SURFACE_LOST_KHR && made != VK_ERROR_OUT_OF_DATE_KHR) {
            // (A driver that lists the modes as compatible and then refuses them together: one mode, as before.)
            // The old one is retired by the failed call, and a retired swapchain can't be oldSwapchain.
            modes_switchable = false;
            sci.pNext = nullptr;
            wait_all_presented();
            destroy_views();
            if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
            sci.oldSwapchain = VK_NULL_HANDLE;
            made = vkCreateSwapchainKHR(gpu.device, &sci, nullptr, &next);
        }
        free_present_mode = free_mode;
        wait_all_presented();
        // oldSwapchain is retired even when vkCreateSwapchainKHR fails.
        destroy_views();
        if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        waitable_id = 0, awaited = {};
        // Some drivers refuse one while the screen changes mode, another program holds it full screen or
        // the graphics memory is full: this picture isn't shown, and the next asks again, for ten
        // seconds of asking. (It ended the game at the first.)
        if (made == VK_ERROR_INITIALIZATION_FAILED || made == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR || out_of_memory(made)) {
            if (swapchain_refused.failed(std::chrono::steady_clock::now()) > std::chrono::seconds(10)) check(made, "vkCreateSwapchainKHR");
            std::this_thread::sleep_for(std::chrono::milliseconds(16));  // (nothing else paces the pictures meanwhile)
            return false;
        }
        if (!surface_ready(made, "vkCreateSwapchainKHR")) return false;
        swapchain_refused.worked();
        swapchain = next;
        if (!surface_ready(vkGetSwapchainImagesKHR(gpu.device, swapchain, &n, nullptr), "vkGetSwapchainImagesKHR")) return false;
        if (!n) return false;
        swap_images.resize(n);
        if (!surface_ready(vkGetSwapchainImagesKHR(gpu.device, swapchain, &n, swap_images.data()), "vkGetSwapchainImagesKHR")) return false;
        if (!n) return false;
        swap_images.resize(n);
        for (VkImage im : swap_images) {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = im;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = swap_format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView v;
            check(vkCreateImageView(gpu.device, &vci, nullptr, &v), "vkCreateImageView");
            swap_views.push_back(v);
        }
        for (VkSemaphore s : rendered) vkDestroySemaphore(gpu.device, s, nullptr);
        rendered.resize(n);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto& s : rendered) check(vkCreateSemaphore(gpu.device, &si, nullptr, &s), "vkCreateSemaphore");
        make_present_fences(n);
        set_pipeline_format(swap_format);
        acquire_stuck = false;
        need_rebuild = false;
        // In the log whenever it isn't as last said (but for the size, which a dragged edge changes all the time).
        const char* const names[] = {"immediate", "mailbox", "FIFO", "relaxed FIFO"};
        char line[160];
        std::snprintf(line, sizeof line, "format %d, colour space %d, %s%s, %u images, alpha %d", int(swap_format), int(chosen.colorSpace),
                      uint32_t(mode) < 4 ? names[mode] : "another mode", modes_switchable ? " (switchable)" : "", n, int(sci.compositeAlpha));
        if (swap_note != line) {
            swap_note = line;
            say("the window's images: %ux%u, %s", extent.width, extent.height, line);
        }
        return true;
    }

    // A picture that didn't get to the window, and why: said once it has lasted (show_watch.hpp).
    bool missed(const char* why) {
        last_answer = why;
        if (const std::string line = watch.missed(std::chrono::steady_clock::now(), last_answer); !line.empty()) say("%s", line.c_str());
        return false;
    }

    // The picture's place in a target this size: see Scaling.
    VkRect2D place(VkExtent2D size, float aspect, uint32_t lines) const {
        if (picture.scaling == Scaling::stretch) return {{0, 0}, size};
        const auto r = picture_viewport(size.width, size.height, aspect, picture.scaling == Scaling::integer ? lines : 0, lines);
        return {{static_cast<int32_t>(r.x), static_cast<int32_t>(r.y)}, {r.w, r.h}};
    }

    // Before a frame's commands, with nothing in flight: the passes before the
    // look made ready for this picture and size, and the look's source set.
    void prepare(VkImageView view, uint32_t sw, uint32_t sh, const VkRect2D& r) {
        // FSR where the picture is shown larger than it is: at whole multiples its pixels are the point.
        const bool fsr = picture.fsr && picture.scaling != Scaling::integer &&
                         post.fsr_upscales(sw, sh, r.extent.width, r.extent.height);
        const Post::Result shown = post.prepare(view, sw, sh, picture.smaa, fsr, r.extent.width, r.extent.height, picture.sharpness);
        sample(picture.smooth || picture.look == Look::crt ? linear : nearest, shown.view);
    }

    // Record: the source ready to sample (uploading the frame if it's ours),
    // the passes on it, then the drawing into dst, left in final_layout.
    void record(VkImage dst, VkImageView dst_view, VkExtent2D dst_size, VkImageLayout final_layout, float aspect, uint32_t lines,
                VkImage src, const VkRect2D& r, bool encode) {
        Transitions change;  // with the next pass's: one stop of the GPU, not one an image
        if (src) {  // drawn by the caller: wait for it
            change.add(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        } else if (upload_pending) {
            transition(cmd, frame.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {frame.width, frame.height, 1};
            vkCmdCopyBufferToImage(cmd, staging.buffer, frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            change.add(frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        post.record(cmd, change);
        change.add(dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        change.record(cmd);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = dst_view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const bool fills_target = r.offset.x == 0 && r.offset.y == 0 &&
                                  r.extent.width == dst_size.width && r.extent.height == dst_size.height;
        color.loadOp = fills_target ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, dst_size};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        const VkViewport vp{float(r.offset.x), float(r.offset.y), float(r.extent.width), float(r.extent.height), 0, 1};
        const VkRect2D whole{{0, 0}, dst_size};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &whole);
        const bool crt_enabled = picture.look == Look::crt;
        encode = encode && !crt_enabled;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, look_pipeline(crt_enabled, colours.own, encode));
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        // (Every look's shader names the constants, so all have to be given them, though the plain one uses none.)
        Push p{};
        if (crt_enabled || colours.own) {
            if (picture.crt_lines) lines = picture.crt_lines;
            const auto raster_width = lines ? float(std::clamp(rounded_raster_width(lines, aspect), 1.0, double{UINT32_MAX}))
                                            : vp.width;
            p = {{raster_width, lines ? float(lines) : vp.height}, picture.scanlines, picture.mask, {}, colours.power};
            std::memcpy(p.rows, colours.rows, sizeof p.rows);
        }
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        if (overlay) {
            const VkViewport full{0, 0, float(dst_size.width), float(dst_size.height), 0, 1};
            vkCmdSetViewport(cmd, 0, 1, &full);
            overlay(cmd);
        }
        vkCmdEndRendering(cmd);
        change.add(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, final_layout);
        if (src != VK_NULL_HANDLE)  // back as the caller gave it
            change.add(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        change.record(cmd);
    }
};

VkPresentModeKHR present_mode(const std::vector<VkPresentModeKHR>& modes, bool vsync, bool variable_refresh) {
    const auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
    if (vsync) return VK_PRESENT_MODE_FIFO_KHR;  // (every driver has it)
    // Mailbox shows the newest picture at each refresh of a display running at its full rate, so a
    // variable-refresh one stopped following the game: uneven pictures on the display meant to make them even.
    if (variable_refresh && has(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (has(VK_PRESENT_MODE_MAILBOX_KHR)) return VK_PRESENT_MODE_MAILBOX_KHR;
    if (has(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    return VK_PRESENT_MODE_FIFO_KHR;
}

VkSurfaceFormatKHR choose_surface_format(const std::vector<VkSurfaceFormatKHR>& formats) {
    const auto rank = [](const VkSurfaceFormatKHR& f) {
        if (f.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return 0;
        switch (f.format) {
            case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R8G8B8A8_UNORM: return 4;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return 3;
            case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 1;  // (pale)
            default: return 2;
        }
    };
    VkSurfaceFormatKHR chosen{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    int best = -1;
    for (const VkSurfaceFormatKHR& f : formats)
        if (const int r = rank(f); r > best || (r == best && r == 4)) chosen = f, best = r;  // (8-bit: the last listed, as before)
    return chosen;
}

static bool configure_controller_db(const char* folder, bool report) {
    if (!folder) return false;
    const std::string path = std::string(folder) + "gamecontrollerdb.txt";
    if (!SDL_GetPathInfo(path.c_str(), nullptr)) return false;
    if (SDL_getenv("SDL_GAMECONTROLLERCONFIG_FILE")) return true;  // (the environment's, which SDL reads itself)
    SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE, path.c_str());
    if (report) say("controllers: layouts from %s too", path.c_str());
    return true;
}

bool use_controller_db(const char* folder) { return configure_controller_db(folder, true); }

std::vector<Display::ControllerDevice> Display::controller_inventory(std::string& error) {
    std::vector<ControllerDevice> result;
    error.clear();
    if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, "1");
        configure_controller_db(SDL_GetBasePath(), false);
    }
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        error = SDL_GetError();
        return result;
    }
    struct GamepadReference { ~GamepadReference() { SDL_QuitSubSystem(SDL_INIT_GAMEPAD); } };
    const GamepadReference reference;
    int count = 0;
    const std::unique_ptr<SDL_JoystickID, decltype(&SDL_free)> ids(SDL_GetJoysticks(&count), SDL_free);
    if (!ids) {
        error = SDL_GetError();
        return result;
    }
    result.reserve(static_cast<size_t>(count));
    std::vector<std::string> names;
    names.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        const SDL_JoystickID id = ids.get()[i];
        ControllerDevice device;
        const char* name = SDL_GetJoystickNameForID(id);
        names.emplace_back(name ? name : "");
        device.vendor = SDL_GetJoystickVendorForID(id);
        device.product = SDL_GetJoystickProductForID(id);
        device.virtual_device = SDL_IsJoystickVirtual(id);
        device.mapped = SDL_IsGamepad(id);
        if (device.mapped) {
            if (const char* type = SDL_GetGamepadStringForType(SDL_GetGamepadTypeForID(id))) device.mapping = type;
            const std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> pad(SDL_OpenGamepad(id), SDL_CloseGamepad);
            if (pad) {
                const auto p = SDL_GetGamepadProperties(pad.get());
                device.capabilities = ControllerCapabilities{
                    SDL_GetNumGamepadTouchpads(pad.get()), SDL_GamepadHasSensor(pad.get(), SDL_SENSOR_GYRO),
                    SDL_GamepadHasSensor(pad.get(), SDL_SENSOR_ACCEL),
                    SDL_GetBooleanProperty(p, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false),
                };
            } else {
                device.problem = SDL_GetError();
            }
        }
        result.push_back(std::move(device));
    }
    number_display_names(names, "Controller");
    for (size_t i = 0; i < names.size(); ++i) result[i].name = std::move(names[i]);
    return result;
}

std::string controller_key(const std::string& family, const char* path, const std::vector<std::string>& open,
                           const std::map<std::string, std::string>& last_paths) {
    const auto unused = [&](const std::string& key) { return std::find(open.begin(), open.end(), key) == open.end(); };
    const auto key_family = [](std::string_view key) -> std::string_view {
        const auto split = key.rfind(':');
        if (split == key.npos) return {};
        const auto index = key.substr(split + 1);
        if (index.empty() || index.find_first_not_of("0123456789") != index.npos) return {};
        return key.substr(0, split);
    };
    const auto model_end = family.find(':');
    const auto model = std::string_view(family).substr(0, model_end == family.npos ? 0 : model_end + 1);
    const auto identity = std::string_view(family).substr(model.size());
    const auto anonymous = [&](std::string_view identifier) {
        return identifier.starts_with("n:") || (model == "wii:" && identifier.starts_with("p:"));
    };
    const bool known_serial = identity.starts_with("s:");
    const std::string* remembered = nullptr;
    unsigned remembered_count = 0;
    for (const auto& [key, last] : last_paths) {
        if (key_family(key) == family) {
            remembered = &key;
            ++remembered_count;
        }
    }
    if (path && *path) {
        const auto same_path = [path](std::string_view last) {
#if defined(_WIN32)
            // SDL's Windows HID paths can vary in ASCII case. Preserve case on POSIX.
            const std::string_view current(path);
            const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
            return std::equal(last.begin(), last.end(), current.begin(), current.end(),
                              [&](char a, char b) { return lower(a) == lower(b); });
#else
            return last == path;
#endif
        };
        const auto other_serial = [&](const auto& entry) {
            const auto saved = key_family(entry.first);
            return saved != family && saved.starts_with(model) && saved.substr(model.size()).starts_with("s:") &&
                   same_path(entry.second);
        };
        const bool allow_compatible = !model.empty() &&
            (!known_serial || !std::any_of(last_paths.begin(), last_paths.end(), other_serial));
        const std::string* match = nullptr;
        unsigned best_rank = 0;
        unsigned matches = 0;
        for (const auto& [key, last] : last_paths) {
            const auto saved = key_family(key);
            if (saved.empty() || !same_path(last)) continue;
            unsigned rank = 0;
            if (saved == family) {
                rank = last == path ? 3 : 2;
            } else if (allow_compatible && saved.starts_with(model) &&
                       (anonymous(identity) || anonymous(saved.substr(model.size())))) {
                rank = 1;
            }
            if (rank == 0 || rank < best_rank) continue;
            if (rank > best_rank) {
                best_rank = rank;
                matches = 0;
            }
            match = &key;
            ++matches;
        }
        // Equal matches cannot identify a device. An occupied match also
        // cannot be reassigned to a different controller on the same path.
        if (matches == 1 && unused(*match)) return *match;
    }

    // The only remembered controller of its family keeps its key on a new port or Bluetooth path, even
    // if its saved slot number is not zero: a player's chosen controller still matches. With a serial that
    // is the same device; without one it is, unless a twin arrives first while the remembered one is away,
    // and then the two keep their own numbers (and paths) from the next time on.
    if (remembered_count == 1 && unused(*remembered)) return *remembered;

    // Unknown paths among several remembered twins, and duplicate serials, get an unreserved key.
    const bool reserve_paths = anonymous(identity) || remembered_count > 1;
    const std::string numbered = family + ":";
    for (unsigned index = 0;; ++index) {
        std::string key = numbered + std::to_string(index);
        if (unused(key) && (!reserve_paths || !last_paths.contains(key))) return key;
    }
}

// SDL sensor wall-clock times use SDL_GetTicksNS, unlike the device timestamps.
static bool motion_expired(uint64_t sample, uint64_t now) {
    return now > sample && now - sample > 1'000'000'000;
}

bool remote_moving(RemoteRest& rest, const MotionReading& now, bool gyro_sample) {
    const auto length = [](float x, float y, float z) { return std::sqrt(x * x + y * y + z * z); };
    const bool usable = std::isfinite(now.accel[0]) && std::isfinite(now.accel[1]) && std::isfinite(now.accel[2]);
    const bool moved = usable && rest.known &&
                       length(now.accel[0] - rest.accel[0], now.accel[1] - rest.accel[1], now.accel[2] - rest.accel[2]) > 2.5f;
    if (usable && (moved || !rest.known)) {
        std::copy(now.accel, now.accel + 3, rest.accel);
        rest.known = true;
    }
    return moved || (gyro_sample && length(now.gyro[0], now.gyro[1], now.gyro[2]) > 0.5f);
}

MergedControllers merge_controllers(const std::vector<MergingPad>& pads, uint64_t others_used, uint64_t now) {
    ControllerSelection selection(others_used);
    for (size_t i = 0; i < pads.size(); ++i) selection.add(i, pads[i]);
    return selection.result(now);
}

void mouse_off_window(float& x, float& y, float w, float h, float pic_w, float pic_h) {
    const float left = x, right = w - x, top = y, bottom = h - y;
    const float nearest = std::min({left, right, top, bottom});
    // (Dragged out with a button held, SDL followed it outside: it stays as far as it went.)
    if (nearest == left) x = std::min(x, -pic_w / 4);
    else if (nearest == right) x = std::max(x, w + pic_w / 4);
    else if (nearest == top) y = std::min(y, -pic_h / 4);
    else y = std::max(y, h + pic_h / 4);
}

bool mouse_report(bool focused, bool moved, bool& kept) {
    if (!focused) {
        kept = kept || moved;
        return false;
    }
    const bool report = moved || kept;
    kept = false;
    return report;
}

// The graphics device, the window's surface and everything the display draws with. The window is there already.
void Display::Impl::make_device() {
    if (!window) {
        gpu = Gpu::create({}, false);
        if (!picture_size_fits(options.width, options.height, gpu.properties.limits.maxImageDimension2D))
            die("the headless frame size %u x %u is invalid for this graphics device", options.width, options.height);
        target = Image::create(gpu, options.width, options.height, kFrameFormat,
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    } else {
#if defined(QILIN_IOS)
        static const char* const ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
        gpu = Gpu::create(ext, true, make_metal_surface, window, &surface);
#else
        Uint32 n = 0;
        const char* const* ext = SDL_Vulkan_GetInstanceExtensions(&n);
        if (!ext) die("SDL has no Vulkan surface support here: %s", SDL_GetError());
        gpu = Gpu::create(std::span(ext, n), true, make_sdl_surface, window, &surface);
#endif
    }
    need_format(gpu, kFrameFormat, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
                "frames");
    make_drawing();
    post.create(gpu);
    present_fences = window && gpu.present_fences;
    if (window) {
        // An overlay still needs a format when there is no drawable extent.
        const auto from = std::chrono::steady_clock::now();
        for (int asked = 0; swap_format == VK_FORMAT_UNDEFINED && ask_format_again(drawn_before, asked, std::chrono::steady_clock::now() - from); ++asked) {
            if (asked) std::this_thread::sleep_for(std::chrono::milliseconds(16));
            build_swapchain();
        }
        if (swap_format == VK_FORMAT_UNDEFINED) die("the window's surface did not provide a pixel format");
    }
    else set_pipeline_format(kFrameFormat);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = gpu.family;
    check(vkCreateCommandPool(gpu.device, &pci, nullptr, &pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(gpu.device, &cai, &cmd), "vkAllocateCommandBuffers");
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    check(vkCreateSemaphore(gpu.device, &si, nullptr, &acquired), "vkCreateSemaphore");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(gpu.device, &fi, nullptr, &done), "vkCreateFence");
}

// All of it given back. `lost`: the device is gone, and nothing is waited for or asked of it.
void Display::Impl::drop_device(bool lost) {
    if (gpu.device) {
        vkDeviceWaitIdle(gpu.device);
        staging.destroy(gpu);
        readback.destroy(gpu);
        frame.destroy(gpu);
        target.destroy(gpu);
        enlarged.destroy(gpu);
        post.destroy();
        destroy_pipelines();
        vkDestroySampler(gpu.device, linear, nullptr);
        vkDestroySampler(gpu.device, nearest, nullptr);
        vkDestroyDescriptorPool(gpu.device, dpool, nullptr);
        vkDestroyPipelineLayout(gpu.device, layout, nullptr);
        vkDestroyDescriptorSetLayout(gpu.device, set_layout, nullptr);
        vkDestroyShaderModule(gpu.device, vert, nullptr);
        for (VkShaderModule m : fragments) vkDestroyShaderModule(gpu.device, m, nullptr);
        if (!lost) wait_all_presented();
        for (VkFence f : presented) vkDestroyFence(gpu.device, f, nullptr);
        for (VkSemaphore s : rendered) vkDestroySemaphore(gpu.device, s, nullptr);
        vkDestroySemaphore(gpu.device, acquired, nullptr);
        vkDestroyFence(gpu.device, done, nullptr);
        vkDestroyCommandPool(gpu.device, pool, nullptr);
        destroy_views();
        if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
    }
    if (surface) vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
#if defined(QILIN_IOS)
    if (g_metal_view) SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
#endif
    if (lost && gpu.instance) lost_instance = std::exchange(gpu.instance, VK_NULL_HANDLE);  // (kept at a second call: wait_for_card's was the first)
    gpu.destroy();
    // What make_device() makes anew, and what was shown with it.
    for (VkShaderModule* m : {&vert, &fragments[0], &fragments[1]}) *m = VK_NULL_HANDLE;
    linear = nearest = VK_NULL_HANDLE;
    dpool = VK_NULL_HANDLE, set = VK_NULL_HANDLE, layout = VK_NULL_HANDLE, set_layout = VK_NULL_HANDLE;
    presented.clear(), rendered.clear(), swap_images.clear();
    acquired = VK_NULL_HANDLE, done = VK_NULL_HANDLE, pool = VK_NULL_HANDLE, cmd = VK_NULL_HANDLE;
    swapchain = VK_NULL_HANDLE, surface = VK_NULL_HANDLE;
    swap_format = pipeline_format = VK_FORMAT_UNDEFINED;
    extent = VkExtent2D{};
    present_id = waitable_id = 0, awaited = {};
    last_image = VK_NULL_HANDLE, last_view = VK_NULL_HANDLE;
    shown_any = counting = upload_pending = headless_pixels_ready = readback_current = acquire_stuck = need_rebuild = false;
    suboptimal_rebuilds = surfaces_lost = 0;
    swapchain_refused.worked();  // (the next surface has its own ten seconds)
}

Display::Display(const Options& options) : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    d.options = options;
    set_picture(options.picture);
    if (!options.headless) {
        // Controllers work whichever window has the focus (the game is often
        // started from a console, which may keep it).
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, "1");
#if defined(QILIN_ANDROID)
        // Without it SDL lets a window that can be resized turn with the phone, whatever the app's manifest says: held
        // upright, the game was a strip across the middle.
        SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
        // By default SDL stops this thread inside SDL_PollEvent for as long as the app is in the background, before it has
        // handed over the events that say so: nothing was saved, and the game's own threads ran on.
        SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
#endif
        SDL_SetHint(SDL_HINT_APP_NAME, app_title());  // what the system's sound mixer and the like call it
        use_controller_db(SDL_GetBasePath());
        SDL_SetLogOutputFunction(log_sdl, nullptr);
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
#if defined(__linux__) && !defined(QILIN_ANDROID)
            die("the game finds no desktop to open its window on: %s. Start it from the desktop (X11 or Wayland), not from a text console "
                "or over ssh", SDL_GetError());
#else
            die("SDL can't start: %s", SDL_GetError());
#endif
        d.log_input = qilin::rt::env_switch("TOAD_INPUT_LOG");  // (TOAD_INPUT_LOG=0 turned it on: any value did)
        list_controllers();
        d.last_paths = load_controller_paths(options.controller_history);
        d.open_all_pads();  // those already connected (not only the ones SDL announces later)
        const SDL_DisplayID on = display_named(options.monitor);
        // The window at its size, or smaller where the display can't hold it (a 1366x768 laptop at
        // 125% or 150%, whose desktop is 1093x614 or 911x512 in the window's units): it was made
        // 1280x720 there, its title bar and an edge off the screen. Its shape kept, nine tenths of
        // what the display has free (less the taskbar or the menu bar) at most.
        uint32_t window_w = options.width, window_h = options.height;
        // The first window of all, where windows are measured in pixels: as large as the desktop's scale makes everything
        // else (on a 4K screen at 200% it was the size of a matchbox).
#if defined(_WIN32)
        const bool in_pixels = true;
#else
        const char* const driver = SDL_GetCurrentVideoDriver();
        const bool in_pixels = driver && std::string_view(driver) == "x11";
#endif
        if (options.first_size && in_pixels)
            if (const float scale = SDL_GetDisplayContentScale(on); scale > 1 && scale <= 4)
                window_w = uint32_t(std::lround(float(window_w) * scale)), window_h = uint32_t(std::lround(float(window_h) * scale));
        // Where it was last left, if a display still shows that corner and the window's middle, and
        // the monitor setting doesn't name another display; else centred on the display.
        bool placed = false;
        if (options.x != Options::kCentered && options.y != Options::kCentered) {
            const SDL_Point corner{options.x, options.y};
            const SDL_Point middle{options.x + int(options.width / 2), options.y + int(options.height / 2)};
            const SDL_DisplayID at = SDL_GetDisplayForPoint(&corner);
            placed = at != 0 && at == SDL_GetDisplayForPoint(&middle) && (options.monitor.empty() || at == on);
            // (Larger than the display is now, its resolution or scale changed since: as a window with no place yet.)
            SDL_Rect room{};
            if (placed && SDL_GetDisplayUsableBounds(at, &room) && (int64_t(options.width) > room.w || int64_t(options.height) > room.h))
                placed = false;
        }
        if (SDL_Rect free_area{}; !placed && SDL_GetDisplayUsableBounds(on, &free_area)) {
            const WindowSize fitting = window_fitting(window_w, window_h, free_area.w, free_area.h);
            window_w = fitting.width, window_h = fitting.height;
        }
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, options.title);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, window_w);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, window_h);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, placed ? options.x : int(SDL_WINDOWPOS_CENTERED_DISPLAY(on)));
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, placed ? options.y : int(SDL_WINDOWPOS_CENTERED_DISPLAY(on)));
#if defined(QILIN_IOS)
        // The whole screen, always (the status bar hidden with it), its
        // surface from a Metal layer (make_metal_surface).
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
#else
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
#if defined(QILIN_ANDROID)  // without the system's bars over the picture, as on an iPad
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
#else
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, options.fullscreen);
#endif
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, options.maximized && !options.fullscreen);
#endif
        d.window = SDL_CreateWindowWithProperties(props);
        SDL_DestroyProperties(props);
        if (!d.window) die("can't open a window: %s. The graphics driver may be missing or have stopped: install its newest version and start the "
                           "computer again", SDL_GetError());
        d.window_place = {.x = options.x, .y = options.y, .width = options.width, .height = options.height,
                   .maximized = options.maximized, .known = options.x != Options::kCentered && options.y != Options::kCentered};
        d.note_place();
        d.loop_thread = std::this_thread::get_id();
        d.app_watched = SDL_AddEventWatch(Impl::app_event_watch, &d);
        stay_awake(true);
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
#if defined(__linux__)
        // (Windows takes it from the program file, a Mac from the app.)
        if (std::vector<uint8_t> icon = window_icon(64); SDL_Surface* const s = SDL_CreateSurfaceFrom(64, 64, SDL_PIXELFORMAT_RGBA32, icon.data(), 64 * 4)) {
            SDL_SetWindowIcon(d.window, s);
            SDL_DestroySurface(s);
        }
#endif
        // A window dragged down to a few pixels left the settings menu unusable in it.
        SDL_SetWindowMinimumSize(d.window, 320, 180);
#endif
    }
    d.make_device();
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)  // (there: the whole screen, always)
    if (d.window && options.fullscreen) set_fullscreen(true);  // created borderless: now the mode that shows frames evenly
#endif
    d.previous_focus = focused();
}

Display::~Display() {
    Impl& d = *impl_;
    d.drop_device(false);
    while (!d.pads.empty()) d.close_pad(d.pads.back().id);
    if (d.window) {
        if (d.live_watch) SDL_RemoveEventWatch(d.live_watch, &d);
        if (d.app_watched) SDL_RemoveEventWatch(Impl::app_event_watch, &d);
        SDL_DestroyWindow(d.window);
        // Only what this display started: SDL_Quit would also end the sound
        // output's audio subsystem, which it owns and quits itself.
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    }
}

bool Display::poll() {
    Impl& d = *impl_;
    if (!d.window) return true;
    d.menu_pad_buttons = 0;
    for (Impl::Pad& pad : d.pads) pad.menu_tapped = 0;
    d.menu_mouse_buttons = 0;
    d.touch.begin_poll();
    d.tapped_keys.fill(false);
    SDL_Event e;
    d.moved = false;
    d.focus_interrupted = false;
    d.mouse_dx = d.mouse_dy = 0;
    d.polled = SDL_GetTicksNS();
    const SDL_WindowID window_id = SDL_GetWindowID(d.window);
    SDL_MouseButtonFlags mouse_pressed = 0;
    // Process transitions in queue order. SDL's current focus may already
    // include a change that is still behind several input events.
    bool accepts_presses = d.previous_focus;
    for (Impl::Pad& pad : d.pads) pad.tapped = pad.trigger_tap_l = pad.trigger_tap_r = 0;
    const auto clear_focus_input = [&] {
        mouse_pressed = 0;
        d.screenshot_requested = false;
        d.tapped_keys.fill(false);
        d.menu_mouse_buttons = 0;
        d.touch.clear();
        d.touch_controls.release();
        d.touch_mouse_buttons = 0;
        d.buttons = 0; d.stick_x = d.stick_y = 0;
        for (Impl::Pad& pad : d.pads) {
            pad.tapped = pad.trigger_tap_l = pad.trigger_tap_r = 0;
            pad.menu_tapped = 0;
            pad.buttons = pad.analog_held = 0; pad.stick_x = pad.stick_y = 0;
            pad.state = PadState{.motion = pad.state.motion};
            pad.reset_motion();
            pad.aimed = {};
            pad.wii.buttons = 0;
            pad.wii.stick_x = pad.wii.stick_y = 0;
            pad.wii.dots = {};
        }
        d.wheel = 0;
        d.mouse_dx = d.mouse_dy = 0;
        rumble(false);
        d.moved = false;
    };
    const auto update_mouse = [&](float x, float y, [[maybe_unused]] bool activity = true) {
        const float density = SDL_GetWindowPixelDensity(d.window);
        const float pixel_x = x * density, pixel_y = y * density;
        if (!std::isfinite(pixel_x) || !std::isfinite(pixel_y)) return;
        d.mouse_x = pixel_x;
        d.mouse_y = pixel_y;
        d.moved = true;
        if (activity) d.others_used = d.polled, d.pointer_rest.mouse_used(d.polled);
    };
    bool refresh_pads = false;
    while (SDL_PollEvent(&e)) {
        if (!accepts_event(e, window_id)) continue;
        // No present may have been attempted during the visibility gap.
        // Reset here even if hide and show are delivered in the same poll.
        if (e.type == SDL_EVENT_WINDOW_HIDDEN || e.type == SDL_EVENT_WINDOW_SHOWN ||
            e.type == SDL_EVENT_WINDOW_MINIMIZED || e.type == SDL_EVENT_WINDOW_RESTORED ||
            e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_FOREGROUND) {
            d.counting = false;
            d.hidden_next = {};
        }
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED || e.type == SDL_EVENT_DID_ENTER_FOREGROUND) {
            refresh_pads = true;
        }
        // Clear input even when focus returns before this poll drains the queue.
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
            e.type == SDL_EVENT_DID_ENTER_BACKGROUND) {
            accepts_presses = false;
            d.focus_interrupted = true;
            clear_focus_input();
        }
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
        const bool fullscreen_event = e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN;
        const bool display_event = e.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED || e.type == SDL_EVENT_DISPLAY_ORIENTATION;
        if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
            e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED || e.type == SDL_EVENT_WINDOW_RESTORED || fullscreen_event ||
            (display_event && e.display.displayID == SDL_GetDisplayForWindow(d.window)))
            d.need_rebuild = true, d.suboptimal_rebuilds = 0;
        if (fullscreen_event && !steam_game_mode()) d.fullscreen_changed = true;  // (there it isn't the player's choice, to be kept)
        if (e.type == SDL_EVENT_WINDOW_MOVED || e.type == SDL_EVENT_WINDOW_RESIZED || e.type == SDL_EVENT_WINDOW_MAXIMIZED ||
            e.type == SDL_EVENT_WINDOW_RESTORED)
            d.note_place();
        // Taken to another display in full screen (Windows+Shift+arrow, its own display unplugged): the mode for even
        // frames was the other display's.
        if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED && d.mode_display && fullscreen()) {
            const SDL_DisplayID now_on = SDL_GetDisplayForWindow(d.window);
            if (now_on && now_on != d.mode_display) fullscreen_on(true, now_on);
        }
        if (e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED) stay_beside_other_windows();
        if (e.type == SDL_EVENT_LOW_MEMORY) {
            say("the system is short of memory: it may end this app when it isn't in front");
            d.low_memory = true;
        }
        if (display_event || fullscreen_event || e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
            e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED ||
            e.type == SDL_EVENT_DID_ENTER_FOREGROUND)
            d.check_refresh_at = 0;
        if (e.type == SDL_EVENT_JOYSTICK_ADDED && !SDL_IsGamepad(e.jdevice.which)) list_controllers();  // say why it isn't used
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) accepts_presses = true;
        if (e.type == SDL_EVENT_DID_ENTER_FOREGROUND) accepts_presses = focused();
        if (e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMAPPED) {
            // Free stale identities before a reconnected controller gets its key.
            d.close_disconnected_pads();
            if (e.type == SDL_EVENT_GAMEPAD_REMAPPED) {
                for (Impl::Pad& pad : d.pads) {
                    if (pad.id != e.gdevice.which) continue;
                    // Buffered presses and hysteresis belong to the old mapping.
                    pad.consumed_buttons = pad.menu_tapped = 0;
                    pad.tapped = pad.trigger_tap_l = pad.trigger_tap_r = 0;
                    pad.analog_held = 0;
                    d.refresh_motion_sensors(pad, SDL_GetTicks(), true);
                    break;
                }
            }
            d.open_pad(e.gdevice.which);
        }
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED) d.close_pad(e.gdevice.which);
        const bool local_key = (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) &&
            e.key.scancode > SDL_SCANCODE_UNKNOWN && e.key.scancode < SDL_SCANCODE_COUNT;
        // A non-repeating down starts a new press even if focus changes hid
        // the preceding release. Repeats keep the original press's owner.
        if (local_key && (e.type == SDL_EVENT_KEY_UP || !e.key.repeat))
            d.consumed_keys[e.key.scancode] = false;
        if (accepts_presses && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_F9) {
            if (local_key) d.consumed_keys[e.key.scancode] = true;
            d.screenshot_requested = true;
            continue;
        }
        // Full screen, whatever else is going on.
        if (accepts_presses && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat &&
            (e.key.key == SDLK_F11 || ((e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT)))) {
            if (local_key) d.consumed_keys[e.key.scancode] = true;
            set_fullscreen(!fullscreen());
            continue;
        }
#if defined(QILIN_ANDROID) || defined(QILIN_IOS)
        if (e.type == SDL_EVENT_SENSOR_UPDATE) {
            if (accepts_presses) d.phone_motion.event(e.sensor, d.polled);
            continue;
        }
#endif
        if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) {
            if (!accepts_presses ||
                !std::all_of(e.gsensor.data, e.gsensor.data + 3, [](float value) { return std::isfinite(value); }))
                continue;
            const auto& sensor = e.gsensor;
            const uint64_t event_ns = sensor.timestamp ? sensor.timestamp : d.polled;
            for (Impl::Pad& pad : d.pads) {
                if (pad.id != sensor.which) continue;
                if (sensor.sensor == SDL_SENSOR_ACCEL_L && pad.nunchuk_accel_enabled) {
                    if (event_ns < pad.nunchuk_event_ns) break;
                    pad.nunchuk_event_ns = event_ns;
                    std::copy_n(sensor.data, 3, pad.wii.nunchuk_accel);
                    MotionReading extension;
                    std::copy_n(sensor.data, 3, extension.accel);
                    if (remote_moving(pad.nunchuk_rest, extension, false)) pad.used = std::max(pad.used, event_ns);
                    break;
                }
                if (!pad.state.motion) break;
                MotionReading& r = pad.pending;
                const bool gyro = sensor.sensor == SDL_SENSOR_GYRO;
                constexpr uint64_t kGyroTimeoutNs = 100'000'000;
                if (sensor.sensor == SDL_SENSOR_ACCEL) {
                    if (event_ns < pad.accel_event_ns) break;
                    if (!pad.accel_ready) pad.gyro_event_ns = event_ns;
                    std::copy_n(sensor.data, 3, r.accel);
                    pad.accel_ready = true;
                    pad.accel_event_ns = event_ns;
                } else if (gyro && pad.gyro && pad.accel_ready && event_ns >= pad.accel_event_ns &&
                           event_ns >= pad.gyro_event_ns && !motion_expired(pad.accel_event_ns, event_ns)) {
                    std::copy_n(sensor.data, 3, r.gyro);
                    pad.gyro_event_ns = event_ns;
                } else {
                    break;
                }
                if (remote_moving(pad.rest, r, gyro)) pad.used = std::max(pad.used, event_ns);
                const bool gyro_timed_out = pad.gyro && !gyro && event_ns >= pad.gyro_event_ns &&
                                            event_ns - pad.gyro_event_ns >= kGyroTimeoutNs;
                if (gyro || !pad.gyro || gyro_timed_out) {
                    if (gyro_timed_out) std::fill_n(r.gyro, 3, 0.0f);
                    r.ns = pad.motion_clock.advance(event_ns, sensor.sensor_timestamp, gyro);
                    r.device = pad.id;
                    if (pad.motion.size() >= 1000) pad.motion.pop_front();
                    pad.motion.push_back({event_ns, r});
                    pad.last_motion_event = event_ns;
                }
                break;
            }
            continue;
        }
        const SDL_MouseButtonFlags mouse_button = [&] {
            if (e.type != SDL_EVENT_MOUSE_BUTTON_DOWN && e.type != SDL_EVENT_MOUSE_BUTTON_UP)
                return SDL_MouseButtonFlags{0};
            switch (e.button.button) {
            case SDL_BUTTON_LEFT: return SDL_BUTTON_LMASK;
            case SDL_BUTTON_RIGHT: return SDL_BUTTON_RMASK;
            case SDL_BUTTON_MIDDLE: return SDL_BUTTON_MMASK;
            case SDL_BUTTON_X1: return SDL_BUTTON_X1MASK;
            case SDL_BUTTON_X2: return SDL_BUTTON_X2MASK;
            default: return SDL_MouseButtonFlags{0};
            }
        }();
        const bool touch_mouse = d.options.native_touch &&
                                 ((e.type == SDL_EVENT_MOUSE_MOTION && e.motion.which == SDL_TOUCH_MOUSEID) ||
                                  (mouse_button && e.button.which == SDL_TOUCH_MOUSEID));
        if (touch_mouse && mouse_button) {
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) d.touch_mouse_buttons |= mouse_button;
            else d.touch_mouse_buttons &= ~mouse_button;
        } else {
            // A press starts fresh, and a release clears any menu ownership.
            d.consumed_mouse &= ~mouse_button;
        }
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE) d.menu_mouse_buttons = 0;
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && accepts_presses) d.menu_mouse_buttons |= mouse_button;
        bool handled = false;
        if (d.hook) {
            struct RestoreFocus {
                std::optional<bool>& focus;
                std::optional<bool> previous;
                ~RestoreFocus() { focus = previous; }
            } restore{d.event_focus, std::exchange(d.event_focus, accepts_presses)};
            handled = d.hook(&e);
        }
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
            for (Impl::Pad& pad : d.pads) {
                if (pad.id != e.gbutton.which) continue;
                for (const auto& mapping : kGamepadButtons) {
                    if (mapping.sdl != e.gbutton.button) continue;
                    pad.consumed_buttons &= ~mapping.bit;
                    if (handled && e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                        pad.consumed_buttons |= mapping.bit;
                        if (accepts_presses) pad.menu_tapped |= mapping.bit;
                    }
                }
                break;
            }
        }
        if (d.options.native_touch &&
            (e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_MOTION ||
             e.type == SDL_EVENT_FINGER_UP || e.type == SDL_EVENT_FINGER_CANCELED)) {
            const auto& finger = e.tfinger;
            if (finger.touchID != SDL_MOUSE_TOUCHID && finger.touchID != SDL_PEN_TOUCHID) {
                if (e.type == SDL_EVENT_FINGER_DOWN) d.hands.finger();
                using Event = PrimaryTouch::Event;
                const Event event = e.type == SDL_EVENT_FINGER_DOWN ? Event::down
                                  : e.type == SDL_EVENT_FINGER_MOTION ? Event::motion
                                  : e.type == SDL_EVENT_FINGER_UP ? Event::up : Event::cancel;
                int width = 0, height = 0;
                bool taken = false;
                if (d.touch_controls.shown() && SDL_GetWindowSizeInPixels(d.window, &width, &height)) {
                    const float px = finger.x * float(width), py = finger.y * float(height);
                    if (event == Event::down) taken = accepts_presses && !handled && d.touch_controls.down(finger.touchID, finger.fingerID, px, py);
                    else if (event == Event::motion) taken = d.touch_controls.motion(finger.touchID, finger.fingerID, px, py);
                    else taken = d.touch_controls.up(finger.touchID, finger.fingerID);
                }
                if (!taken && (event == Event::up || event == Event::cancel || (accepts_presses && !handled)))
                    d.touch.update(event, finger.touchID, finger.fingerID, finger.x, finger.y);
            }
            continue;
        }
        if (touch_mouse) continue;
        if (local_key && e.type == SDL_EVENT_KEY_DOWN) d.hands.key(e.key.scancode);
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) d.hands.mouse();
        if (handled) {
            if (local_key && e.type == SDL_EVENT_KEY_DOWN) d.consumed_keys[e.key.scancode] = true;
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) d.consumed_mouse |= mouse_button;
            continue;
        }
        // SDL's held state is already up for a press and release in this poll.
        if (local_key && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && accepts_presses)
            d.tapped_keys[e.key.scancode] = true;
        const bool button_down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const bool trigger_motion = e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
            (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        if (accepts_presses && (button_down || trigger_motion)) {
            const SDL_JoystickID id = button_down ? e.gbutton.which : e.gaxis.which;
            const auto pad = std::find_if(d.pads.begin(), d.pads.end(), [id](const Impl::Pad& item) { return item.id == id; });
            if (pad != d.pads.end()) {
                if (button_down) {
                    for (const auto& m : kGamepadButtons)
                        if (m.sdl == e.gbutton.button) pad->tapped |= m.bit;
                } else {
                    int& peak = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? pad->trigger_tap_l : pad->trigger_tap_r;
                    peak = std::max(peak, static_cast<int>(e.gaxis.value));
                }
            }
        }
        if (accepts_presses && ((e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN))
            d.others_used = d.polled;
        if (e.type == SDL_EVENT_MOUSE_WHEEL && accepts_presses) {
            if (const int steps = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.integer_y : e.wheel.integer_y)
                d.tapped_keys[size_t(kFirstMouseKey + (steps > 0 ? 3 : 4))] = true;
            const float delta = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
            const float scroll = d.wheel + delta;
            if (std::isfinite(scroll)) {
                d.wheel = scroll;
                d.others_used = d.polled;
            }
        }
        if (e.type == SDL_EVENT_MOUSE_MOTION) {
            if (!d.turning) update_mouse(e.motion.x, e.motion.y, accepts_presses);
            const bool middle = (e.motion.state & SDL_BUTTON_MMASK) && !(d.consumed_mouse & SDL_BUTTON_MMASK);
            if (accepts_presses && (!d.mouse_delta_middle_only || middle) &&
                e.motion.which != SDL_TOUCH_MOUSEID && e.motion.which != SDL_PEN_MOUSEID) {
                const float dx = d.mouse_dx + e.motion.xrel, dy = d.mouse_dy + e.motion.yrel;
                if (std::isfinite(dx)) d.mouse_dx = dx;
                if (std::isfinite(dy)) d.mouse_dy = dy;
            }
        } else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && accepts_presses) {
            if (mouse_button) {
                // A button event includes its own aim even without motion.
                // Keep a press that is already released when we read the
                // held buttons at the end of the event queue.
                update_mouse(e.button.x, e.button.y);
                mouse_pressed |= mouse_button;
            }
        } else if (e.type == SDL_EVENT_WINDOW_MOUSE_ENTER && SDL_GetMouseFocus() == d.window) {
            float x = 0, y = 0;
            SDL_GetMouseState(&x, &y);
            update_mouse(x, y, accepts_presses);
        }
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
            mouse_pressed = 0;  // (its motion stopped at the edge: the pointer would stay on there)
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(d.window, &w, &h);
            mouse_off_window(d.mouse_x, d.mouse_y, float(w), float(h),
                             float(d.pointer_picture.extent.width), float(d.pointer_picture.extent.height));
            // A queued focus-lost event can clear ordinary motion before the leave is reported.
            d.moved_unfocused = true;
            d.moved = true;
        }
    }
    const bool has_focus = focused();
    d.focus_interrupted |= d.previous_focus && !has_focus;
    d.previous_focus = has_focus;
    int key_count = 0;
    const bool* held_keys = SDL_GetKeyboardState(&key_count);
    for (int i = 0; i < SDL_SCANCODE_COUNT; ++i)
        d.game_keys[i] = d.tapped_keys[i] || (held_keys && i < key_count && held_keys[i] && !d.consumed_keys[i]);
    // (A leave as a click on another window took the focus would otherwise be lost: the pointer
    // stayed where it was until the mouse moved again.)
    if (d.pointer_reproject && has_focus) {
        d.pointer_reproject = false;
        if (SDL_GetMouseFocus() == d.window) {
            float x = 0, y = 0;
            SDL_GetMouseState(&x, &y);
            update_mouse(x, y, false);
        }
    }
    d.follow_turning(has_focus);
    d.moved = mouse_report(has_focus, d.moved, d.moved_unfocused);
    d.refresh_gamepads(refresh_pads);
    if (!has_focus) {
        clear_focus_input();
        d.rest();
        return true;
    }
    const uint64_t now = SDL_GetTicks();
    uint32_t b = 0;
    d.stick_x = d.stick_y = 0;
    for (Impl::Pad& pad : d.pads) {
        if (pad.motion_retry_at && now >= pad.motion_retry_at) d.refresh_motion_sensors(pad, now);
        SDL_Gamepad* p = pad.pad;
        uint32_t held = pad.tapped;
        uint32_t physical_buttons = 0;
        for (const auto& m : kGamepadButtons)
            if (SDL_GetGamepadButton(p, m.sdl)) physical_buttons |= m.bit;
        pad.consumed_buttons &= physical_buttons;
        d.menu_pad_buttons |= pad.menu_tapped | pad.consumed_buttons;
        held |= physical_buttons & ~pad.consumed_buttons;
        uint32_t analog = 0;
        const auto axis_button = [&](int value, unsigned threshold, uint32_t bit) {
            if (axis_pressed(value, threshold, (pad.analog_held & bit) != 0)) analog |= bit;
        };
        const int trigger_l = sampled_trigger(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, pad.trigger_tap_l);
        const int trigger_r = sampled_trigger(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, pad.trigger_tap_r);
        axis_button(trigger_l, d.trigger_threshold, kPadLT);
        axis_button(trigger_r, d.trigger_threshold, kPadRT);
        const bool can_swap = d.swap_sticks && SDL_GamepadHasAxis(p, SDL_GAMEPAD_AXIS_LEFTX) &&
                              SDL_GamepadHasAxis(p, SDL_GAMEPAD_AXIS_LEFTY) && SDL_GamepadHasAxis(p, SDL_GAMEPAD_AXIS_RIGHTX) &&
                              SDL_GamepadHasAxis(p, SDL_GAMEPAD_AXIS_RIGHTY);
        const auto sticks = route_sticks({{
            {SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX), SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY)},
            {SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTX), SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTY)},
        }}, d.swap_sticks, can_swap);
        const auto [x, y] = sticks[0];
        axis_button(-x, d.stick_threshold, kPadLeft); axis_button(x, d.stick_threshold, kPadRight);
        axis_button(-y, d.stick_threshold, kPadUp); axis_button(y, d.stick_threshold, kPadDown);
        pad.analog_held = analog;
        pad.state.stick_buttons = analog & (kPadLeft | kPadRight | kPadUp | kPadDown) & ~held;
        held |= analog;
        const auto [left_x, left_y] = stick_axes(x, -y, d.stick_deadzone, d.circular_sticks, d.stick_curve);
        pad.state.left_x = left_x;
        pad.state.left_y = left_y;
        pad.state.left_trigger = std::clamp(trigger_l / 32767.0f, 0.0f, 1.0f);
        pad.state.right_trigger = std::clamp(trigger_r / 32767.0f, 0.0f, 1.0f);
        const auto [right_x, right_y] = stick_axes(sticks[1].first, -sticks[1].second,
                                                  d.stick_deadzone, d.circular_sticks, d.stick_curve);
        pad.stick_x = right_x;
        pad.stick_y = right_y;
        // The right stick is whichever controller's is pushed furthest.
        if (pad.stick_x * pad.stick_x + pad.stick_y * pad.stick_y > d.stick_x * d.stick_x + d.stick_y * d.stick_y)
            d.stick_x = pad.stick_x, d.stick_y = pad.stick_y;
        pad.buttons = held;
        pad.state.buttons = held;
        pad.state.right_x = pad.stick_x, pad.state.right_y = pad.stick_y;
        if (pad.wii.present) {
            SDL_Joystick* joystick = SDL_GetGamepadJoystick(p);
            // SDL's Wii HID driver exposes the remote's own buttons after the Classic Controller's.
            static constexpr uint16_t remote_buttons[] = {0x0800, 0x0400, 0x0200, 0x0100, 0x0010, 0x1000,
                                                          0x8000, 0x0008, 0x0004, 0x0001, 0x0002};
            pad.wii.buttons = 0;
            for (unsigned k = 0; k < std::size(remote_buttons); ++k)
                if (SDL_GetJoystickButton(joystick, int(SDL_GAMEPAD_BUTTON_MISC1) + int(k))) pad.wii.buttons |= remote_buttons[k];
            if (pad.wii.nunchuk) {
                if (SDL_GetJoystickButton(joystick, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) pad.wii.buttons |= 0x4000;
                if (SDL_GetJoystickAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 0) pad.wii.buttons |= 0x2000;
            }
            const auto [stick_x, stick_y] = stick_axes(SDL_GetJoystickAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX),
                                                      -SDL_GetJoystickAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY),
                                                      d.stick_deadzone, d.circular_sticks);
            pad.wii.stick_x = stick_x;
            pad.wii.stick_y = stick_y;
            for (int finger = 0; finger < 4; ++finger) {
                bool down = false;
                float tx = 0, ty = 0, pressure = 0;
                WiiRemoteState::Dot& dot = pad.wii.dots[size_t(finger)];
                dot = {};
                if (SDL_GetGamepadTouchpadFinger(p, 0, finger, &down, &tx, &ty, &pressure) && down &&
                    std::isfinite(tx) && std::isfinite(ty)) {
                    dot.x = uint16_t(std::lround(std::clamp(tx, 0.0f, 1.0f) * 1023));
                    dot.y = uint16_t(std::lround(std::clamp(ty, 0.0f, 1.0f) * 767));
                    dot.size = 1;
                }
            }
            static constexpr uint32_t navigation[] = {kPadA, kPadB, kPadX, kPadY, kPadStart, kPadBack, kPadGuide,
                                                       kPadUp, kPadDown, kPadLeft, kPadRight};
            held = 0;
            for (unsigned k = 0; k < std::size(remote_buttons); ++k)
                if (pad.wii.buttons & remote_buttons[k]) held |= navigation[k];
            if (pad.wii.buttons & 0x4000) held |= kPadLB;
            if (pad.wii.buttons & 0x2000) held |= kPadLT;
            pad.buttons = pad.state.buttons = held;
            pad.state.stick_buttons = 0;
            // (Pointed somewhere else: the camera's first dot moved well past its jitter from where it last was.)
            const WiiRemoteState::Dot& dot = pad.wii.dots[0];
            const WiiRemoteState::Dot& aimed = pad.aimed;
            const bool pointed = aimed.size && dot.size && (std::abs(int(dot.x) - int(aimed.x)) > 24 || std::abs(int(dot.y) - int(aimed.y)) > 24);
            if (dot.size && (pointed || !aimed.size)) pad.aimed = dot;
            if (pad.wii.buttons || pad.wii.stick_x != 0 || pad.wii.stick_y != 0 || pointed) pad.used = d.polled;
        } else if (held || pad.state.left_x != 0 || pad.state.left_y != 0 || pad.stick_x != 0 || pad.stick_y != 0) {
            pad.used = d.polled;
        }
        b |= held;
        const bool join_pressed = (held || pad.wii.buttons);
        if (!join_pressed) pad.awaiting_release = false;
        pad.press.sample(held | pad.wii.buttons << 16, d.polled);
        const bool twin = !pad.pressed && join_pressed && std::any_of(d.pads.begin(), d.pads.end(), [&](const Impl::Pad& other) {
            return &other != &pad && other.pressed && pad.press.same_as(other.press);
        });
        // (Held on, it joins no more by that press: the real one's next button may be seen a moment before its copy's.)
        if (twin) pad.awaiting_release = true;
        if (!pad.pressed && !pad.awaiting_release && join_pressed && !twin) {
            pad.pressed = true;
            d.join_pad(pad);
            say("controllers: \"%s\" works (buttons 0x%x)", SDL_GetGamepadName(p) ? SDL_GetGamepadName(p) : "the controller", held);
        }
    }
    if (SDL_GetMouseFocus() == d.window) {
        const auto excluded = d.consumed_mouse | d.touch_mouse_buttons;
        const SDL_MouseButtonFlags mouse = (SDL_GetMouseState(nullptr, nullptr) & ~excluded) | mouse_pressed;
        if (mouse & SDL_BUTTON_LMASK) b |= kPadClick;
        if (mouse & SDL_BUTTON_RMASK) b |= kPadMouseRight;
        if (mouse & SDL_BUTTON_MMASK) b |= kPadMouseMiddle;
        for (size_t k = 0; k < std::size(kMouseKeyButtons); ++k)
            d.game_keys[size_t(kFirstMouseKey) + k] = (mouse & kMouseKeyButtons[k]) != 0;
    }
    if (d.log_input && b != d.logged) say("input: buttons 0x%05x", b);
    d.logged = b;
    if (SDL_GetMouseFocus() == d.window)
        d.menu_mouse_buttons |= SDL_GetMouseState(nullptr, nullptr);
    else
        d.menu_mouse_buttons = 0;
    d.buttons = b;
    d.rest();
    return true;
}

// The system's word on the app itself (iPadOS, Android): SDL queues none of these, it only tells its event watches, as
// the system may stop the app the moment they return. poll() waited for them in the queue: the iPad's game went on
// working for a screen that was gone, its controls held, and what was only in memory was lost with the app.
bool Display::Impl::app_event_watch(void* user, SDL_Event* event) {
    Impl& d = *static_cast<Impl*>(user);
    switch (event->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
    case SDL_EVENT_TERMINATING:
        if (std::this_thread::get_id() != d.loop_thread) break;
        // iPadOS allows no GPU work in the background: from "will enter the background" (the app no longer in front:
        // Control Centre, a call, the home screen) nothing is presented and what was submitted is let finish.
        if (!std::exchange(d.background, true)) {
            if (d.gpu.device) vkDeviceWaitIdle(d.gpu.device);
            say("the app is in the background: the game is paused");
            d.stop_rumble();
            if (d.on_background) d.on_background();
        }
        break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        if (std::this_thread::get_id() != d.loop_thread) break;
        // The window's images are made again (they may have changed size, or be out of date).
        if (std::exchange(d.background, false)) {
            d.need_rebuild = true, d.suboptimal_rebuilds = 0;
#if defined(QILIN_ANDROID)
            // Its window is another one now. Not every driver says that the old one's surface is lost: some refuse new
            // images for it again and again, and after ten seconds of that the game ended.
            d.surface_left = true;
#endif
            say("the app is in front again: the game goes on");
        }
        break;
    case SDL_EVENT_WILL_ENTER_FOREGROUND:
    case SDL_EVENT_LOW_MEMORY: break;
    default: return true;
    }
    // Into the queue, for poll and the menu, in its place among the others. (Not SDL_PushEvent, which would come back here.)
    if (!event->common.timestamp) event->common.timestamp = SDL_GetTicksNS();
    (void)SDL_PeepEvents(event, 1, SDL_ADDEVENT, 0, 0);
    return true;
}

// Turning the camera with the middle button held, the pointer ran into the screen's edge, where the mouse gives no more
// motion and the camera stopped (or out of the window, onto another screen).
void Display::Impl::follow_turning(bool focus) {
    const bool held = (SDL_GetMouseState(nullptr, nullptr) & ~consumed_mouse & SDL_BUTTON_MMASK) != 0;
    const bool turn = focus && mouse_delta_middle_only && held && !in_menu;
    if (turn == turning) return;
    if (turn) SDL_GetMouseState(&turning_x, &turning_y);
    if (!SDL_SetWindowRelativeMouseMode(window, turn)) return;
    turning = turn;
    if (!turn && focus) SDL_WarpMouseInWindow(window, turning_x, turning_y);
}

void Display::Impl::note_place() {
    using State = WindowPlace::State;
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    State state = State::ordinary;
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) state = State::elsewhere;
    else if (flags & SDL_WINDOW_MAXIMIZED) state = State::maximized;
    int x = 0, y = 0, w = 0, h = 0;
    if (SDL_GetWindowPosition(window, &x, &y) && SDL_GetWindowSize(window, &w, &h)) window_place.seen(state, x, y, w, h);
}

void Display::Impl::stop_rumble() {
    for (Pad& pad : pads)
        pad.rumble.update(SDL_GetTicks(), 0, 0, [&](Uint16, Uint16) { return SDL_RumbleGamepad(pad.pad, 0, 0, 0); });
#if defined(QILIN_ANDROID)
    phone_rumble.update(SDL_GetTicks(), 0, 0);
#endif
}

// The mouse pointer out of the picture and the screen allowed to go dark, while nobody needs them.
void Display::Impl::rest() {
    uint64_t controller = 0;
    for (const Pad& pad : pads) controller = std::max(controller, pad.used);
    // (Another program's window in front: the pointer is that one's.)
    const bool hide = pointer_rest.away(polled, controller, in_menu || !previous_focus);
    if (hide != pointer_hidden) {
        pointer_hidden = hide;
        (void)(hide ? SDL_HideCursor() : SDL_ShowCursor());
    }
    const bool unseen = (SDL_GetWindowFlags(window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) != 0;
    const bool may_sleep = screen_rest.may(polled, std::max(controller, others_used), paused || unseen);
    if (may_sleep != screen_may_sleep) {
        screen_may_sleep = may_sleep;
        (void)(may_sleep ? SDL_EnableScreenSaver() : SDL_DisableScreenSaver());
        stay_awake(!may_sleep);
    }
}

void Display::set_attended(bool in_menu, bool paused) {
    Impl& d = *impl_;
    if (!d.window) return;
    // (The menu's pointer may have been a hand or a text cursor as it closed.)
    if (d.in_menu && !in_menu) (void)SDL_SetCursor(SDL_GetDefaultCursor());
    d.in_menu = in_menu, d.paused = paused;
}
void Display::set_background_step(std::function<void()> step) { impl_->on_background = std::move(step); }

uint32_t Display::buttons() const { return impl_->buttons; }
uint32_t Display::buttons_for_menu() const {
    uint32_t buttons = impl_->buttons | impl_->menu_pad_buttons;
    if (impl_->menu_mouse_buttons & SDL_BUTTON_LMASK) buttons |= kPadClick;
    if (impl_->menu_mouse_buttons & SDL_BUTTON_RMASK) buttons |= kPadMouseRight;
    if (impl_->menu_mouse_buttons & SDL_BUTTON_MMASK) buttons |= kPadMouseMiddle;
    return buttons;
}
int key_code_of(std::string_view name) {
    const std::string text(name);
    for (size_t k = 0; k < std::size(kMouseKeys); ++k)
        if (SDL_strcasecmp(text.c_str(), kMouseKeys[k]) == 0) return kFirstMouseKey + int(k);
    const SDL_Scancode sc = SDL_GetScancodeFromName(text.c_str());
    return sc == SDL_SCANCODE_UNKNOWN ? -1 : static_cast<int>(sc);
}
int Display::key_code(const char* name) const { return name ? key_code_of(name) : -1; }
bool Display::key_down(int code) const {
    int n = 0;
    const bool* k = keys_down(n);
    return k && code >= 0 && code < n && k[code];
}
const bool* Display::keys_down(int& count) const {
    count = focused() ? SDL_SCANCODE_COUNT : 0;
    return count ? impl_->game_keys.data() : nullptr;
}
void Display::right_stick(float& x, float& y) const {
    x = impl_->stick_x;
    y = impl_->stick_y;
}
bool Display::mouse_moved(float& x, float& y) const {
    const Impl& d = *impl_;
    const VkRect2D& picture = d.pointer_picture;
    if (!d.moved || !picture.extent.width || !picture.extent.height) return false;
    x = (d.mouse_x - float(picture.offset.x)) / float(picture.extent.width) * 2.0f - 1.0f;
    y = 1.0f - (d.mouse_y - float(picture.offset.y)) / float(picture.extent.height) * 2.0f;
    return true;
}

TouchControls& Display::touch_controls() { return impl_->touch_controls; }

bool Display::touch(float& x, float& y) const {
    const Impl& d = *impl_;
    const VkRect2D& picture = d.pointer_picture;
    if (!d.window || !focused() || !picture.extent.width || !picture.extent.height || !d.touch.position(x, y))
        return false;
    int width = 0, height = 0;
    if (!SDL_GetWindowSizeInPixels(d.window, &width, &height) || width < 1 || height < 1) return false;
    x = (x * float(width) - float(picture.offset.x)) / float(picture.extent.width) * 2.0f - 1.0f;
    y = 1.0f - (y * float(height) - float(picture.offset.y)) / float(picture.extent.height) * 2.0f;
    return std::isfinite(x) && std::isfinite(y);
}

int Display::joined_pads() const { return static_cast<int>(std::count_if(impl_->pads.begin(), impl_->pads.end(), [](const Impl::Pad& pad) { return pad.pressed; })); }
bool Display::take_mouse_delta(float& x, float& y) {
    x = std::exchange(impl_->mouse_dx, 0.0f);
    y = std::exchange(impl_->mouse_dy, 0.0f);
    return x != 0.0f || y != 0.0f;
}

void Display::request_screenshot() { impl_->screenshot_requested = true; }
bool Display::take_screenshot_request() { return std::exchange(impl_->screenshot_requested, false); }

void Display::set_mouse_delta_middle_only(bool on) {
    Impl& d = *impl_;
    if (d.mouse_delta_middle_only == on) return;
    d.mouse_delta_middle_only = on;
    d.mouse_dx = d.mouse_dy = 0;
}

bool Display::focused() const {
    if (impl_->event_focus) return *impl_->event_focus;
    if (!impl_->window) return false;
#if defined(QILIN_IOS)
    return !impl_->background;
#else
    return (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
#endif
}
bool Display::focus_interrupted() const { return impl_->focus_interrupted; }
bool Display::in_background() const { return impl_->background; }
bool Display::keyboard_in_hand() const { return impl_->hands.keyboard(); }
void surface_replaced() { g_surface_replaced.store(true); }
bool Display::take_low_memory() { return std::exchange(impl_->low_memory, false); }
void Display::set_picture_rate([[maybe_unused]] int rate) {
#if defined(QILIN_ANDROID)
    static int asked = 0;
    if (impl_->window && rate != asked && SDL_SendAndroidMessage(0x8001, rate)) asked = rate;
#endif
}
VkExtent2D Display::shown_extent(float aspect, uint32_t lines) const {
    const Impl& d = *impl_;
    const VkExtent2D size = d.window ? d.extent : VkExtent2D{d.target.width, d.target.height};
    return d.place(size, aspect, lines).extent;
}

VkRect2D Display::presented_picture_rect() const { return impl_->pointer_picture; }

static DisplayRefresh mode_refresh(const SDL_DisplayMode& mode) {
    return display_refresh(mode.refresh_rate_numerator, mode.refresh_rate_denominator, mode.refresh_rate);
}

DisplayRefresh Display::refresh_fraction() const {
    const Impl& d = *impl_;
    if (!d.window) return {};
    const uint64_t now = SDL_GetTicks();
    if (now >= d.check_refresh_at) {
        const SDL_DisplayID id = SDL_GetDisplayForWindow(d.window);
        const SDL_DisplayMode* mode = id ? SDL_GetCurrentDisplayMode(id) : nullptr;
        d.refresh_cache = mode ? mode_refresh(*mode) : DisplayRefresh{};
        d.refresh_meter.display(id, d.refresh_cache);
        // Recheck occasionally on backends that don't send every display change event.
        d.check_refresh_at = now + 250;
    }
    return d.refresh_cache;
}

DisplayRefresh Display::measured_refresh() const {
    const DisplayRefresh reported = refresh_fraction();
    return reported.hz() > 0 ? impl_->refresh_meter.rate() : reported;
}

float Display::refresh_rate() const { return static_cast<float>(refresh_fraction().hz()); }
std::vector<Display::Controller> Display::controllers() const {
    std::vector<Controller> out;
    out.reserve(impl_->pads.size());
    for (const Impl::Pad& pad : impl_->pads) {
        const char* name = SDL_GetGamepadName(pad.pad);
        int percent = -1;
        const SDL_PowerState power = SDL_GetGamepadPowerInfo(pad.pad, &percent);
        const bool charging = power == SDL_POWERSTATE_CHARGING || power == SDL_POWERSTATE_CHARGED;
        const bool battery = charging || power == SDL_POWERSTATE_ON_BATTERY;
        out.push_back({pad.key, name ? name : "Controller", pad.id, battery ? std::min(percent, 100) : -1, charging});
    }
    return out;
}
void Display::set_player_controllers(const std::string& first, const std::string& second) {
    set_player_controllers(std::array<std::string, 4>{first, second, "", ""});
}
void Display::set_player_controllers(const std::array<std::string, 4>& keys) {
    if (impl_->selected == keys) return;
    rumble(false);
    impl_->selected = keys;
    impl_->remember_bound_controllers();
    impl_->fill_automatic_places();
    impl_->update_player_lights();
}
PadState Display::pad_state(int place) const {
    if (place >= 0) {
        const Impl::Pad* p = impl_->pad_at(place);
        if (!p) return {};
        PadState state = p->state;
        state.motion = p->fresh_motion(SDL_GetTicksNS());
        return state;
    }
    PadState all;
    uint32_t dpad = 0;  // directions some controller's own D-pad presses
    float left_magnitude = 0, right_magnitude = 0;
    const MergedControllers merged = impl_->merged();
    for (const Impl::Pad& pad : impl_->pads) {
        const PadState& s = pad.state;
        // (A real Wii Remote's buttons come as its own, wii_remote; pressed, it's the one played.)
        if (!pad.wii.present) all.buttons |= s.buttons, all.stick_buttons |= s.stick_buttons, dpad |= s.buttons & ~s.stick_buttons;
        if (const float magnitude = s.left_x * s.left_x + s.left_y * s.left_y; magnitude > left_magnitude) {
            left_magnitude = magnitude;
            all.left_x = s.left_x;
            all.left_y = s.left_y;
        }
        if (const float magnitude = s.right_x * s.right_x + s.right_y * s.right_y; magnitude > right_magnitude) {
            right_magnitude = magnitude;
            all.right_x = s.right_x;
            all.right_y = s.right_y;
        }
        all.left_trigger = std::max(all.left_trigger, s.left_trigger), all.right_trigger = std::max(all.right_trigger, s.right_trigger);
    }
    // A direction is the stick's alone only if no controller's D-pad presses it too. (Taken from
    // the sums, x & ~(b & ~x) was x: one controller's D-pad left under another's stick left was
    // taken for the stick, and dropped where the stick is the Nunchuk's.)
    all.stick_buttons &= ~dpad;
    all.motion = merged.motion >= 0;
    return all;
}
std::vector<MotionReading> Display::take_motion(int place) {
    std::vector<MotionReading> out;
    take_motion(place, out, out.max_size());
    return out;
}

void Display::take_motion(int place, std::vector<MotionReading>& out, size_t limit) {
    out.clear();
    Impl::Pad* p = place >= 0 ? impl_->pad_at(place) : nullptr;
    if (place < 0)
        if (const int motion = impl_->merged().motion; motion >= 0) p = &impl_->pads[size_t(motion)];
    if (p) {
        if (limit && !p->motion.empty()) {
            const uint64_t now = SDL_GetTicksNS();
            out.reserve(std::min(limit, p->motion.size()));
            for (auto it = p->motion.rbegin(); it != p->motion.rend() && out.size() < limit; ++it)
                if (!motion_expired(it->event_ns, now)) out.push_back(it->sample);
            std::reverse(out.begin(), out.end());
        }
        p->motion.clear();
    }
#if defined(QILIN_ANDROID) || defined(QILIN_IOS)
    else if (place == 0) impl_->phone_motion.take(out, limit);
#endif
    // (The others' are dropped: only one player reads each controller.)
    if (place < 0) for (Impl::Pad& pad : impl_->pads) pad.motion.clear();
}
bool Display::device_motion() {
#if defined(QILIN_ANDROID) || defined(QILIN_IOS)
    impl_->phone_motion.want(!impl_->background && impl_->touch_controls.shown() && !impl_->pad_at(0));
    return impl_->phone_motion.on();
#else
    return false;
#endif
}
WiiRemoteState Display::wii_remote(int place) const {
    const uint64_t now = SDL_GetTicksNS();
    if (place >= 0) {
        const Impl::Pad* p = impl_->pad_at(place);
        return p ? p->remote_state(now) : WiiRemoteState{};
    }
    const int remote = impl_->merged().remote;
    return remote >= 0 ? impl_->pads[size_t(remote)].remote_state(now) : WiiRemoteState{};
}
bool Display::wii_remote_leads() const { return impl_->merged().leads; }
float Display::take_wheel() {
    const float w = impl_->wheel;
    impl_->wheel = 0;
    return w;
}
void Display::reset_player_order() {
    rumble(false);
    impl_->joined.clear();
    for (auto& pad : impl_->pads) {
        pad.pressed = false;
        pad.awaiting_release = pad.buttons || pad.wii.buttons;
    }
    impl_->update_player_lights();
}
bool Display::pad_connected(int place) const { return impl_->pad_at(place) != nullptr; }
uint32_t Display::pad_id(int place) const {
    const Impl::Pad* pad = impl_->pad_at(place);
    return pad ? pad->id : 0;
}
std::array<FaceLabel, 4> Display::face_labels() const {
    const Impl::Pad* last = nullptr;
    for (const Impl::Pad& pad : impl_->pads)
        if (!last || pad.used > last->used) last = &pad;
    std::array<FaceLabel, 4> out{};
    if (!last) return out;
    constexpr SDL_GamepadButton faces[4] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
                                            SDL_GAMEPAD_BUTTON_NORTH};
    for (size_t i = 0; i < 4; ++i) {
        switch (SDL_GetGamepadButtonLabel(last->pad, faces[i])) {
            case SDL_GAMEPAD_BUTTON_LABEL_A: out[i] = FaceLabel::a; break;
            case SDL_GAMEPAD_BUTTON_LABEL_B: out[i] = FaceLabel::b; break;
            case SDL_GAMEPAD_BUTTON_LABEL_X: out[i] = FaceLabel::x; break;
            case SDL_GAMEPAD_BUTTON_LABEL_Y: out[i] = FaceLabel::y; break;
            case SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN: out[i] = FaceLabel::unknown; break;
            default: out[i] = FaceLabel::other; break;
        }
    }
    return out;
}
std::string Display::player_controller_name(int place) const {
    const Impl::Pad* pad = impl_->pad_at(place);
    const char* name = pad ? SDL_GetGamepadName(pad->pad) : nullptr;
    return name ? name : "Disconnected";
}
void Display::set_input_thresholds(unsigned stick, unsigned trigger, unsigned deadzone, bool circular) {
    impl_->stick_threshold = std::clamp(stick, 5u, 95u);
    impl_->trigger_threshold = std::clamp(trigger, 5u, 95u);
    impl_->stick_deadzone = std::min(deadzone, 95u);
    impl_->circular_sticks = circular;
}
void Display::set_stick_response(unsigned curve, bool swap) {
    impl_->stick_curve = std::clamp(curve, 50u, 300u);
    if (impl_->swap_sticks == swap) return;
    impl_->swap_sticks = swap;
    for (auto& pad : impl_->pads) pad.analog_held &= ~(kPadLeft | kPadRight | kPadUp | kPadDown);
}
void Display::set_rumble_strength(unsigned percent) {
    percent = std::min(percent, 100u);
    if (percent != impl_->rumble_strength) { rumble(false); impl_->rumble_strength = percent; }
}
uint32_t Display::pad_buttons(int place) const {
    const Impl::Pad* p = impl_->pad_at(place);
    return p ? p->buttons : 0;
}

void Display::pad_right_stick(int place, float& x, float& y) const {
    const Impl::Pad* p = impl_->pad_at(place);
    x = p ? p->stick_x : 0.0f;
    y = p ? p->stick_y : 0.0f;
}

void Display::rumble(bool on) {
    const auto now = SDL_GetTicks();
    const auto strength = static_cast<Uint16>(on && focused() ? 65535u * impl_->rumble_strength / 100u : 0);
    for (auto& pad : impl_->pads)
        pad.rumble.update(now, strength, strength, [&](Uint16 low, Uint16 high) {
            return SDL_RumbleGamepad(pad.pad, low, high, low || high ? 250 : 0);
        });
}
void Display::rumble_pad(int place, bool on) { rumble_pad(place, on ? 1.0f : 0.0f, on ? 1.0f : 0.0f); }
void Display::rumble_pad(int place, float low, float high) {
    auto* pad = impl_->pad_at(place);
#if !defined(QILIN_ANDROID)
    if (!pad) return;
#endif
    // A motor turned below about a tenth doesn't spin on most controllers: a faint vibration asked for is given
    // that much, a trace (under 5%) none.
    const bool on = focused();
    auto motor = [&](float a) {
        if (!on || !(a >= 0.05f)) return Uint16(0);
        const float level = std::clamp(a, 0.12f, 1.0f) * float(impl_->rumble_strength) / 100.0f;
        return static_cast<Uint16>(std::lround(65535.0f * std::min(level, 1.0f)));
    };
#if defined(QILIN_ANDROID)
    // Played with the sticks and buttons on the screen: the phone's own motor.
    if (!pad) {
        if (place == 0 && impl_->touch_controls.shown()) impl_->phone_rumble.update(SDL_GetTicks(), motor(low), motor(high));
        return;
    }
#endif
    pad->rumble.update(SDL_GetTicks(), motor(low), motor(high), [&](Uint16 l, Uint16 h) {
        return SDL_RumbleGamepad(pad->pad, l, h, l || h ? 250 : 0);
    });
}

// A picture handed over is on the screen within this, or the display has stopped refreshing.
static constexpr std::chrono::nanoseconds kLongestShown = std::chrono::milliseconds(50);

bool Display::last_picture_shown(uint32_t wait_us) {
    Impl& d = *impl_;
    // (Where present_image has something else to do than to wait, it is to get on with it.)
    if (!d.window || !d.waits_for_last() || !d.swapchain || d.need_rebuild || d.vsync_built != d.picture.vsync || d.background ||
        (SDL_GetWindowFlags(d.window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)))
        return true;
    const auto from = std::chrono::steady_clock::now();
    if (d.awaited.id != d.waitable_id) d.awaited = {.id = d.waitable_id, .since = from};
    if (d.awaited.shown || d.awaited.late) return true;
    const rt::Waiting waiting(rt::WaitFor::window);
    const VkResult r = vkWaitForPresentKHR(d.gpu.device, d.swapchain, d.waitable_id, uint64_t{wait_us} * 1000);
    const auto now = std::chrono::steady_clock::now();
    d.present_stats.wait_ms += std::chrono::duration<double, std::milli>(now - from).count();
    if (r == VK_TIMEOUT) return d.awaited.late = now - d.awaited.since >= kLongestShown;
    d.awaited.shown = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    // (Shown while this waited, not some time before: that is when the display refreshed.)
    if (d.awaited.shown && now - from >= std::chrono::microseconds(100)) d.refresh_meter.shown(now.time_since_epoch() / std::chrono::nanoseconds(1));
    return true;  // (anything else present_image is told as well, and does something about it)
}

void Display::Impl::sample(VkSampler sampler, VkImageView view) {
    VkDescriptorImageInfo ii{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = set;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    vkUpdateDescriptorSets(gpu.device, 1, &wr, 0, nullptr);
}

bool Display::Impl::one_step(VkExtent2D size, VkExtent2D shown, float aspect, uint32_t lines) const {
    if (picture.look == Look::crt || picture.smaa) return false;
    const VkExtent2D r = place(size, picture_aspect(aspect, shown.width, shown.height), lines).extent;
    if (r.width == shown.width && r.height == shown.height) return true;
    return picture.smooth && picture.scaling != Scaling::integer && !(picture.fsr && post.fsr_upscales(shown.width, shown.height, r.width, r.height));
}

void Display::Impl::enlarge(VkImage src, VkImageView view, const Enlarged& to) {
    const VkExtent2D size{to.width, to.height};
    if (enlarged.width != size.width || enlarged.height != size.height || enlarged.format != pipeline_format) {
        enlarged.destroy(gpu);
        enlarged = Image::create(gpu, size.width, size.height, pipeline_format,
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    }
    sample(linear, view);
    check(vkResetFences(gpu.device, 1, &done), "vkResetFences");
    check(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
    Transitions change;
    change.add(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    change.add(enlarged.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    change.record(cmd);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = enlarged.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, size};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &color;
    vkCmdBeginRendering(cmd, &ri);
    const VkViewport vp{0, 0, float(size.width), float(size.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, look_pipeline(false, false, to.srgb));
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
    const Push p{};
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    change.add(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    change.add(enlarged.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    change.record(cmd);
    check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    queue_submit(gpu, si, done);
    wait_fence(gpu.device, done, "a picture enlarged");
}

bool Display::enlarges_itself(uint32_t width, uint32_t height, float aspect, uint32_t lines) const {
    const Impl& d = *impl_;
    if (d.background || (d.window && (!d.swapchain || d.need_rebuild))) return false;
    return d.one_step(d.window ? d.extent : VkExtent2D{d.target.width, d.target.height}, {width, height}, aspect, lines);
}

const Image& Display::enlarge(VkImage image, VkImageView view, const Enlarged& to) {
    wait_fence(impl_->gpu.device, impl_->done, "the last picture");
    impl_->enlarge(image, view, to);
    return impl_->enlarged;
}

bool Display::Impl::show(VkImage src, VkImageView view, uint32_t sw, uint32_t sh, float aspect, uint32_t lines, const Enlarged& enlarge_to) {
    Impl& d = *this;
    aspect = enlarge_to.width ? picture_aspect(aspect, enlarge_to.width, enlarge_to.height) : picture_aspect(aspect, sw, sh);
    last_enlarged = enlarge_to;
    last_image = src, last_view = view, last_w = sw, last_h = sh, last_aspect = aspect, last_lines = lines, shown_any = true;
    VkImage dst;
    VkImageView dst_view;
    VkExtent2D dst_size;
    uint32_t index = 0;
    bool acquire_suboptimal = false;
    if (d.window) {
        if (d.background || (SDL_GetWindowFlags(d.window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED))) {
            if (!d.background) d.wait_hidden();
            d.watch.idle();
            return false;
        }
#if defined(QILIN_ANDROID)
        if (g_surface_replaced.exchange(false)) d.surface_left = true;
        if (d.surface_left) d.recreate_surface();
        if (!d.need_rebuild && d.surface_suboptimal && !d.check_suboptimal_surface()) {
            d.wait_hidden();
            return d.missed("the surface is lost");
        }
#endif
        const bool other_mode = (d.vsync_built != d.picture.vsync && !d.modes_switchable) ||
                                (!d.picture.vsync && d.vrr_built != d.picture.variable_refresh);
        if ((d.need_rebuild || other_mode || !d.swapchain) && !d.build_swapchain()) {
            d.wait_hidden();
            if (d.surface && (d.extent.width == 0 || d.extent.height == 0)) d.watch.idle();  // (no size: minimised)
            else return d.missed(d.surface ? "the window's images can't be made" : "the window has no surface");
            return false;
        }
        if (d.extent.width == 0 || d.extent.height == 0 || !d.swapchain) {  // minimised, or no height (build_swapchain stops at either)
            d.wait_hidden();
            return false;
        }
        const auto waited_from = std::chrono::steady_clock::now();
        bool present_timed_out = false;
        const bool asked = d.awaited.id == d.waitable_id;
        if (d.waits_for_last() && !(asked && d.awaited.shown)) {
            // Bounded: a display that stops refreshing (asleep, covered) only costs 50 ms.
            const rt::Waiting waiting(rt::WaitFor::window);
            const auto from = std::chrono::steady_clock::now();
            const VkResult w = vkWaitForPresentKHR(d.gpu.device, d.swapchain, d.waitable_id,
                                                   asked && d.awaited.late ? 0 : uint64_t(kLongestShown.count()));
            if (w == VK_ERROR_OUT_OF_DATE_KHR) {
                d.need_rebuild = true;
                return d.missed("the window's images are out of date");
            }
            if (w == VK_ERROR_SURFACE_LOST_KHR) {
                d.recreate_surface();
                return d.missed("the surface is lost");
            }
            if (const auto now = std::chrono::steady_clock::now(); w == VK_SUCCESS && now - from >= std::chrono::microseconds(100))
                d.refresh_meter.shown(now.time_since_epoch() / std::chrono::nanoseconds(1));
            present_timed_out = w == VK_TIMEOUT;
            if (!present_timed_out && w != VK_SUBOPTIMAL_KHR) check(w, "vkWaitForPresentKHR");
        }
        // Bounded too: a compositor that stops releasing images (a covered window on some
        // Wayland ones, a display asleep) drops this picture instead of stopping the game. Once
        // one has timed out, the next ones only ask (no wait, and no wait for the last present,
        // which isn't shown either) until an image comes again, paced as a minimised window is:
        // the quarter second is paid once, not by every picture (4 a second, the game crawling).
        const VkResult r = [&] {
            const rt::Waiting waiting(rt::WaitFor::window);
            return vkAcquireNextImageKHR(d.gpu.device, d.swapchain, d.acquire_stuck || present_timed_out ? 0 : 250'000'000, d.acquired, VK_NULL_HANDLE, &index);
        }();
        const bool was_stuck = std::exchange(d.acquire_stuck, r == VK_TIMEOUT || r == VK_NOT_READY);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            d.need_rebuild = true;
            return d.missed("the window's images are out of date");
        }
        if (r == VK_ERROR_SURFACE_LOST_KHR) {
            d.recreate_surface();
            return d.missed("the surface is lost");
        }
        if (d.acquire_stuck) {  // (the semaphore wasn't signalled: nothing to undo)
            if (was_stuck) d.wait_hidden();
            if (d.watch.remake(std::chrono::steady_clock::now())) d.need_rebuild = true;
            return d.missed("the display hands no image back");
        }
        acquire_suboptimal = r == VK_SUBOPTIMAL_KHR;
        if (!acquire_suboptimal) check(r, "vkAcquireNextImageKHR");
        // This image's last present done with its semaphore, before it is signalled again (at once:
        // the image came back), and its fence ready for this one.
        if (d.present_fences && d.wait_presented(&d.presented[index], 1))
            check(vkResetFences(d.gpu.device, 1, &d.presented[index]), "vkResetFences");
        d.present_stats.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waited_from).count();
        dst = d.swap_images[index];
        dst_view = d.swap_views[index];
        dst_size = d.extent;
    } else {
        dst = d.target.image;
        dst_view = d.target.view;
        dst_size = {d.target.width, d.target.height};
    }
    // The source, through the passes and the sampler the settings ask for
    // (the fence was waited for: the sets aren't in use).
    const VkRect2D picture_rect = d.place(dst_size, aspect, lines);
    bool encode = false;
    if (enlarge_to.width && d.one_step(dst_size, {enlarge_to.width, enlarge_to.height}, aspect, lines)) {
        encode = enlarge_to.srgb;
        d.post.prepare(view, sw, sh, false, false, sw, sh, 0);  // (no passes of its own)
        d.sample(d.linear, view);
    } else {
        if (enlarge_to.width) {
            d.enlarge(src, view, enlarge_to);
            src = d.enlarged.image, view = d.enlarged.view, sw = enlarge_to.width, sh = enlarge_to.height;
        }
        d.prepare(src ? view : d.frame.view, sw, sh, picture_rect);
    }

    check(vkResetFences(d.gpu.device, 1, &d.done), "vkResetFences");
    check(vkResetCommandBuffer(d.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(d.cmd, &bi), "vkBeginCommandBuffer");
    d.record(dst, dst_view, dst_size, d.window ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             aspect, lines, src, picture_rect, encode);
    check(vkEndCommandBuffer(d.cmd), "vkEndCommandBuffer");

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = d.cmd;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = d.acquired;
    // Only the drawing into the window's image needs it, not the uploads and passes on the picture before that (SMAA,
    // FSR 1). The image's transition is chained to it: its first stages (transition: all) hold this one.
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    if (d.window) {
        signal.semaphore = d.rendered[index];
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = 1;
        si.pWaitSemaphoreInfos = &wait;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = &signal;
    }
    queue_submit(d.gpu, si, d.done);
    if (!src) d.upload_pending = false;
    if (!d.window) {
        d.headless_pixels_ready = true;
        d.readback_current = false;
    }
    if (d.window) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &d.rendered[index];
        pi.swapchainCount = 1;
        pi.pSwapchains = &d.swapchain;
        pi.pImageIndices = &index;
        const uint64_t id = ++d.present_id;
        VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        if (d.gpu.present_wait) pi.pNext = &pid;
        VkSwapchainPresentFenceInfoEXT fenced{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
        if (d.present_fences) {
            fenced.swapchainCount = 1;
            fenced.pFences = &d.presented[index];
            fenced.pNext = pi.pNext;
            pi.pNext = &fenced;
        }
        // Vsync turned on or off since the swapchain was made: this present says the new mode.
        const bool switching = d.modes_switchable && d.vsync_built != d.picture.vsync;
        const VkPresentModeKHR switch_to = d.picture.vsync ? VK_PRESENT_MODE_FIFO_KHR : d.free_present_mode;
        VkSwapchainPresentModeInfoEXT mode_info{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT};
        if (switching) {
            mode_info.swapchainCount = 1;
            mode_info.pPresentModes = &switch_to;
            mode_info.pNext = pi.pNext;
            pi.pNext = &mode_info;
        }
        const VkResult r = [&] {
            const rt::Waiting waiting(rt::WaitFor::window);
            return vkQueuePresentKHR(d.gpu.queue, &pi);
        }();
        if (switching && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) d.vsync_built = d.picture.vsync;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) d.need_rebuild = true;
        else if (r == VK_SUBOPTIMAL_KHR || (r == VK_SUCCESS && acquire_suboptimal)) {
#if defined(QILIN_ANDROID)
            d.surface_suboptimal = true;
#endif
            if (d.suboptimal_rebuilds < 3) {
                ++d.suboptimal_rebuilds;
                d.need_rebuild = true;
            }
        }
        else if (r == VK_ERROR_SURFACE_LOST_KHR) d.recreate_surface();
        else {
            check(r, "vkQueuePresentKHR");
            d.suboptimal_rebuilds = 0;
#if defined(QILIN_ANDROID)
            d.surface_suboptimal = false;
#endif
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
            return d.missed(r == VK_ERROR_SURFACE_LOST_KHR ? "the surface is lost" : "the window's images are out of date");
        if (const std::string line = d.watch.shown(std::chrono::steady_clock::now()); !line.empty()) say("%s", line.c_str());
        d.waitable_id = id;
        d.hidden_next = {};
        ++d.present_stats.presents;
    }
    d.set_pointer_picture(picture_rect);
    return true;
}

void Display::present(uint32_t width, uint32_t height, const uint8_t* rgba, float aspect, uint32_t lines) {
    impl_->show_pixels(width, height, rgba, SIZE_MAX, aspect, lines);
}

void Display::present(uint32_t width, uint32_t height, std::span<const uint8_t> rgba, float aspect, uint32_t lines) {
    impl_->show_pixels(width, height, rgba.data(), rgba.size(), aspect, lines);
}

void Display::Impl::show_pixels(uint32_t width, uint32_t height, const uint8_t* rgba, std::size_t size,
                                float aspect, uint32_t lines) {
    Impl& d = *this;
    if (!rgba || !picture_size_fits(width, height, d.gpu.properties.limits.maxImageDimension2D)) {
        d.counting = false;
        return;
    }
    if (d.background) {  // no uploads or GPU waits while the app is suspended
        d.counting = false;
        return;
    }
    const auto bytes = std::size_t{width} * height * 4;
    if (size < bytes) {
        d.counting = false;
        return;
    }
    wait_fence(d.gpu.device, d.done, "the last picture");
    if (d.staging.size < bytes) {
        d.staging.destroy(d.gpu);
        d.staging = Buffer::host_visible(d.gpu, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    if (d.frame.width != width || d.frame.height != height) {
        d.frame.destroy(d.gpu);
        d.frame = Image::create(d.gpu, width, height, kFrameFormat, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    }
    std::memcpy(d.staging.mapped, rgba, bytes);
    d.upload_pending = true;
    if (d.show(VK_NULL_HANDLE, VK_NULL_HANDLE, width, height, aspect, lines)) d.count_new();
    else d.counting = false;
}

bool Display::present_image(VkImage image, VkImageView view, uint32_t width, uint32_t height, float aspect, uint32_t lines,
                            const Enlarged& enlarged) {
    Impl& d = *impl_;
    if (!image || !view || !picture_size_fits(width, height, d.gpu.properties.limits.maxImageDimension2D)) {
        d.counting = false;
        return false;
    }
    if (d.background) {  // no uploads or GPU waits while the app is suspended
        d.counting = false;
        return false;
    }
    wait_fence(d.gpu.device, d.done, "the last picture");
    const bool shown = d.show(image, view, width, height, aspect, lines, enlarged);
    if (shown) d.count_new();
    else d.counting = false;
    return shown;
}

void Display::release_present_image(VkImage image) {
    Impl& d = *impl_;
    if (!d.last_image || (image && image != d.last_image)) return;
    wait_fence(d.gpu.device, d.done, "the last picture");
    d.last_image = VK_NULL_HANDLE;
    d.last_view = VK_NULL_HANDLE;
    d.shown_any = false;
    d.counting = false;
}

Display::PresentStats Display::take_present_stats() {
    const PresentStats s = impl_->present_stats;
    impl_->present_stats = {};
    return s;
}
const FrameTimes& Display::frame_times() const { return impl_->times; }
void Display::break_frame_interval() { impl_->counting = false; }

Display::CardWait Display::wait_for_card(const std::function<bool(unsigned none_yet)>& step) {
    using clock = std::chrono::steady_clock;
    Impl& d = *impl_;
    d.drop_device(true);
    const std::string title = d.window ? SDL_GetWindowTitle(d.window) : "";
    const auto from = clock::now();
    auto look = from;
    CardWait end = CardWait::Back;
    for (unsigned none = 0;;) {
        if (!poll() || !step(none)) {
            end = CardWait::Closed;
            break;
        }
        if (clock::now() >= look) {
            if (Gpu::card_there()) break;
            if (++none == 1 && d.window) SDL_SetWindowTitle(d.window, (title + " (waiting for the graphics driver)").c_str());
            if (!d.window && clock::now() - from > std::chrono::seconds(90)) {
                end = CardWait::None;
                break;
            }
            look = clock::now() + std::chrono::milliseconds(500);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (d.window) SDL_SetWindowTitle(d.window, title.c_str());
    return end;
}

void Display::renew_device() {
    Impl& d = *impl_;
    d.drop_device(true);
    d.make_device();
    if (d.lost_instance) vkDestroyInstance(std::exchange(d.lost_instance, VK_NULL_HANDLE), nullptr);
}

void Display::present_again() {
    Impl& d = *impl_;
    break_frame_interval();
    if (d.background) return;
    if (!d.shown_any) {  // nothing yet: black
        static const uint8_t black[4] = {0, 0, 0, 255};
        present(1, 1, black, 16.0f / 9.0f, 0);
        break_frame_interval();  // the startup placeholder is not a game frame
        return;
    }
    wait_fence(d.gpu.device, d.done, "the last picture");
    d.show(d.last_image, d.last_view, d.last_w, d.last_h, d.last_aspect, d.last_lines, d.last_enlarged);
}

Gpu& Display::gpu() { return impl_->gpu; }
bool Display::fsr_available() const { return impl_->post.fsr_available(); }

std::vector<uint8_t> Display::read_back() {
    Impl& d = *impl_;
    if (d.window) die("read_back is for headless displays");
    if (!d.headless_pixels_ready) return {};
    const size_t bytes = size_t{d.target.width} * d.target.height * 4;
    if (d.readback_current) {
        const auto* p = static_cast<const uint8_t*>(d.readback.mapped);
        return {p, p + bytes};
    }
    wait_fence(d.gpu.device, d.done, "the last picture");
    // Capturing many frames reuses one host buffer. Very large captures give its memory back after each read.
    constexpr VkDeviceSize retained_bytes = VkDeviceSize{64} << 20;
    Buffer transient;
    const auto destroy = [&](Buffer* buffer) { buffer->destroy(d.gpu); };
    const std::unique_ptr<Buffer, decltype(destroy)> release(&transient, destroy);
    Buffer& out = bytes <= retained_bytes ? d.readback : transient;
    if (!out.buffer) out = Buffer::host_readable(d.gpu, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    check(vkResetFences(d.gpu.device, 1, &d.done), "vkResetFences");
    check(vkResetCommandBuffer(d.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(d.cmd, &bi), "vkBeginCommandBuffer");
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {d.target.width, d.target.height, 1};
    vkCmdCopyImageToBuffer(d.cmd, d.target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &region);
    VkMemoryBarrier2 host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &host;
    vkCmdPipelineBarrier2(d.cmd, &dep);
    check(vkEndCommandBuffer(d.cmd), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = d.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    queue_submit(d.gpu, si, d.done);
    wait_fence(d.gpu.device, d.done, "the last picture");
    d.readback_current = &out == &d.readback;
    const auto* p = static_cast<const uint8_t*>(out.mapped);
    return {p, p + bytes};
}

const std::string& Display::device_name() const { return impl_->gpu.name; }

void Display::set_picture(const Picture& p) {
    const auto bounded = [](float value, float fallback) {
        return std::isnan(value) ? fallback : std::clamp(value, 0.0f, 1.0f);
    };
#if !defined(QILIN_IOS)
    const Picture& current = impl_->picture;
    const bool refresh_policy_changed = p.vsync != current.vsync || p.match_refresh != current.match_refresh ||
                                        p.variable_refresh != current.variable_refresh;
#endif
    const Picture defaults;
    impl_->picture = p;
    impl_->picture.scanlines = bounded(p.scanlines, defaults.scanlines);
    impl_->picture.mask = bounded(p.mask, defaults.mask);
    impl_->picture.sharpness = bounded(p.sharpness, defaults.sharpness);
    const auto within = [](float value, float low, float high, float fallback) {
        return std::isnan(value) ? fallback : std::clamp(value, low, high);
    };
    impl_->picture.brightness = within(p.brightness, -0.5f, 0.5f, 0);
    impl_->picture.contrast = within(p.contrast, 0.5f, 1.5f, 1);
    impl_->picture.saturation = within(p.saturation, 0, 2, 1);
    impl_->picture.gamma = within(p.gamma, 0.5f, 2, 1);
    impl_->colours = colours_of(impl_->picture);
#if !defined(QILIN_IOS)
    if (refresh_policy_changed && fullscreen()) set_fullscreen(true);
#endif
}
const std::vector<std::string>& Display::refused_pads() {
    Impl& d = *impl_;
#if defined(__linux__) && !defined(__ANDROID__)
    if (const uint64_t now = SDL_GetTicks(); d.refused_at && now - d.refused_at < 3000) return d.refused;
    d.refused_at = std::max<uint64_t>(SDL_GetTicks(), 1);
    // (With one SDL plays by, the unreadable device may be the same controller, read through hidraw.)
    d.refused = SDL_HasGamepad() ? std::vector<std::string>{} : unreadable_pads();
#endif
    return d.refused;
}
const Picture& Display::picture() const { return impl_->picture; }

#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
bool Display::fullscreen() const { return impl_->window != nullptr; }  // the whole screen, always
#else
bool Display::fullscreen() const { return impl_->window && (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_FULLSCREEN) != 0; }
#endif
// The fullscreen mode for even frames: the desktop's (borderless) when its
// refresh is a whole multiple of 60 Hz (or of 59.94) within 0.5%, or with
// variable refresh; else the highest mode at the same size that is, if any.
// On display `id`.
static std::optional<SDL_DisplayMode> even_mode(SDL_DisplayID id, const Picture& p, std::string& why) {
    if (!id || p.variable_refresh || !p.match_refresh || !p.vsync) return std::nullopt;
    const SDL_DisplayMode* desk = SDL_GetDesktopDisplayMode(id);
    if (!desk) return std::nullopt;
    const double desktop_hz = mode_refresh(*desk).hz();
    if (desktop_hz <= 0.0 || even_refresh(desktop_hz)) return std::nullopt;
    int n = 0;
    SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(id, &n);
    const SDL_DisplayMode* best = nullptr;
    double best_hz = 0.0;
    for (int i = 0; modes && i < n; ++i) {
        const SDL_DisplayMode& mode = *modes[i];
        // (At the desktop's pixel density too: a Retina desktop's 1x mode of the same size has a quarter of its pixels.)
        if (mode.w != desk->w || mode.h != desk->h || mode.pixel_density != desk->pixel_density) continue;
        const double hz = mode_refresh(mode).hz();
        if (hz > best_hz && even_refresh(hz)) best = &mode, best_hz = hz;
    }
    char line[320];
    if (best)
        std::snprintf(line, sizeof line, "fullscreen at %dx%d %.2f Hz: the desktop's %.2f Hz isn't a multiple of 60 Hz (frames would be uneven)",
                      best->w, best->h, best_hz, desktop_hz);
    else
        std::snprintf(line, sizeof line, "the desktop's %.2f Hz isn't a multiple of 60 Hz and the display has no mode at %dx%d that is: "
                      "frames are uneven (variable refresh, if the display has it, shows them evenly)",
                      desktop_hz, desk->w, desk->h);
    why = line;
    const auto chosen = best ? std::optional{*best} : std::nullopt;
    SDL_free(modes);
    return chosen;
}

bool Display::take_fullscreen_changed() { return std::exchange(impl_->fullscreen_changed, false); }

void Display::set_fullscreen(bool on) {
    if (!impl_->window) return;
#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
    (void)on;
    return;  // the whole screen, always: no modes to choose
#else
    // (In Steam's game mode over the whole screen whatever is asked: a smaller window would be blurred up to it.)
    on = on || steam_game_mode();
    fullscreen_on(on, SDL_GetDisplayForWindow(impl_->window));
#endif
}
// In a mode of its own (even_mode's) SDL puts the window away the moment another one is used, also where that is on a
// second display: a look at a guide there hid the game, which a borderless window stays through. The mode differs from
// the desktop's in its rate alone, which nobody else minds. With one display it goes, as every game's does.
static void stay_beside_other_windows() {
#if defined(_WIN32)
    int displays = 0;
    SDL_free(SDL_GetDisplays(&displays));
    if (displays > 1) SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    else SDL_ResetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS);
#endif
}
// A mode is its display's: SDL takes the window to the display of the mode it's given.
void Display::fullscreen_on(bool on, uint32_t display) {
    impl_->check_refresh_at = 0;
    impl_->mode_display = on ? display : 0;
    SDL_Window* window = impl_->window;
    auto& note = impl_->mode_note;
    note.clear();
    if (!on) {
        if (!SDL_SetWindowFullscreen(window, false)) {
            note = std::string("Could not leave fullscreen. ") + SDL_GetError();
            say("%s", note.c_str());
        }
        return;
    }

    stay_beside_other_windows();
    // (Steam's game mode has the screen itself and only pretends to change its mode.)
    const auto mode = steam_game_mode() ? std::nullopt : even_mode(display, impl_->picture, note);
    if (!SDL_SetWindowFullscreenMode(window, mode ? &*mode : nullptr)) {
        const std::string error = SDL_GetError();
        if (!mode || !SDL_SetWindowFullscreenMode(window, nullptr)) {
            note = "Could not set the fullscreen display mode. " + error;
            say("%s", note.c_str());
            return;
        }
        note = "The requested refresh mode was unavailable. Using borderless fullscreen. " + error;
        say("%s", note.c_str());
    }
    if (!SDL_SetWindowFullscreen(window, true)) {
        note = std::string("Could not enter fullscreen. ") + SDL_GetError();
        say("%s", note.c_str());
    }
}
const std::string& Display::mode_note() const { return impl_->mode_note; }

std::vector<std::string> Display::monitors() const {
    std::vector<std::string> out;
    if (!impl_->window) return out;
    for (auto& display : named_displays()) out.push_back(std::move(display.second));
    return out;
}
Display::MonitorInventory Display::monitor_inventory() {
    MonitorInventory result;
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        result.error = SDL_GetError();
        return result;
    }
    struct VideoReference { ~VideoReference() { SDL_QuitSubSystem(SDL_INIT_VIDEO); } };
    const VideoReference reference;
    if (const char* driver = SDL_GetCurrentVideoDriver()) result.driver = driver;
    const auto scaled = [](double value, unsigned multiplier) -> uint32_t {
        value = std::round(value * multiplier);
        return value > 0 && value <= std::numeric_limits<uint32_t>::max() ? static_cast<uint32_t>(value) : 0;
    };
    const auto mode = [&scaled](const SDL_DisplayMode* data) -> std::optional<MonitorMode> {
        if (!data) return std::nullopt;
        const double hz = data->refresh_rate_denominator > 0 && data->refresh_rate_numerator > 0
            ? double(data->refresh_rate_numerator) / data->refresh_rate_denominator : data->refresh_rate;
        return MonitorMode{data->w, data->h, scaled(hz, 1000)};
    };
    const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    for (auto& [id, name] : named_displays(&result.error)) {
        Monitor monitor;
        monitor.name = std::move(name);
        monitor.primary = id == primary;
        monitor.content_scale_percent = scaled(SDL_GetDisplayContentScale(id), 100);
        monitor.desktop = mode(SDL_GetDesktopDisplayMode(id));
        monitor.current = mode(SDL_GetCurrentDisplayMode(id));
        SDL_Rect rect{};
        if (SDL_GetDisplayBounds(id, &rect)) monitor.bounds = std::array{rect.x, rect.y, rect.w, rect.h};
        if (SDL_GetDisplayUsableBounds(id, &rect)) monitor.usable_bounds = std::array{rect.x, rect.y, rect.w, rect.h};
        result.devices.push_back(std::move(monitor));
    }
    return result;
}
void Display::move_to(const std::string& monitor) {
    SDL_Window* w = impl_->window;
    if (!w) return;
    const SDL_DisplayID id = display_named(monitor);
    const SDL_DisplayID previous = SDL_GetDisplayForWindow(w);
    if (!id || id == previous) return;
    impl_->check_refresh_at = 0;
    const bool full = fullscreen();
    if (full && (!SDL_SetWindowFullscreen(w, false) || !SDL_SyncWindow(w))) {
        impl_->mode_note = std::string("Could not leave fullscreen to move the window. ") + SDL_GetError();
        say("%s", impl_->mode_note.c_str());
        return;
    }
    const int at = int(SDL_WINDOWPOS_CENTERED_DISPLAY(id));
    if (!SDL_SetWindowPosition(w, at, at) || (full && !SDL_SyncWindow(w))) {
        const std::string error = SDL_GetError();
        if (full) fullscreen_on(true, previous);
        impl_->mode_note = "Could not move the window to the selected display. " + error;
        say("%s", impl_->mode_note.c_str());
        return;
    }
    if (full) fullscreen_on(true, id);
}

bool Display::window_geometry(int& x, int& y, uint32_t& width, uint32_t& height, bool& maximized) const {
    SDL_Window* w = impl_->window;
    if (!w) return false;
    impl_->note_place();
    const WindowPlace& place = impl_->window_place;
    if (!place.known && !place.maximized) return false;
    maximized = place.maximized;
    if (place.known) x = place.x, y = place.y, width = place.width, height = place.height;
    return true;
}

// Windows runs a window's move and resize in a loop of its own, inside the message pump: poll's
// SDL_PollEvent didn't return until the mouse was let go, so nothing presented the game's frames and
// the game, its pictures and its sound stood still for as long as the window was held. SDL ticks that
// loop (every 10 ms or so) with an expose event marked as a live resize, which an event watch sees as
// it is sent: the step runs then.
void Display::set_live_resize(std::function<void()> step) {
    Impl& d = *impl_;
    d.live_step = std::move(step);
    if (d.live_watch || !d.window) return;
    const SDL_EventFilter watch = [](void* user, SDL_Event* e) -> bool {
        Impl& w = *static_cast<Impl*>(user);
        if (e->type != SDL_EVENT_WINDOW_EXPOSED || e->window.data1 != 1 || !w.window || e->window.windowID != SDL_GetWindowID(w.window))
            return true;
        if (!w.live_step || w.in_live_step) return true;
        w.in_live_step = true;
        w.stop_rumble();  // (nothing renews it or lets it end meanwhile: it hummed for as long as the window was held)
        w.live_step();
        w.in_live_step = false;
        return true;
    };
    if (SDL_AddEventWatch(watch, &d)) d.live_watch = watch;
}

void* Display::sdl_window() const { return impl_->window; }
VkFormat Display::swap_format() const { return impl_->window ? impl_->swap_format : VK_FORMAT_UNDEFINED; }
uint32_t Display::swap_image_count() const { return static_cast<uint32_t>(impl_->swap_images.size()); }
void Display::set_event_hook(std::function<bool(const void*)> hook) { impl_->hook = std::move(hook); }
void Display::set_overlay(std::function<void(VkCommandBuffer)> overlay) { impl_->overlay = std::move(overlay); }

}  // namespace qilin::host
