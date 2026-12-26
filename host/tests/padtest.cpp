// A controller reaches the game: a virtual Xbox-layout gamepad (SDL's own
// virtual joystick), connected before the window opens as a player's usually
// is, and one connected later. Each press must show in Display::buttons().
// Needs a window: skips (exit 77) where there's no display or no Vulkan 1.3.
// Runs headless by default: SDL's offscreen video driver (a window that is
// never shown, on a Vulkan headless surface), its keyboard focus given as a
// video driver gives it, so a plain ctest shows nothing and takes no focus;
// where Vulkan has no VK_EXT_headless_surface (most Windows drivers) it skips
// (77). A real window only with QILIN_WINDOW_TESTS=1 or QILIN_REQUIRE_GRAPHICS
// (CI, which has no desktop to disturb, sets them). Billy Hatcher's convention.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"

namespace {
// Whether the Vulkan loader SDL loaded offers an instance extension.
bool has_instance_extension(const char* name) {
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    const auto list = get ? reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(get(nullptr, "vkEnumerateInstanceExtensionProperties")) : nullptr;
    uint32_t n = 0;
    if (!list || list(nullptr, &n, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> extensions(n);
    if (list(nullptr, &n, extensions.data()) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (std::strcmp(extensions[i].extensionName, name) == 0) return true;
    return false;
}
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

SDL_JoystickID attach_pad(const char* name) {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.vendor_id = 0x045e;  // Microsoft
    desc.product_id = 0x0b12; // Xbox Series controller
    desc.name = name;
    const auto id = SDL_AttachVirtualJoystick(&desc);
    if (SDL_Joystick* joystick = SDL_OpenJoystick(id)) {
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
        SDL_CloseJoystick(joystick);
    }
    return id;
}

int inventory_test() {
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "controller inventory: %s\n", SDL_GetError());
        return 1;
    }
    SDL_VirtualJoystickTouchpadDesc touch{2, {}};
    SDL_VirtualJoystickSensorDesc sensors[] = {{SDL_SENSOR_ACCEL, 100}, {SDL_SENSOR_GYRO, 100}};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.vendor_id = 0x0f0d;
    desc.product_id = 0x1234;
    desc.name = "Qilin virtual inventory pad";
    desc.ntouchpads = 1;
    desc.touchpads = &touch;
    desc.nsensors = 2;
    desc.sensors = sensors;
    desc.Rumble = [](void*, uint16_t, uint16_t) { return true; };
    const auto pad = SDL_AttachVirtualJoystick(&desc);
    const auto twin = SDL_AttachVirtualJoystick(&desc);
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_FLIGHT_STICK;
    desc.naxes = 3;
    desc.nbuttons = 4;
    desc.name = "Qilin virtual raw joystick";
    const auto raw = SDL_AttachVirtualJoystick(&desc);
    check(pad && twin && raw, "mapped and raw virtual inventory devices attach");
    std::string error;
    const auto controllers = qilin::host::Display::controller_inventory(error);
    check(error.empty(), "controller inventory works without a window or Vulkan");
    check(SDL_WasInit(SDL_INIT_GAMEPAD) != 0, "inventory preserves an existing SDL gamepad reference");
    unsigned mapped = 0, unmapped = 0;
    for (const auto& info : controllers) {
        if (info.name.starts_with("Qilin virtual inventory pad")) {
            ++mapped;
            check(info.virtual_device && info.mapped && info.vendor == 0x0f0d && info.product == 0x1234,
                  "mapped device identity and vendor fields are retained");
            check(info.capabilities && info.capabilities->touchpads == 1 && info.capabilities->gyroscope
                  && info.capabilities->accelerometer && info.capabilities->rumble, "mapped capabilities are reported");
        }
        if (info.name == "Qilin virtual raw joystick") {
            ++unmapped;
            check(info.virtual_device && !info.mapped && !info.capabilities, "unmapped devices appear without capabilities");
        }
    }
    check(mapped == 2 && unmapped == 1, "inventory includes duplicate names and unmapped joystick");
    check(std::ranges::count_if(controllers, [](const auto& info) {
        return info.name == "Qilin virtual inventory pad (2)";
    }) == 1, "duplicate controller names get distinct numbered labels");
    for (auto id : {pad, twin, raw})
        if (id) SDL_DetachVirtualJoystick(id);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    return g_failures ? 1 : 0;
}

// Poll until the buttons are `want` (events take a pass or two to arrive).
bool reaches(qilin::host::Display& d, uint32_t want) {
    for (int i = 0; i < 50; ++i) {
        d.poll();
        if ((d.buttons() & ~uint32_t(qilin::host::kPadClick)) == want) return true;
        SDL_Delay(5);
    }
    return false;
}

void wii_remote(qilin::host::Display& display, bool motion_plus) {
    SDL_VirtualJoystickTouchpadDesc touchpad{4, {}};
    SDL_VirtualJoystickSensorDesc sensors[] = {{SDL_SENSOR_ACCEL, 100}, {SDL_SENSOR_ACCEL_L, 100}, {SDL_SENSOR_GYRO, 100}};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = 26;
    desc.vendor_id = 0x057e;
    desc.product_id = 0x0306;
    desc.name = "Wii Remote input fixture";
    desc.ntouchpads = 1;
    desc.touchpads = &touchpad;
    desc.nsensors = motion_plus ? 3 : 2;
    desc.sensors = sensors;
    desc.SetSensorsEnabled = [](void*, bool) { return true; };
    const auto id = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick* joystick = SDL_OpenJoystick(id);
    check(id && joystick, "a native Wii input fixture attaches");
    if (!joystick) return;
    display.poll();
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_MISC1, true);  // physical A
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);  // C
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767);  // Z
    SDL_SetJoystickVirtualTouchpad(joystick, 0, 0, true, 308.0f / 1023, 598.0f / 767, 1);
    const float accel[] = {0, SDL_STANDARD_GRAVITY, 0}, gyro[] = {0.2f, 0.4f, 0.6f};
    for (int i = 0; i < 5; ++i) {
        SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL, SDL_GetTicksNS(), accel, 3);
        SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL_L, SDL_GetTicksNS(), accel, 3);
        if (motion_plus) SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, SDL_GetTicksNS(), gyro, 3);
        display.poll();
        SDL_Delay(5);
    }
    const auto remote = display.wii_remote(-1);
    check(remote.present && remote.nunchuk && remote.motion_plus == motion_plus, "physical attachment and MotionPlus capabilities are detected");
    check(remote.buttons == (0x0800 | 0x4000 | 0x2000), "physical A, C and Z retain their Wii button meanings");
    check(remote.dots[0].size && remote.dots[0].x == 308 && remote.dots[0].y == 598, "IR camera coordinates survive SDL transport");
    const auto readings = display.take_motion(-1);
    check(!readings.empty() && readings.back().accel[1] == SDL_STANDARD_GRAVITY, "native acceleration arrives with or without MotionPlus");
    check(!motion_plus || (!readings.empty() && readings.back().gyro[2] == 0.6f), "native MotionPlus readings arrive");
    if (motion_plus) {
        // Minimization can be ignored without a window manager (as under Xvfb).
        // Hide the window instead, then let the native focus event arrive.
        auto* window = static_cast<SDL_Window*>(display.sdl_window());
        check(SDL_HideWindow(window), "the test window hides for the focus check");
        SDL_SyncWindow(window);
        for (int i = 0; i < 100 && display.focused(); ++i) {
            display.poll();
            SDL_Delay(5);
        }
        display.poll();
        const auto released = display.wii_remote(-1);
        check(!display.focused() && released.buttons == 0 && released.stick_x == 0 &&
                  released.stick_y == 0 && released.dots[0].size == 0,
              "losing focus releases physical buttons, stick and camera input");
        check(released.present && released.nunchuk && released.motion_plus,
              "losing focus preserves physical attachment capabilities");
    }
    SDL_CloseJoystick(joystick);
    SDL_DetachVirtualJoystick(id);
    display.poll();
    check(!display.wii_remote(-1).present, "a disconnected real remote disappears from native input");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--inventory") == 0) return inventory_test();
    // A real window only where that is asked for; otherwise the offscreen driver: nothing is shown
    // on somebody's desktop and no focus is taken from it.
    const bool headless = !std::getenv("QILIN_WINDOW_TESTS") && !std::getenv("QILIN_REQUIRE_GRAPHICS");
    if (headless) SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen", SDL_HINT_OVERRIDE);
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::printf("padtest: no display here (%s): skipped\n", SDL_GetError());
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    // The window is Vulkan: skip where there's no Vulkan loader (a macOS
    // runner without MoltenVK), as vktest does, rather than fail to open it.
    if (!SDL_Vulkan_LoadLibrary(nullptr)) {
        std::printf("padtest: no Vulkan here (%s): skipped\n", SDL_GetError());
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    // The offscreen window's surface is VK_EXT_headless_surface, which Mesa's drivers have and most
    // Windows drivers don't: without it Display couldn't make its window (a fatal stop), so a skip.
    if (headless && !has_instance_extension("VK_EXT_headless_surface")) {
        std::puts("padtest: this Vulkan has no headless surface (VK_EXT_headless_surface): skipped "
                  "(QILIN_WINDOW_TESTS=1 uses a real window)");
        SDL_Vulkan_UnloadLibrary();
        return 77;
    }
    SDL_Vulkan_UnloadLibrary();
    const SDL_JoystickID first = attach_pad("Virtual Xbox controller");
    if (!first) {
        std::printf("padtest: SDL has no virtual joysticks here: skipped\n");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    SDL_Joystick* j = SDL_OpenJoystick(first);
    qilin::host::Display::Options o;
    o.width = 320, o.height = 180;
    qilin::host::Display d(o);  // SDL_Init again: counted, harmless
    SDL_RaiseWindow(static_cast<SDL_Window*>(d.sdl_window()));
    const int focus_steps = std::getenv("QILIN_TEST_WAIT_FOCUS") ? 6000 : 100;
    for (int i = 0; i < focus_steps && !d.focused(); ++i) {
        d.poll();
        SDL_Delay(10);
    }
    if (!d.focused()) {
        std::puts("padtest: the test window cannot receive focus here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }

    namespace h = qilin::host;
    check(reaches(d, 0), "connected before the window: nothing held");
    const auto window = SDL_GetWindowID(static_cast<SDL_Window*>(d.sdl_window()));
    {
        // A phone's app sent to the background: SDL tells only its event watches, which may be all the app still runs.
        int kept = 0;
        d.set_background_step([&] { ++kept; });
        SDL_OnApplicationWillEnterBackground();
        SDL_OnApplicationDidEnterBackground();
        check(d.in_background() && kept == 1, "leaving the front: what is only in memory is kept at once, and once");
        d.poll();
        check(d.focus_interrupted(), "... and the controls are let go");
        SDL_OnApplicationWillEnterForeground();
        SDL_OnApplicationDidEnterForeground();
        check(!d.in_background(), "in front again");
        d.set_background_step({});
        d.poll();
    }
    const auto queue_focus = [&](SDL_EventType type) {
        SDL_Event event{};
        event.window.type = type;
        event.window.windowID = window;
        return SDL_PushEvent(&event);
    };
    const auto queue_key = [&](SDL_EventType type, SDL_Keycode key, SDL_Scancode code) {
        SDL_Event event{};
        event.key.type = type;
        event.key.windowID = window;
        event.key.key = key;
        event.key.scancode = code;
        event.key.down = type == SDL_EVENT_KEY_DOWN;
        return SDL_PushEvent(&event);
    };
    const bool initial_fullscreen = d.fullscreen();
    bool background_shortcut_suppressed = false, foreground_key_seen = false;
    d.set_event_hook([&](const void* raw) {
        const auto& event = *static_cast<const SDL_Event*>(raw);
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_F11)
            background_shortcut_suppressed = !d.focused();
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_W)
            foreground_key_seen = d.focused();
        return false;
    });
    const bool queued = queue_key(SDL_EVENT_KEY_DOWN, SDLK_Q, SDL_SCANCODE_Q) &&
        queue_key(SDL_EVENT_KEY_UP, SDLK_Q, SDL_SCANCODE_Q) &&
        queue_focus(SDL_EVENT_WINDOW_FOCUS_LOST) &&
        queue_key(SDL_EVENT_KEY_DOWN, SDLK_F11, SDL_SCANCODE_F11) &&
        queue_key(SDL_EVENT_KEY_UP, SDLK_F11, SDL_SCANCODE_F11) &&
        queue_focus(SDL_EVENT_WINDOW_FOCUS_GAINED) &&
        queue_key(SDL_EVENT_KEY_DOWN, SDLK_W, SDL_SCANCODE_W) &&
        queue_key(SDL_EVENT_KEY_UP, SDLK_W, SDL_SCANCODE_W);
    check(queued && d.poll() && d.focus_interrupted() && !d.key_down(SDL_SCANCODE_Q) && d.key_down(SDL_SCANCODE_W) &&
          d.fullscreen() == initial_fullscreen && background_shortcut_suppressed && foreground_key_seen,
          "input and fullscreen shortcuts follow the queued focus changes");
    d.set_event_hook(nullptr);
    const auto queue_mouse = [&](SDL_MouseID source, float dx, float dy, SDL_MouseButtonFlags state = 0) {
        SDL_Event event{};
        event.motion.type = SDL_EVENT_MOUSE_MOTION;
        event.motion.windowID = window;
        event.motion.which = source;
        event.motion.state = state;
        event.motion.xrel = dx;
        event.motion.yrel = dy;
        return SDL_PushEvent(&event);
    };
    float dx = 0, dy = 0;
    check(queue_mouse(0, 7, -4) && queue_mouse(0, -2, 3) && queue_mouse(SDL_TOUCH_MOUSEID, 90, 90) &&
          d.poll() && !d.focus_interrupted() && d.take_mouse_delta(dx, dy) && dx == 5 && dy == -1 &&
          !d.take_mouse_delta(dx, dy),
          "relative mouse motion is accumulated once per poll without simulated touch motion");
    d.set_mouse_delta_middle_only(true);
    check(queue_mouse(0, 7, -4) && queue_mouse(0, 2, 3, SDL_BUTTON_MMASK) &&
          queue_mouse(0, 5, 1, SDL_BUTTON_RMASK) && d.poll() && d.take_mouse_delta(dx, dy) && dx == 2 && dy == 3,
          "middle-button camera uses the held state of each mouse movement");
    d.set_mouse_delta_middle_only(false);
    check(queue_key(SDL_EVENT_KEY_DOWN, SDLK_F9, SDL_SCANCODE_F9) &&
          queue_key(SDL_EVENT_KEY_UP, SDLK_F9, SDL_SCANCODE_F9) && d.poll() &&
          !d.key_down(SDL_SCANCODE_F9) && d.take_screenshot_request() && !d.take_screenshot_request(),
          "the screenshot shortcut requests one capture without reaching game bindings");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadA), "A (south) reaches the game: the pad was opened at start-up");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, true);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    check(reaches(d, h::kPadB | h::kPadRB), "B and RB together");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, -32767);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 32767);
    check(reaches(d, h::kPadLeft | h::kPadRT), "the left stick as the D-pad, the trigger as a button");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    check(reaches(d, 0), "let go");

    // Join a second controller while the first remains attached.
    const SDL_JoystickID second = attach_pad("Second virtual controller");
    SDL_Joystick* j2 = SDL_OpenJoystick(second);
    SDL_SetJoystickVirtualButton(j2, SDL_GAMEPAD_BUTTON_EAST, true);
    check(reaches(d, h::kPadB), "second controller joins");
    check(d.pad_buttons(0) == 0 && d.pad_buttons(1) == h::kPadB, "independent player inputs");
    const auto info = d.controllers();
    const auto key_for = [&](SDL_JoystickID id) { for (const auto& pad : info) if (pad.id == id) return pad.key; return std::string{}; };
    const auto key1 = key_for(first), key2 = key_for(second);
    check(!key1.empty() && !key2.empty() && key1 != key2, "distinct device identities");
    d.set_player_controllers(key2, key1);
    check(d.pad_buttons(0) == h::kPadB && d.pad_buttons(1) == 0, "explicit assignments swap players");
    d.set_player_controllers("", "");
    SDL_CloseJoystick(j); SDL_DetachVirtualJoystick(first);
    check(reaches(d, h::kPadB) && !d.pad_connected(0) && d.pad_buttons(1) == h::kPadB,
          "unplugging player one does not promote player two");
    const SDL_JoystickID returned = attach_pad("Virtual Xbox controller");
    j = SDL_OpenJoystick(returned);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadA | h::kPadB) && d.pad_buttons(0) == h::kPadA && d.pad_buttons(1) == h::kPadB,
          "reconnected controller reclaims its original slot");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(j2, SDL_GAMEPAD_BUTTON_EAST, false);
    d.set_input_thresholds(25, 25, 10);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 10000);
    check(reaches(d, h::kPadRight), "custom press threshold");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 7500);
    check(reaches(d, h::kPadRight), "hysteresis holds through jitter");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
    check(reaches(d, 0), "hysteresis releases at centre");
    SDL_CloseJoystick(j); SDL_DetachVirtualJoystick(returned);
    SDL_CloseJoystick(j2); SDL_DetachVirtualJoystick(second);
    d.poll();
    wii_remote(d, false);
    wii_remote(d, true);

    std::printf("padtest: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
