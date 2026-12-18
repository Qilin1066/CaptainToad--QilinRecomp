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

int main() {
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
